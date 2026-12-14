/// @file
/// @brief The `workspace.changes` capability (ADR-0089 section 7, ADR-0095).
module centurion.host.workspace_capability;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.store;
import centurion.host.agent_run;
import centurion.host.store_capability;
import centurion.host.workspace_changes;
import centurion.store;

namespace centurion::host::workspace_capability {
namespace {

namespace cap    = engine::capability;
namespace json   = engine::json;
namespace async  = engine::async;
namespace st     = engine::store;
namespace policy = workspace_changes;
namespace store  = centurion::store;

constexpr auto pool_workers  = std::size_t{2};
constexpr auto pool_capacity = std::size_t{16};

auto refuse(std::string code, std::string message, bool retryable = false) -> cap::call_outcome {
  return std::unexpected(
      cap::capability_failure{.code_ = std::move(code), .message_ = std::move(message), .retryable_ = retryable});
}

// The result of a snapshot as a workflow sees it: the stored snapshot, in the shape `workspace_changes::encode` gives.
auto snapshot_value(store::workspace_snapshot const& snapshot) -> std::optional<json::document> {
  auto w = json::writer{};
  w.begin_object()
      .key("base_commit")
      .value(std::string_view{snapshot.base_commit_})
      .key("head")
      .value(std::string_view{snapshot.head_});
  w.key("files").begin_array();
  for (auto const& file : snapshot.files_) {
    auto const status = std::string{file.status_};
    w.begin_object().key("path").value(std::string_view{file.path_});
    if (file.path_truncated_) {
      w.key("path_truncated").value(true);
    }
    w.key("status").value(std::string_view{status});
    if (file.uncommitted_) {
      w.key("uncommitted").value(true);
    }
    w.key("added").value(file.added_).key("removed").value(file.removed_).end_object();
  }
  w.end_array().key("diff").value(std::string_view{snapshot.diff_}).key("truncated").value(snapshot.truncated_).end_object();
  auto text = w.finish();
  if (!text) {
    return std::nullopt;
  }
  auto document = json::document::parse(*text);
  return document ? std::optional<json::document>{std::move(*document)} : std::nullopt;
}

// What the effect log keeps: a reference to the stored row, never the snapshot.
auto snapshot_reference(std::string_view key, std::string_view sha256) -> std::optional<json::document> {
  auto w    = json::writer{};
  auto text = w.begin_object()
                  .key("record")
                  .value("workspace_snapshot")
                  .key("key")
                  .value(key)
                  .key("sha256")
                  .value(sha256)
                  .end_object()
                  .finish();
  if (!text) {
    return std::nullopt;
  }
  auto document = json::document::parse(*text);
  return document ? std::optional<json::document>{std::move(*document)} : std::nullopt;
}

// The snapshot a reader reported, as the store keeps it. `snapshot()` produced the text within the bounds, so the store's
// own validation is the check that it fits the table.
auto parse_snapshot(std::string_view text, std::string label) -> std::optional<store::workspace_snapshot> {
  auto const document = json::document::parse(text);
  if (!document) {
    return std::nullopt;
  }
  auto const root       = document->root();
  auto       base       = root.at_key("base_commit").and_then([](json::value const& v) { return v.get<std::string>(); });
  auto       head       = root.at_key("head").and_then([](json::value const& v) { return v.get<std::string>(); });
  auto       diff       = root.at_key("diff").and_then([](json::value const& v) { return v.get<std::string>(); });
  auto       truncated  = root.at_key("truncated").and_then([](json::value const& v) { return v.get<bool>(); });
  auto const files_list = root.at_key("files").and_then([](json::value const& v) { return v.get_array(); });
  if (!base || !head || !diff || !truncated || !files_list) {
    return std::nullopt;
  }
  auto snapshot = store::workspace_snapshot{.label_       = std::move(label),
                                            .base_commit_ = std::move(*base),
                                            .head_        = std::move(*head),
                                            .files_       = {},
                                            .diff_        = std::move(*diff),
                                            .truncated_   = *truncated};
  for (auto const item : *files_list) {
    auto path    = item.at_key("path").and_then([](json::value const& v) { return v.get<std::string>(); });
    auto status  = item.at_key("status").and_then([](json::value const& v) { return v.get<std::string>(); });
    auto added   = item.at_key("added").and_then([](json::value const& v) { return v.get<std::uint64_t>(); });
    auto removed = item.at_key("removed").and_then([](json::value const& v) { return v.get<std::uint64_t>(); });
    if (!path || !status || status->size() != 1 || !added || !removed) {
      return std::nullopt;
    }
    snapshot.files_.push_back(store::snapshot_file{.path_           = std::move(*path),
                                                   .status_         = status->front(),
                                                   .added_          = *added,
                                                   .removed_        = *removed,
                                                   .path_truncated_ = item.at_key("path_truncated").has_value(),
                                                   .uncommitted_    = item.at_key("uncommitted").has_value()});
  }
  return snapshot;
}

class workspace_changes_capability final : public cap::capability {
  cap::capability_descriptor                _descriptor{.name_                 = std::string{policy::capability_name},
                                                        .version_              = 1,
                                                        .input_schema_digest_  = policy::input_schema_sha256(),
                                                        .output_schema_digest_ = policy::result_schema_sha256(),
                                                        .limits_schema_digest_ = policy::limits_schema_sha256(),
                                                        .default_              = cap::call_default::run_again,
                                                        .implementation_       = std::string{policy::implementation}};
  agent_run::options                        _settings;
  store_capability::options                 _store;
  std::once_flag                            _started;
  std::unique_ptr<async::blocking_executor> _pool;

