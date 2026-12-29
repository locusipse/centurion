/// @file
/// @brief Verifies a persisted once receipt before making the session activity result visible to Lua.
module;

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

module centurion.host.session_run;

import centurion.host.workflow_folders;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.transport;
import centurion.host;
import centurion.capabilities.session_replay;
import std;

namespace centurion::host::session_run {
namespace {

namespace act  = engine::activity;
namespace cap  = engine::capability;
namespace ext  = engine::extension;
namespace json = engine::json;
namespace rt   = engine::runtime;
namespace st   = engine::store;

constexpr auto capability_name = "session.run";

auto unknown(std::string message) -> act::execution_result {
  return {.status_        = act::execution_status::failed,
          .result_json_   = std::nullopt,
          .error_class_   = "session_outcome_unknown",
          .error_message_ = std::move(message),
          .error_json_    = R"({"code":"session_outcome_unknown","retryable":false})",
          .retry_after_   = std::nullopt};
}

struct identity {
  st::activity_claim const&         claim_;
  cap::capability_descriptor const& descriptor_;
  std::string                       digest_;

  auto matches(st::capability_call const& row) const -> bool {
    return row.run_id_ == claim_.activity_.run_id_ && row.activity_id_ == claim_.activity_.id_ && row.position_ == 0 &&
           row.capability_ == descriptor_.name_ && row.capability_version_ == descriptor_.version_ &&
           row.implementation_ == descriptor_.implementation_ && row.rule_ == st::call_rule::once && row.input_digest_ == digest_;
  }
};

auto has_receipt(st::capability_call const& row) -> bool {
  return row.state_ == st::call_state::finished && !row.reuses_ && row.finished_at_ && row.output_is_value_ && row.output_json_ &&
         row.capture_ == st::payload_capture::full;
}

// Earlier failures are irreversible at this boundary even when the engine would start another call.
// A valid retry may refer to one durable original receipt and any number of its memoized rows.
auto earlier_receipt(std::span<st::capability_call const> rows, identity const& wanted)
    -> std::expected<std::optional<std::int64_t>, std::string> {
  auto source = std::optional<std::int64_t>{};
  for (auto const& row : rows) {
    if (!wanted.matches(row) || row.attempt_id_ == wanted.claim_.attempt_.id_) {
      return std::unexpected("the session call conflicts with recorded call identity");
    }
    if (has_receipt(row) && !source) {
      source = row.id_;
    } else if (row.state_ != st::call_state::memoized || !source || row.reuses_ != source || !row.finished_at_) {
      return std::unexpected("an earlier session call has no unique durable receipt");
    }
  }
  return source;
}

auto confirmed(std::span<st::capability_call const> rows, identity const& wanted, std::optional<std::int64_t> earlier,
               std::string const& observed) -> bool {
  auto const current = std::ranges::find(rows, wanted.claim_.attempt_.id_, &st::capability_call::attempt_id_);
  if (current == rows.end() || current != std::prev(rows.end()) || !wanted.matches(*current)) {
    return false;
  }
  if (!earlier) {
    return rows.size() == 1 && has_receipt(*current) && current->output_json_ == observed;
  }
  if (current->state_ != st::call_state::memoized || current->reuses_ != earlier || !current->finished_at_) {
    return false;
  }
  auto const history = earlier_receipt(rows.first(rows.size() - 1), wanted);
  if (!history || *history != earlier) {
    return false;
  }
  auto const source = std::ranges::find(rows, *earlier, &st::capability_call::id_);
  return source != rows.end() && source->id_ < current->id_ && source->attempt_id_ != current->attempt_id_ &&
         wanted.matches(*source) && has_receipt(*source) && source->output_json_ == observed;
}

auto sha256_digest(std::string_view digest) -> bool {
  return digest.size() == 64 && std::ranges::all_of(digest, [](char character) {
           return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
         });
}

class dispatch_scope {
  struct slot {
    std::string                source_sha256_;
    std::optional<std::string> activity_id_{};
  };

  std::map<std::string, slot, std::less<>> _slots;
  std::mutex                               _mutex;
  std::string                              _root;
  bool                                     _typed_requests;

public:
  dispatch_scope(std::span<dispatch_slot const> slots, bool typed_requests) : _typed_requests(typed_requests) {
    for (auto const& approved : slots) {
      _slots.emplace(approved.input_sha256_, slot{.source_sha256_ = approved.source_sha256_});
    }
  }

