/// @file
/// @brief The `workspace.take` capability.
module centurion.capabilities.workspace_take;

import std;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.log;
import centurion.capabilities.agent_contract;
import centurion.capabilities.agent_run;
import centurion.capabilities.session_stdout;
import centurion.capabilities.store_capability;
import centurion.capabilities.telemetry;
import centurion.capabilities.workspace_changes;
import centurion.store;

namespace centurion::capabilities::workspace_take {
namespace {

namespace cap   = engine::capability;
namespace json  = engine::json;
namespace async = engine::async;

constexpr engine::log::logger workspace_log{"centurion.workspace"};

constexpr auto input_schema = std::string_view{
    R"({"type":"object","required":["activity_id"],"additionalProperties":false,"properties":{"activity_id":{"type":"string","pattern":"^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$"}}})"};
constexpr auto result_schema = std::string_view{
    R"({"type":"object","required":["outcome","kept_commit","base_commit","state_commit","files"],"additionalProperties":false,"properties":{"outcome":{"enum":["taken","unchanged"]},"kept_commit":{"type":"string","pattern":"^[0-9a-f]{40}$"},"base_commit":{"type":"string","pattern":"^[0-9a-f]{40}$"},"state_commit":{"type":"string","pattern":"^[0-9a-f]{40}$"},"files":{"type":"integer","minimum":0}}})"};

[[nodiscard]] auto fixed(std::string_view text) -> std::unexpected<std::string> {
  return std::unexpected{std::string{text}};
}

[[nodiscard]] auto lowercase_uuid(std::string_view text) -> bool {
  if (text.size() != 36) {
    return false;
  }
  for (auto index = std::size_t{}; index < text.size(); ++index) {
    auto const dash = index == 8 || index == 13 || index == 18 || index == 23;
    auto const c    = text[index];
    if (dash ? c != '-' : !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] auto shown(std::string_view path) -> std::string {
  auto text = workspace_changes::sanitize_utf8(path);
  std::ranges::replace_if(text, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; }, '?');
  return text;
}

[[nodiscard]] auto result_json(agent_run::take_result const& made) -> std::optional<std::string> {
  auto w = json::writer{};
  w.begin_object()
      .key("outcome")
      .value(made.outcome_ == agent_run::take_outcome::taken ? "taken" : "unchanged")
      .key("kept_commit")
      .value(std::string_view{made.kept_commit_})
      .key("base_commit")
      .value(std::string_view{made.base_commit_})
      .key("state_commit")
      .value(std::string_view{made.state_commit_})
      .key("files")
      .value(static_cast<std::uint64_t>(made.files_))
      .end_object();
  auto text = w.finish();
  return text ? std::optional<std::string>{std::move(*text)} : std::nullopt;
}

class workspace_taker {
  cap::capability_descriptor _descriptor{.name_                 = std::string{capability_name},
                                         .version_              = 1,
                                         .input_schema_digest_  = input_schema_sha256(),
                                         .output_schema_digest_ = result_schema_sha256(),
                                         .limits_schema_digest_ =
                                             engine::crypto::sha256_hex(workspace_changes::limits_schema_json()),
                                         .default_        = cap::call_default::run_again,
                                         .implementation_ = std::string{implementation}};
  agent_run::options         _settings;
  store_capability::options  _store;

  /// Writes the row that names the state the take set the worktree to, so a run that resumes from this one can set its worktree
  /// to it. A failure is logged and never fails the call: the work is in the worktree, and a resume finds no state here.
  void record_state(cap::capability_context const& context, agent_run::take_result const& made) const {
    auto const fail = [&](std::string_view code, std::string_view message) {
      workspace_log.warn("worktree state not recorded",
                         {{"run_id", context.run_id_}, {"error_code", code}, engine::log::field::local("error", message)});
    };
    if (!_store.file_ || _store.identity_.empty()) {
      return;
    }
    auto writer = centurion::store::open_writer(*_store.file_, _store.identity_);
    if (!writer) {
      return fail(centurion::store::code_name(writer.error().code()), writer.error().message());
    }
    auto const put = centurion::store::put_call_state(*writer, {.root_run_id_  = context.root_run_id_,
                                                                .run_id_       = context.run_id_,
                                                                .activity_id_  = context.activity_id_,
                                                                .base_commit_  = made.worktree_base_,
                                                                .state_commit_ = made.state_commit_,
                                                                .store_path_   = made.store_.string(),
                                                                .sequence_     = made.sequence_});
    if (!put) {
      fail(centurion::store::code_name(put.error().code()), put.error().message());
    }
  }

public:
  static constexpr auto admission_policy = capability::admission::installed_bundles_only(
      "take_admission_refused", "only an installed bundle may take the kept work of a call");
  static constexpr auto pool = capability::pool_size{.workers_ = 2, .capacity_ = 16};
  using limits               = workspace_changes::limits;

  static auto parse_limits(std::string_view text) -> std::expected<limits, std::string> {
    return workspace_changes::validate_limits(text);
  }

  /// A start also needs the repository to be on disk.
  static auto verify_grant(limits const& granted) -> std::expected<void, std::string> {
    return agent_contract::verify_repository(granted.repository_);
  }

  workspace_taker(agent_run::options settings, store_capability::options store)
      : _settings(std::move(settings)), _store(std::move(store)) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& {
    return _descriptor;
  }

  auto run(cap::capability_context context, json::value input, limits const& granted, capability::lazy_pool& workers)
      -> async::task<cap::call_outcome> {
    auto const input_text = json::minify(input);
    auto const kept       = input_text ? validate_input(*input_text)
                                       : std::expected<std::string, std::string>{std::unexpected("the input is not valid JSON")};
    if (!kept) {
      co_return centurion::capability::refuse("invalid_input", kept.error());
    }
    auto where = agent_run::scope{.root_run_id_ = context.root_run_id_,
                                  .run_id_      = context.run_id_,
                                  .activity_id_ = context.activity_id_,
                                  .origin_      = "file",
                                  .deadline_    = context.deadline_.value_or(std::chrono::steady_clock::time_point::max()),
                                  .stop_        = context.cancellation_,
                                  .launching_   = {}};
    co_await async::resume_on(workers.get());
    auto const made = agent_run::take(where, std::filesystem::path{granted.repository_}, _settings, *kept);
    if (!made) {
      auto const& failure = made.error();
      using kind          = agent_run::take_failure_kind;
      switch (failure.kind_) {
      case kind::nothing_kept:
        co_return centurion::capability::refuse("take_nothing_kept", failure.detail_);
      case kind::worktree_busy:
        co_return centurion::capability::refuse("take_worktree_busy", failure.detail_);
      case kind::conflict:
        telemetry::took(context, {.kept_activity_id_ = *kept,
                                  .kept_commit_      = {},
                                  .state_commit_     = {},
                                  .conflicts_        = failure.conflicts_.size(),
                                  .files_            = 0,
                                  .conflicted_       = true});
        co_return centurion::capability::refuse("take_conflict", conflict_message(*kept, failure.conflicts_));
      case kind::worktree_changed:
        co_return centurion::capability::refuse("take_worktree_changed", failure.detail_);
      case kind::failed:
        co_return centurion::capability::refuse("take_failed", failure.detail_);
      }
      co_return centurion::capability::refuse("take_failed", failure.detail_);
    }
    if (made->sequence_ != 0) {
      record_state(context, *made);
    }
    telemetry::took(context, {.kept_activity_id_ = *kept,
                              .kept_commit_      = made->kept_commit_,
                              .state_commit_     = made->state_commit_,
                              .conflicts_        = 0,
                              .files_            = made->files_,
                              .conflicted_       = false});
    auto text = result_json(*made);
    if (!text) {
      co_return centurion::capability::refuse("take_failed", "the take result could not be encoded");
    }
    auto value    = json::document::parse(*text);
    auto recorded = json::document::parse(*text);
    if (!value || !recorded) {
      co_return centurion::capability::refuse("take_failed", "the take result could not be encoded");
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
  }
};

} // namespace

/// @cond implementation
auto input_schema_json() -> std::string_view {
  return input_schema;
}
auto result_schema_json() -> std::string_view {
  return result_schema;
}
auto input_schema_sha256() -> std::string {
  return engine::crypto::sha256_hex(input_schema);
}
auto result_schema_sha256() -> std::string {
  return engine::crypto::sha256_hex(result_schema);
}

auto validate_input(std::string_view input_json) -> std::expected<std::string, std::string> {
  if (input_json.empty() || input_json.size() > 256) {
    return fixed("the input is empty or too large");
  }
  auto const document = session_stdout::strict_object(input_json);
  if (!document) {
    return fixed("the input is not one JSON object with unique keys");
  }
  auto const object = document->root().get_object();
  if (!object) {
    return fixed("the input is not one JSON object with unique keys");
  }
  for (auto const entry : *object) {
    if (entry.key_ != "activity_id") {
      return fixed("the input must have exactly activity_id");
    }
  }
  auto const id = document->root().at_key("activity_id").and_then([](json::value v) { return v.get<std::string_view>(); });
  if (!id || !lowercase_uuid(*id)) {
    return fixed("activity_id must be the lowercase UUID of an isolated call");
  }
  return std::string{*id};
}

auto conflict_message(std::string_view kept_activity_id, std::vector<std::string> const& paths) -> std::string {
  auto text  = std::format("the kept work of call {} conflicts with the run's worktree in {} {}", kept_activity_id, paths.size(),
                           paths.size() == 1 ? "path" : "paths");
  auto first = true;
  for (auto const& path : paths) {
    auto const next = (first ? std::string{": "} : std::string{", "}) + shown(path);
    // Room is kept for the cut mark.
    if (text.size() + next.size() + 3 > max_message_bytes) {
      text += first ? ": ..." : ", ...";
      return text.size() > max_message_bytes ? text.substr(0, max_message_bytes) : text;
    }
    text += next;
    first = false;
  }
  return text;
}

auto make(agent_run::options settings, store_capability::options store) -> std::shared_ptr<capability::declared_capability> {
  return capability::make<workspace_taker>(std::move(settings), std::move(store));
}
/// @endcond

} // namespace centurion::capabilities::workspace_take
