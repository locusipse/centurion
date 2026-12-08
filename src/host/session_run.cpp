/// @file
/// @brief Verifies a persisted once receipt before making the session activity result visible to Lua.
module;

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

module centurion.host.session_run;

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
  st::activity_claim const&         claim;
  cap::capability_descriptor const& descriptor;
  std::string                       digest;

  auto matches(st::capability_call const& row) const -> bool {
    return row.run_id_ == claim.activity_.run_id_ && row.activity_id_ == claim.activity_.id_ && row.position_ == 0 &&
           row.capability_ == descriptor.name_ && row.capability_version_ == descriptor.version_ &&
           row.implementation_ == descriptor.implementation_ && row.rule_ == st::call_rule::once && row.input_digest_ == digest;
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
    if (!wanted.matches(row) || row.attempt_id_ == wanted.claim.attempt_.id_) {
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
  auto const current = std::ranges::find(rows, wanted.claim.attempt_.id_, &st::capability_call::attempt_id_);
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

public:
  explicit dispatch_scope(std::span<dispatch_slot const> slots) {
    for (auto const& approved : slots) {
      _slots.emplace(approved.input_sha256_, slot{.source_sha256_ = approved.source_sha256_});
    }
  }

  auto bind_root(std::string_view root) -> void {
    auto const lock = std::scoped_lock{_mutex};
    _root           = root;
  }

  auto permits(st::workflow_repository& workflows, identity const& wanted, bool has_original_receipt) -> bool {
    auto const projection = workflows.run(wanted.claim.activity_.run_id_);
    if (!projection || !*projection) {
      return false;
    }
    auto const definition = workflows.definition((**projection).definition_id_);
    if (!definition || !*definition || !(**definition).modules_.empty()) {
      return false;
    }

    auto const lock     = std::scoped_lock{_mutex};
    auto       approved = _slots.find(wanted.digest);
    if (_root.empty() || (**projection).root_run_id_ != _root || approved == _slots.end() ||
        (**definition).source_sha256_ != approved->second.source_sha256_) {
      return false;
    }
    auto& used_by = approved->second.activity_id_;
    if (used_by) {
      return has_original_receipt && *used_by == wanted.claim.activity_.id_;
    }
    if (has_original_receipt) {
      return false;
    }
    used_by = wanted.claim.activity_.id_;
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
    auto const permitted = !_scope || (earlier && calls && _scope->permits(_host->workflows(), wanted, earlier->has_value()));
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

} // namespace

auto run(request const& invocation) -> std::expected<engine::store::workflow_run, std::string> {
  if (!invocation.implementation_ || invocation.source_.empty() || invocation.timeout_ <= std::chrono::milliseconds::zero()) {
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
    scope.emplace(slots);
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
        host->bundles(), *invocation.bundles_, [&] { return host->new_identifier(); }, rt::utc_now(), host->lua_modules());
    if (!installed) {
      return std::unexpected(std::string{installed.error().message()});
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
  auto started = rt::start_script_run(
      *host, rt::script_start{.source_         = invocation.source_,
                              .name_           = "session-run",
                              .engine_version_ = "lua-5.5-v6",
                              .input_json_     = invocation.input_json_,
                              .principal_      = principal_name,
                              .auto_resume_    = false,
                              .grants_         = {{.capability_ = capability_name, .limits_json_ = *canonical}},
                              .effects_        = {.capture_ = st::effect_capture::full, .unclear_ = st::unclear_call::fail}});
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

} // namespace centurion::host::session_run