  auto bind_root(std::string_view root) -> void {
    auto const lock = std::scoped_lock{_mutex};
    _root           = root;
  }

  auto permits(st::workflow_repository& workflows, identity const& wanted, std::string_view input, bool has_original_receipt)
      -> bool {
    auto const slot_digest = _typed_requests ? capabilities::session_replay::input_digest(input)
                                             : std::expected<std::string, std::string>{wanted.digest_};
    if (!slot_digest) {
      return false;
    }
    auto const projection = workflows.run(wanted.claim_.activity_.run_id_);
    if (!projection || !*projection) {
      return false;
    }
    auto const definition = workflows.definition((**projection).definition_id_);
    if (!definition || !*definition || !(**definition).modules_.empty()) {
      return false;
    }

    auto const lock     = std::scoped_lock{_mutex};
    auto       approved = _slots.find(*slot_digest);
    if (_root.empty() || (**projection).root_run_id_ != _root || approved == _slots.end() ||
        (**definition).source_sha256_ != approved->second.source_sha256_) {
      return false;
    }
    auto& used_by = approved->second.activity_id_;
    if (used_by) {
      return has_original_receipt && *used_by == wanted.claim_.activity_.id_;
    }
    if (has_original_receipt) {
      return false;
    }
    used_by = wanted.claim_.activity_.id_;
    return true;
  }
};

auto dispatch_refused() -> act::execution_result {
  return {.status_        = act::execution_status::failed,
          .result_json_   = std::nullopt,
          .error_class_   = "session_dispatch_refused",
          .error_message_ = "the activity did not match an available approved session slot",
          .error_json_    = R"({"code":"session_dispatch_refused","retryable":false})",
          .retry_after_   = std::nullopt};
}

class session_activity final : public ext::activity_handler {
  rt::runtime*&              _host;
  cap::capability_descriptor _descriptor;
  dispatch_scope*            _scope;

public:
  session_activity(rt::runtime*& host, cap::capability_descriptor descriptor, dispatch_scope* scope)
      : _host(host), _descriptor(std::move(descriptor)), _scope(scope) {
  }