  // The pool is made on the first call, so a runtime that never reads a workspace holds no threads.
  auto pool() -> async::blocking_executor& {
    std::call_once(_started, [this] {
      _pool = std::make_unique<async::blocking_executor>(
          async::blocking_executor_config{.worker_count_ = pool_workers, .queue_capacity_ = pool_capacity});
    });
    return *_pool;
  }

  // Everything a snapshot call does after it is on a worker: the stored snapshot under the key, else a read of git, which is
  // recorded when it succeeded. Nothing but a successful snapshot is written, and an existing row is never replaced.
  auto snapshot_call(cap::capability_context const& context, policy::call_input const& call, policy::limits const& granted,
                     std::optional<std::filesystem::path> const& worktree) -> cap::call_outcome {
    auto const& key = *call.key_;
    // A store that is not set up cannot record the snapshot. A call that finds nothing to snapshot needs no store.
    auto const stored = _store.file_ && !_store.identity_.empty();
    if (stored) {
      auto opened = store::open_reader(*_store.file_, _store.identity_);
      if (!opened) {
        return refuse("store_unavailable", std::string{opened.error().message()},
                      opened.error().code() != store::error_code::version_skew);
      }
      if (*opened) {
        // A workflow acts on what it reads, so it does not read a store that belongs to another engine database.
        if (!(*opened)->warning_.empty()) {
          return refuse("store_mismatch", (*opened)->warning_);
        }
        auto found = store::get_workspace_snapshot((*opened)->connection_, context.root_run_id_, context.run_id_, key);
        if (!found) {
          return refuse("store_unavailable", std::string{found.error().message()}, true);
        }
        if (*found) {
          return reply(**found);
        }
      }
    }
    auto text = std::string{};
    if (!worktree) {
      text = policy::no_worktree_json();
    } else {
      text = policy::snapshot(
          policy::request{.worktree_   = *worktree,
                          .repository_ = granted.repository_,
                          .git_        = _settings.git_,
                          .stop_       = context.cancellation_,
                          .deadline_   = context.deadline_.value_or(std::chrono::steady_clock::time_point::max())});
    }
    auto const document = json::document::parse(text);
    if (!document) {
      return refuse("workspace_result_refused", "the workspace result could not be encoded");
    }
    if (document->root().at_key("error").has_value()) {
      // no_worktree and git_failed are values a workflow handles; they record nothing.
      auto value    = json::document::parse(text);
      auto recorded = json::document::parse(text);
      if (!value || !recorded) {
        return refuse("workspace_result_refused", "the workspace result could not be encoded");
      }
      return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
    }
    auto snapshot = parse_snapshot(text, call.label_);
    if (!snapshot) {
      return refuse("workspace_result_refused", "the workspace result could not be read");
    }
    if (!stored) {
      return refuse("store_unavailable",
                    _store.file_ ? "the host names no engine database for the store" : "no store is configured");
    }
    auto opened = store::open_writer(*_store.file_, _store.identity_);
    if (!opened) {
      switch (opened.error().code()) {
      case store::error_code::store_mismatch:
        return refuse("store_mismatch", std::string{opened.error().message()});
      case store::error_code::version_skew:
      case store::error_code::migration_required:
        return refuse("store_unavailable", std::string{opened.error().message()});
      default:
        return refuse("store_unavailable", std::string{opened.error().message()}, true);
      }
    }
    auto put = store::put_workspace_snapshot(*opened, context.root_run_id_, context.run_id_, key, *snapshot);
    if (!put) {
      return refuse("store_unavailable", std::string{put.error().message()},
                    put.error().code() != store::error_code::invalid_input);
    }
    return reply(put->stored_);
  }

