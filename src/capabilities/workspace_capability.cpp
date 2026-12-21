/// @file
/// @brief The `workspace.changes` capability.
module centurion.capabilities.workspace_capability;

import std;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.capabilities.agent_contract;
import centurion.capabilities.agent_run;
import centurion.capabilities.store_capability;
import centurion.capabilities.workspace_changes;
import centurion.store;

namespace centurion::capabilities::workspace_capability {
namespace {

namespace cap    = engine::capability;
namespace json   = engine::json;
namespace async  = engine::async;
namespace policy = workspace_changes;
namespace store  = centurion::store;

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

class workspace_reader {
  cap::capability_descriptor _descriptor{.name_                 = std::string{policy::capability_name},
                                         .version_              = 1,
                                         .input_schema_digest_  = policy::input_schema_sha256(),
                                         .output_schema_digest_ = policy::result_schema_sha256(),
                                         .limits_schema_digest_ = policy::limits_schema_sha256(),
                                         .default_              = cap::call_default::run_again,
                                         .implementation_       = std::string{policy::implementation}};
  agent_run::options         _settings;
  store_capability::options  _store;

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
        return centurion::capability::refuse("store_unavailable", std::string{opened.error().message()},
                                             opened.error().code() != store::error_code::version_skew);
      }
      if (*opened) {
        // A workflow acts on what it reads, so it does not read a store that belongs to another engine database.
        if (!(*opened)->warning_.empty()) {
          return centurion::capability::refuse("store_mismatch", (*opened)->warning_);
        }
        auto found = store::get_workspace_snapshot((*opened)->connection_, context.root_run_id_, context.run_id_, key);
        if (!found) {
          return centurion::capability::refuse("store_unavailable", std::string{found.error().message()}, true);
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
      return centurion::capability::refuse("workspace_result_refused", "the workspace result could not be encoded");
    }
    if (document->root().at_key("error").has_value()) {
      // no_worktree and git_failed are values a workflow handles; they record nothing.
      auto value    = json::document::parse(text);
      auto recorded = json::document::parse(text);
      if (!value || !recorded) {
        return centurion::capability::refuse("workspace_result_refused", "the workspace result could not be encoded");
      }
      return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
    }
    auto snapshot = parse_snapshot(text, call.label_);
    if (!snapshot) {
      return centurion::capability::refuse("workspace_result_refused", "the workspace result could not be read");
    }
    if (!stored) {
      return centurion::capability::refuse("store_unavailable", _store.file_ ? "the host names no engine database for the store"
                                                                             : "no store is configured");
    }
    auto opened = store::open_writer(*_store.file_, _store.identity_);
    if (!opened) {
      switch (opened.error().code()) {
      case store::error_code::store_mismatch:
        return centurion::capability::refuse("store_mismatch", std::string{opened.error().message()});
      case store::error_code::version_skew:
      case store::error_code::migration_required:
        return centurion::capability::refuse("store_unavailable", std::string{opened.error().message()});
      default:
        return centurion::capability::refuse("store_unavailable", std::string{opened.error().message()}, true);
      }
    }
    auto put = store::put_workspace_snapshot(*opened, context.root_run_id_, context.run_id_, key, *snapshot);
    if (!put) {
      return centurion::capability::refuse("store_unavailable", std::string{put.error().message()},
                                           put.error().code() != store::error_code::invalid_input);
    }
    return reply(put->stored_);
  }

  static auto reply(store::stored_workspace_snapshot const& row) -> cap::call_outcome {
    auto value    = snapshot_value(row.content_);
    auto recorded = snapshot_reference(row.call_key_, row.sha256_);
    if (!value || !recorded) {
      return centurion::capability::refuse("workspace_result_refused", "the workspace result could not be encoded");
    }
    return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
  }

public:
  static constexpr auto admission_policy = capability::admission::installed_bundles_only(
      "workspace_admission_refused", "only an installed bundle may read the workspace");
  static constexpr auto pool = capability::pool_size{.workers_ = 2, .capacity_ = 16};
  using limits               = policy::limits;

  static auto parse_limits(std::string_view text) -> std::expected<limits, std::string> {
    return policy::validate_limits(text);
  }

  /// A start also needs the repository to be on disk.
  static auto verify_grant(limits const& granted) -> std::expected<void, std::string> {
    return agent_contract::verify_repository(granted.repository_);
  }

  workspace_reader(agent_run::options settings, store_capability::options store)
      : _settings(std::move(settings)), _store(std::move(store)) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& {
    return _descriptor;
  }

  auto run(cap::capability_context context, json::value input, limits const& granted, capability::lazy_pool& workers)
      -> async::task<cap::call_outcome> {
    auto const input_text = json::minify(input);
    auto const call = input_text ? policy::validate_input(*input_text)
                                 : std::expected<policy::call_input, std::string>{std::unexpected("the input is not valid JSON")};
    if (!call) {
      // The label only names the call in the record; it never reaches git.
      co_return centurion::capability::refuse("workspace_input_refused", call.error());
    }

    // A call with a branch asks the repository, not the worktree: no worktree exists before the first agent call.
    if (call->branch_) {
      co_await async::resume_on(workers.get());
      auto const text = policy::branch_exists(
          policy::request{.worktree_   = {},
                          .repository_ = granted.repository_,
                          .git_        = _settings.git_,
                          .stop_       = context.cancellation_,
                          .deadline_   = context.deadline_.value_or(std::chrono::steady_clock::time_point::max())},
          *call->branch_);
      auto value    = json::document::parse(text);
      auto recorded = json::document::parse(text);
      if (!value || !recorded) {
        co_return centurion::capability::refuse("workspace_result_refused", "the workspace result could not be encoded");
      }
      co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
    }
    auto const worktree = agent_run::worktree_path(context.root_run_id_, _settings);
    co_await async::resume_on(workers.get());
    co_return snapshot_call(context, *call, granted, worktree);
  }
};

} // namespace

/// @cond implementation
auto make(agent_run::options settings, store_capability::options store) -> std::shared_ptr<capability::declared_capability> {
  return capability::make<workspace_reader>(std::move(settings), std::move(store));
}
/// @endcond

} // namespace centurion::capabilities::workspace_capability
