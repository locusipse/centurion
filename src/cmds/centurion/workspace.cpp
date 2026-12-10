/// @file
/// @brief `centurion workspace history` (ADR-0095 section 3): lists the workspace snapshots recorded in Centurion's store.
///
/// The command reads the store. When an engine is reachable (a daemon serves the database, or the engine database file
/// exists) it asks that engine one thing, whether the invocation's principal owns the run, and answers as if the run did not
/// exist when it does not. It never reads a run's history or effect log: the snapshot is the row.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.cli;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.store;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;

auto stamp(std::int64_t milliseconds) -> std::string {
  auto const time = std::chrono::sys_seconds{std::chrono::floor<std::chrono::seconds>(std::chrono::milliseconds{milliseconds})};
  return std::format("{:%FT%TZ}", time);
}

auto write_json(engine::commands::context& invocation, std::string_view root,
                std::vector<store::stored_workspace_snapshot> const& snapshots) -> void {
  auto out = engine::json::writer{};
  out.begin_object().key("format").value("centurion.workspace.v1").key("root_run_id").value(root).key("snapshots").begin_array();
  for (auto const& stored : snapshots) {
    auto const& snapshot = stored.content_;
    out.begin_object()
        .key("writer_run_id")
        .value(std::string_view{stored.writer_run_id_})
        .key("key")
        .value(std::string_view{stored.call_key_})
        .key("label")
        .value(std::string_view{snapshot.label_})
        .key("base_commit")
        .value(std::string_view{snapshot.base_commit_})
        .key("head")
        .value(std::string_view{snapshot.head_})
        .key("files")
        .begin_array();
    for (auto const& file : snapshot.files_) {
      auto const status = std::string{file.status_};
      out.begin_object().key("path").value(std::string_view{file.path_});
      if (file.path_truncated_) {
        out.key("path_truncated").value(true);
      }
      out.key("status").value(std::string_view{status}).key("added").value(file.added_).key("removed").value(file.removed_);
      out.end_object();
    }
    out.end_array()
        .key("diff")
        .value(std::string_view{snapshot.diff_})
        .key("truncated")
        .value(snapshot.truncated_)
        .key("sha256")
        .value(std::string_view{stored.sha256_})
        .key("recorded_at_ms")
        .value(stored.recorded_at_ms_)
        .end_object();
  }
  out.end_array().end_object();
  invocation.out_ << out.finish().value_or("{}") << '\n';
}

// Writes @p text indented, one escaped line at a time, so a diff of the agent's files never sends a control character to the
// terminal.
auto write_lines(engine::commands::context& invocation, std::string_view indent, std::string_view text) -> void {
  auto rest = text;
  while (!rest.empty()) {
    auto const end = rest.find('\n');
    invocation.out_ << indent << display(rest.substr(0, end)) << '\n';
    if (end == std::string_view::npos) {
      break;
    }
    rest.remove_prefix(end + 1);
  }
}

auto write_text(engine::commands::context& invocation, std::string_view root,
                std::vector<store::stored_workspace_snapshot> const& snapshots) -> void {
  invocation.out_ << std::format("Workspace snapshots of run {}\n", display(root));
  for (auto const& stored : snapshots) {
    auto const& snapshot = stored.content_;
    invocation.out_ << std::format("\n{}  {}  recorded {} by run {}\n", display(stored.call_key_),
                                   snapshot.label_.empty() ? std::string{"(no label)"} : display(snapshot.label_),
                                   stamp(stored.recorded_at_ms_), display(stored.writer_run_id_));
    invocation.out_ << std::format("  base {}  head {}  sha256 {}\n", snapshot.base_commit_, snapshot.head_, stored.sha256_);
    if (snapshot.files_.empty()) {
      invocation.out_ << "  no changed files\n";
    }
    for (auto const& file : snapshot.files_) {
      invocation.out_ << std::format("  {} {}  +{} -{}\n", file.status_, display(file.path_), file.added_, file.removed_);
    }
    if (snapshot.truncated_) {
      invocation.out_ << "  (truncated: the file list or the diff was cut at its bound)\n";
    }
    write_lines(invocation, "    ", snapshot.diff_);
  }
}

} // namespace

auto workspace_history(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code {
  auto const root   = std::string{*args.value("root")};
  auto const writer = args.value("run");
  if (writer && writer->empty()) {
    invocation.err_ << "error: --run is a run identifier\n";
    return exit_code::usage;
  }
  auto const where = store::environment_location(invocation.options_.database_.path_);
  if (!where) {
    invocation.err_ << "error: no store configured: the database is in memory and CENTURION_STORE is not set\n";
    return exit_code::failure;
  }
  auto opened = store::open_reader(*where, store::identity_of(invocation.options_.database_.path_));
  if (!opened) {
    invocation.err_ << "error: " << display(opened.error().message()) << '\n';
    return store_exit_code(opened.error());
  }
  // The engine is asked only whether the principal owns the run, and only when there is an engine to ask.
  auto const visibility = engine_run_visibility(invocation, root);
  if (!visibility) {
    invocation.err_ << "error: " << display(visibility.error()) << '\n';
    return exit_code::failure;
  }
  if (*visibility == run_visibility::absent) {
    invocation.err_ << std::format("error: workflow run {} not found\n", display(root));
    return exit_code::failure;
  }
  auto none = [&] {
    invocation.err_ << std::format("error: no workspace snapshot recorded for {}\n", display(root));
    return exit_code::failure;
  };
  if (!*opened) {
    return none();
  }
  if (!(*opened)->warning_.empty()) {
    invocation.err_ << "warning: " << display((*opened)->warning_) << '\n';
  }
  auto found = store::list_workspace_snapshots((*opened)->connection_, root,
                                               writer ? std::optional<std::string_view>{*writer} : std::nullopt);
  if (!found) {
    invocation.err_ << "error: " << display(found.error().message()) << '\n';
    return exit_code::failure;
  }
  if (found->empty()) {
    return none();
  }
  if (invocation.json_) {
    write_json(invocation, root, *found);
  } else {
    write_text(invocation, root, *found);
  }
  return exit_code::ok;
}

} // namespace centurion::cmd::centurion