  static auto reply(store::stored_workspace_snapshot const& row) -> cap::call_outcome {
    auto value    = snapshot_value(row.content_);
    auto recorded = snapshot_reference(row.call_key_, row.sha256_);
    if (!value || !recorded) {
      return refuse("workspace_result_refused", "the workspace result could not be encoded");
    }
    return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
  }

public:
  workspace_changes_capability(agent_run::options settings, store_capability::options store)
      : _settings(std::move(settings)), _store(std::move(store)) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  auto call(cap::capability_context context, json::value input, json::value limits) -> async::task<cap::call_outcome> override {
    // Admission: the same allowlist as agent.run, for the run's code and for whoever fixed its grants.
    if (context.caller_.origin_ != st::workflow_origin::file || context.granted_by_.origin_ != st::workflow_origin::file) {
      co_return refuse("workspace_admission_refused", "only an installed bundle may read the workspace");
    }
    auto const limits_text = json::minify(limits);
    auto const granted     = limits_text ? policy::validate_limits(*limits_text)
                                         : std::expected<policy::limits, std::string>{std::unexpected("the grant is not valid")};
    if (!granted) {
      co_return refuse("workspace_admission_refused", "the workspace.changes grant is not valid");
    }
    auto const input_text = json::minify(input);
    auto const call = input_text ? policy::validate_input(*input_text)
                                 : std::expected<policy::call_input, std::string>{std::unexpected("the input is not valid JSON")};
    if (!call) {
      // The label only names the call in the record; it never reaches git.
      co_return refuse("workspace_input_refused", call.error());
    }

    // A call with a branch asks the repository, not the worktree: no worktree exists before the first agent call.
    if (call->branch_) {
      co_await async::resume_on(pool());
      auto const text = policy::branch_exists(
          policy::request{.worktree_   = {},
                          .repository_ = granted->repository_,
                          .git_        = _settings.git_,
                          .stop_       = context.cancellation_,
                          .deadline_   = context.deadline_.value_or(std::chrono::steady_clock::time_point::max())},
          *call->branch_);
      auto value    = json::document::parse(text);
      auto recorded = json::document::parse(text);
      if (!value || !recorded) {
        co_return refuse("workspace_result_refused", "the workspace result could not be encoded");
      }
      co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
    }
    auto const worktree = agent_run::worktree_path(context.root_run_id_, _settings);
    co_await async::resume_on(pool());
    co_return snapshot_call(context, *call, *granted, worktree);
  }
};

} // namespace

/// @cond implementation
auto make(agent_run::options settings, store_capability::options store) -> std::shared_ptr<engine::capability::capability> {
  return std::make_shared<workspace_changes_capability>(std::move(settings), std::move(store));
}
/// @endcond

} // namespace centurion::host::workspace_capability