  auto execute(engine::async::task_scope& /*owned_work*/, act::activity_context context)
      -> engine::async::task<act::execution_result> override {
    auto input = json::document::parse(context.claim_.activity_.input_json_);
    if (!input || !input->root().get_object()) {
      co_return unknown("the session activity requires a JSON object");
    }
    auto canonical = json::minify(input->root());
    if (!canonical) {
      co_return unknown("the session input could not be encoded");
    }
    auto const  wanted = identity{context.claim_, _descriptor, engine::crypto::sha256_hex(*canonical)};
    auto const  lookup = [&] { return _host->effects().calls(context.claim_.activity_.run_id_, context.claim_.activity_.id_); };
    auto* const store  = _host->store_executor();
    if (store != nullptr) {
      co_await engine::async::resume_on(*store);
    }
    auto       rows  = lookup();
    auto       calls = _host->attempt_calls_for(context.claim_, context.cancellation_);
    auto const earlier =
        rows ? earlier_receipt(*rows, wanted) : std::unexpected(std::string{"the session effect history could not be read"});
    auto const permitted =
        !_scope || (earlier && calls && _scope->permits(_host->workflows(), wanted, *canonical, earlier->has_value()));
    if (store != nullptr) {
      co_await engine::async::reschedule();
    }
    if (!calls) {
      co_return unknown("the session effect history could not be read");
    }
    if (!earlier) {
      co_return unknown(earlier.error());
    }
    if (!permitted) {
      co_return dispatch_refused();
    }
    auto outcome = co_await calls->call(capability_name, input->root(),
                                        {.rule_ = cap::call_default::once, .unclear_ = st::unclear_call::fail});
    if (!outcome) {
      co_return unknown("the session capability did not return a settled receipt");
    }
    auto const state =
        outcome->value_.at_key("outcome").and_then([](json::value value) { return value.get<std::string_view>(); });
    auto receipt = json::minify(outcome->value_.root());
    if (store != nullptr) {
      co_await engine::async::resume_on(*store);
    }
    rows = lookup();
    if (store != nullptr) {
      co_await engine::async::reschedule();
    }
    if (!state || state->empty() || !receipt || !rows || !confirmed(*rows, wanted, *earlier, *receipt)) {
      co_return unknown("the returned session receipt was not persisted");
    }
    if (*state == "unknown") {
      co_return unknown("the session capability reported an unknown outcome");
    }
    co_return act::execution_result{.status_        = act::execution_status::succeeded,
                                    .result_json_   = std::move(*receipt),
                                    .error_class_   = {},
                                    .error_message_ = {},
                                    .error_json_    = std::nullopt,
                                    .retry_after_   = std::nullopt};
  }
};

auto reserve_database(std::filesystem::path const& path) -> std::expected<void, std::string> {
  if (path.empty() || path == ":memory:" || path.native().contains('\0')) {
    return std::unexpected("a session run requires a new database path");
  }
  auto const fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0) {
    auto const error = std::error_code{errno, std::generic_category()};
    return std::unexpected(std::format("could not reserve a new session database: {}", error.message()));
  }
  if (::close(fd) != 0) {
    return std::unexpected("could not close the reserved session database");
  }
  return {};
}

struct frozen_submission {
  submission const&                candidate_;
  std::vector<rt::bundle_manifest> definitions_;
  std::string                      digest_;
};

auto freeze(submission const& candidate) -> std::expected<frozen_submission, std::string> {
  // This first path accepts small module-free fixture bundles and standalone Markdown attachments.
  constexpr auto max_bytes = 256U * 1024;
  if (candidate.bundles_.empty() || candidate.bundles_.size() > 16 || candidate.spec_.empty() ||
      candidate.spec_.size() > max_bytes || candidate.acceptance_.empty() || candidate.acceptance_.size() > max_bytes ||
      candidate.input_json_.size() > max_bytes || candidate.root_name_.empty() || candidate.root_name_.size() > 128 ||
      candidate.root_version_ == 0) {
    return std::unexpected("submission requires a bounded bundle inventory, root, input and both attachments");
  }
  auto input = json::document::parse(candidate.input_json_);
  if (!input || !input->root().get_object()) {
    return std::unexpected("submission input must be a JSON object");
  }
  auto snapshot     = frozen_submission{candidate, {}, {}};
  auto names        = std::set<std::string>{};
  auto root_present = false;
  auto material     = std::string{"centurion-session-submission-v1"};
  auto add          = [&](std::string_view bytes) { material += engine::crypto::sha256_hex(bytes); };
  add(candidate.root_name_);
  add(std::to_string(candidate.root_version_));
  add(candidate.input_json_);
  add(candidate.spec_);
  add(candidate.acceptance_);
  for (auto const& bundle : candidate.bundles_) {
    if (bundle.manifest_.empty() || bundle.manifest_.size() > max_bytes || bundle.entry_.empty() ||
        bundle.entry_.size() > max_bytes) {
      return std::unexpected("submission bundle files exceed the supported bounds");
    }
    auto manifest = rt::parse_bundle_manifest(bundle.manifest_, workflow_folders::convert_command);
    if (!manifest) {
      return std::unexpected(std::string{manifest.error().message()});
    }
    if (manifest->entry_ != "main.lua" || manifest->lua_version_ != "5.5" ||
        (manifest->engine_version_ != "lua-5.5-v6" && manifest->engine_version_ != "lua-5.5-v7") || !manifest->grants_.empty() ||
        !names.insert(manifest->name_).second) {
      return std::unexpected("submission bundles require unique names, main.lua, v6 or v7, and no authored grants");
    }
    root_present |= manifest->name_ == candidate.root_name_ && manifest->version_ == candidate.root_version_;
    manifest->source_                = bundle.entry_;
    manifest->source_sha256_         = engine::crypto::sha256_hex(manifest->source_);
    manifest->input_contract_sha256_ = engine::crypto::sha256_hex(manifest->input_contract_json_);
    add(bundle.manifest_);
    add(bundle.entry_);
    snapshot.definitions_.push_back(std::move(*manifest));
  }
  if (!root_present) {
    return std::unexpected("the selected root is absent from the submission");
  }
  snapshot.digest_ = engine::crypto::sha256_hex(material);
  return snapshot;
}

auto retain(frozen_submission const& snapshot, std::filesystem::path const& database) -> std::expected<void, std::string> {
  auto directory = database;
  directory += ".submission";
  if (::mkdir(directory.c_str(), 0700) != 0) {
    return std::unexpected("could not create the private submission evidence directory");
  }
  auto const write = [&](std::string_view name, std::string_view bytes) {
    auto file = std::ofstream{directory / name, std::ios::binary};
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    file.close();
    return file.good();
  };
  auto root = json::writer{}
                  .begin_object()
                  .key("name")
                  .value(snapshot.candidate_.root_name_)
                  .key("version")
                  .value(snapshot.candidate_.root_version_)
                  .end_object()
                  .finish();
  if (!root || !write("root.json", *root) || !write("spec.md", snapshot.candidate_.spec_) ||
      !write("acceptance.md", snapshot.candidate_.acceptance_) || !write("input.json", snapshot.candidate_.input_json_) ||
      !write("submission.sha256", snapshot.digest_ + "\n")) {
    return std::unexpected("could not retain the submission attachments");
  }
  for (auto index = std::size_t{0}; index < snapshot.candidate_.bundles_.size(); ++index) {
    auto const& bundle = snapshot.candidate_.bundles_[index];
    if (!write(std::format("bundle-{}.json", index), bundle.manifest_) ||
        !write(std::format("bundle-{}.lua", index), bundle.entry_)) {
      return std::unexpected("could not retain the submission bundle bytes");
    }
  }
  return {};
}

auto install(rt::runtime& host, frozen_submission const& snapshot, std::string const& limits)
    -> std::expected<void, std::string> {
  auto const installed_at = rt::utc_now();
  for (auto const& manifest : snapshot.definitions_) {
    auto const is_root = manifest.name_ == snapshot.candidate_.root_name_;
    auto grants    = is_root ? std::vector{st::capability_grant{capability_name, limits}} : std::vector<st::capability_grant>{};
    auto installed = host.bundles().install({
        .id_           = host.new_identifier(),
        .identity_     = {.name_                  = manifest.name_,
                          .version_               = manifest.version_,
                          .input_contract_json_   = manifest.input_contract_json_,
                          .input_contract_sha256_ = manifest.input_contract_sha256_,
                          .authorized_principals_ = {principal_name},
                          .grants_                = std::move(grants),
                          .pools_                 = manifest.pools_,
                          .manifest_json_         = manifest.manifest_json_},
        .definition_   = {.id_                    = host.new_identifier(),
                          .name_                  = manifest.name_,
                          .version_               = manifest.version_,
                          .source_                = manifest.source_,
                          .source_sha256_         = manifest.source_sha256_,
                          .lua_version_           = manifest.lua_version_,
                          .engine_version_        = manifest.engine_version_,
                          .capabilities_json_     = "{}",
                          .default_policy_json_   = "{}",
                          .origin_                = st::workflow_origin::file,
                          .created_by_session_id_ = std::nullopt,
                          .created_at_            = installed_at},
        .installed_at_ = installed_at,
    });
    if (!installed) {
      return std::unexpected(std::string{installed.error().message()});
    }
    auto published = host.bundles().publish(manifest.name_, manifest.version_, installed_at);
    if (!published) {
      return std::unexpected(std::string{published.error().message()});
    }
  }
  return {};
}

auto run_private(request const& invocation, frozen_submission const* submitted = nullptr)
    -> std::expected<engine::store::workflow_run, std::string> {
  if (!invocation.implementation_ || (!submitted && invocation.source_.empty()) ||
      invocation.timeout_ <= std::chrono::milliseconds::zero()) {
    return std::unexpected("a trusted workflow, session capability and positive timeout are required");
  }
  auto const descriptor = invocation.implementation_->descriptor();
  if (descriptor.name_ != capability_name || descriptor.version_ != 1 || descriptor.default_ != cap::call_default::once) {
    return std::unexpected("the trusted entry requires session.run v1 with once semantics");
  }
  auto limits = json::document::parse(invocation.limits_json_);
  if (!limits || !limits->root().get_object()) {
    return std::unexpected("the session grant limits must be a JSON object");
  }
  auto canonical = json::minify(limits->root());
  if (!canonical) {
    return std::unexpected("the session grant limits could not be encoded");
  }
  auto scope = std::optional<dispatch_scope>{};
  if (invocation.dispatch_slots_) {
    auto const& slots = *invocation.dispatch_slots_;
    auto        seen  = std::set<std::string_view>{};
    if (slots.empty() || std::ranges::any_of(slots, [&](dispatch_slot const& approved) {
          return !sha256_digest(approved.source_sha256_) || !sha256_digest(approved.input_sha256_) ||
                 !seen.insert(approved.input_sha256_).second;
        })) {
      return std::unexpected("scoped session dispatch requires unique, valid slot digests");
    }
    scope.emplace(slots, submitted != nullptr);
  }
  if (auto reserved = reserve_database(invocation.database_); !reserved) {
    return std::unexpected(std::move(reserved.error()));
  }

  auto executor   = engine::async::thread_executor{};
  auto extensions = make_extensions(executor);
  if (!extensions) {
    return std::unexpected(std::string{extensions.error().message()});
  }
  auto*      runtime    = static_cast<rt::runtime*>(nullptr);
  auto const activity   = ext::activity_descriptor{.namespace_               = "centurion",
                                                   .name_                    = "session_run",
                                                   .contract_version_        = 1,
                                                   .input_schema_digest_     = descriptor.input_schema_digest_,
                                                   .result_schema_digest_    = descriptor.output_schema_digest_,
                                                   .result_nullable_         = false,
                                                   .effect_                  = st::activity_effect::at_most_once,
                                                   .required_capabilities_   = {capability_name},
                                                   .max_concurrent_attempts_ = invocation.concurrency_};
  auto       registered = (*extensions)
                              ->register_extension(
                                  activity,
                                  [&runtime, descriptor, &scope] {
                              return std::make_unique<session_activity>(runtime, descriptor, scope ? &*scope : nullptr);
                                  },
                                  executor);
  if (!registered) {
    return std::unexpected(std::string{registered.error().message()});
  }
  if (auto authorized = (*extensions)->authorize(activity.qualified_name(), {capability_name}); !authorized) {
    return std::unexpected(std::string{authorized.error().message()});
  }

  auto options          = runtime_options(invocation.database_, *extensions);
  options.capabilities_ = {invocation.implementation_};
  options.grant_policy_ = [grant = *canonical](std::string_view                      principal,
                                               std::span<st::capability_grant const> grants) -> std::expected<void, std::string> {
    if (principal != principal_name || grants.size() != 1 || grants.front().capability_ != capability_name ||
        grants.front().limits_json_ != grant) {
      return std::unexpected("this runtime admits only its trusted session workflow grant");
    }
    return {};
  };
  auto host = rt::runtime::open(options);
  if (!host) {
    return std::unexpected(std::string{host.error().message()});
  }
  runtime = &*host;
  if (invocation.bundles_) {
    auto installed = rt::install_bundles(
        host->bundles(), *invocation.bundles_, [&] { return host->new_identifier(); }, rt::utc_now(), host->lua_modules(),
        workflow_folders::convert_command);
    if (!installed) {
      return std::unexpected(std::string{installed.error().message()});
    }
  }
  if (submitted) {
    if (auto retained = retain(*submitted, invocation.database_); !retained) {
      return std::unexpected(retained.error());
    }
    if (auto installed = install(*host, *submitted, *canonical); !installed) {
      return std::unexpected(installed.error());
    }
  }
  auto lock    = std::optional<engine::transport::daemon_lock>{};
  auto queries = std::optional<engine::transport::server>{};
  if (invocation.query_socket_) {
    auto acquired = engine::transport::daemon_lock::acquire(invocation.database_);
    if (!acquired) {
      return std::unexpected(std::string{acquired.error().message()});
    }
    lock.emplace(std::move(*acquired));
    auto serving = engine::transport::server::start(*host, *lock, {.socket_ = *invocation.query_socket_, .read_only_ = true});
    if (!serving) {
      return std::unexpected(std::string{serving.error().message()});
    }
    queries.emplace(std::move(*serving));
  }
  auto const effects = rt::run_effects{.capture_ = st::effect_capture::full, .unclear_ = st::unclear_call::fail};
  auto       started =
      submitted ? rt::start_bundle_run(*host, rt::bundle_start{.name_        = submitted->candidate_.root_name_,
                                                               .version_     = submitted->candidate_.root_version_,
                                                               .input_json_  = submitted->candidate_.input_json_,
                                                               .principal_   = principal_name,
                                                               .request_key_ = submitted->digest_,
                                                               .auto_resume_ = false,
                                                               .effects_     = effects})
                : rt::start_script_run(*host,
                                       rt::script_start{.source_         = invocation.source_,
                                                        .name_           = "session-run",
                                                        .engine_version_ = "lua-5.5-v6",
                                                        .input_json_     = invocation.input_json_,
                                                        .principal_      = principal_name,
                                                        .auto_resume_    = false,
                                                        .grants_ = {{.capability_ = capability_name, .limits_json_ = *canonical}},
                                                        .effects_ = effects});
  if (!started) {
    return std::unexpected(std::string{started.error().message()});
  }
  if (scope) {
    scope->bind_root(started->id_);
  }
  auto settled = host->run_until_settled(started->id_, invocation.timeout_);
  if (!settled) {
    return std::unexpected(std::string{settled.error().message()});
  }
  if (settled->outcome_ != engine::scheduler::wait_outcome::settled || !settled->run_) {
    return std::unexpected(std::format("session workflow {} did not settle", started->id_));
  }
  return std::move(*settled->run_);
}

} // namespace

auto run(request const& invocation) -> std::expected<engine::store::workflow_run, std::string> {
  return run_private(invocation);
}

auto submission_digest(submission const& candidate) -> std::expected<std::string, std::string> {
  return freeze(candidate).transform([](frozen_submission&& snapshot) { return std::move(snapshot.digest_); });
}

auto preflight(submission const& candidate, preflight_request invocation)
    -> std::expected<engine::store::workflow_run, std::string> {
  auto snapshot = freeze(candidate);
  if (!snapshot) {
    return std::unexpected(snapshot.error());
  }
  if (snapshot->digest_ != invocation.approved_sha256_) {
    return std::unexpected("submission differs from the approved digest");
  }
  if (invocation.concurrency_ == 0 || invocation.concurrency_ > invocation.slots_.size()) {
    return std::unexpected("preflight concurrency must be within the approved slot count");
  }
  auto inputs = std::set<std::string_view>{};
  for (auto const& record : invocation.records_) {
    inputs.insert(record.input_sha256_);
  }
  if (inputs.size() != invocation.slots_.size() || std::ranges::any_of(invocation.slots_, [&](dispatch_slot const& slot) {
        return !inputs.erase(slot.input_sha256_) ||
               !std::ranges::contains(snapshot->definitions_, slot.source_sha256_, &rt::bundle_manifest::source_sha256_);
      })) {
    return std::unexpected("preflight slots must match the frozen definitions and replay records");
  }
  auto replay = capabilities::session_replay::make(std::move(invocation.records_));
  if (!replay) {
    return std::unexpected(replay.error());
  }
  return run_private({.database_       = std::move(invocation.database_),
                      .source_         = {},
                      .limits_json_    = std::move(invocation.limits_json_),
                      .implementation_ = std::move(*replay),
                      .timeout_        = invocation.timeout_,
                      .concurrency_    = invocation.concurrency_,
                      .dispatch_slots_ = std::move(invocation.slots_)},
                     &*snapshot);
}

auto run_admitted(submission const& candidate, std::string_view approved_sha256, request const& invocation)
    -> std::expected<engine::store::workflow_run, std::string> {
  auto snapshot = freeze(candidate);
  if (!snapshot) {
    return std::unexpected(snapshot.error());
  }
  if (snapshot->digest_ != approved_sha256) {
    return std::unexpected("live submission differs from the checked candidate digest");
  }
  if (!invocation.dispatch_slots_ || invocation.concurrency_ == 0 ||
      invocation.concurrency_ > invocation.dispatch_slots_->size() || invocation.bundles_ || !invocation.source_.empty() ||
      std::ranges::any_of(*invocation.dispatch_slots_, [&](dispatch_slot const& slot) {
        return !std::ranges::contains(snapshot->definitions_, slot.source_sha256_, &rt::bundle_manifest::source_sha256_);
      })) {
    return std::unexpected("live submission requires bounded slots from its frozen inventory");
  }
  return run_private(invocation, &*snapshot);
}

} // namespace centurion::host::session_run
