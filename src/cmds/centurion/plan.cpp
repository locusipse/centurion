/// @file
/// @brief `centurion plan show` (ADR-0093 section 7): reads a recorded plan revision from Centurion's store.
///
/// The command reads the store alone. It does not open the engine's database, contact a daemon or read a run's history,
/// so it behaves the same whether `centurion serve` runs or not. The store's file is `store::location` of the engine
/// database the command line selects and `CENTURION_STORE`.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.cli;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.store;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;

// The revision `--revision` names: digits only, from 1, as a plan's key is written.
auto parse_revision(std::string_view text) -> std::optional<std::int64_t> {
  auto number             = std::int64_t{};
  auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
  if (text.empty() || error != std::errc{} || end != text.data() + text.size() || number < 1 || text.front() == '0') {
    return std::nullopt;
  }
  return number;
}

auto stamp(std::int64_t milliseconds) -> std::string {
  auto const time = std::chrono::sys_seconds{std::chrono::floor<std::chrono::seconds>(std::chrono::milliseconds{milliseconds})};
  return std::format("{:%FT%TZ}", time);
}

auto write_json(engine::commands::context& invocation, store::stored_plan const& stored) -> void {
  auto out = engine::json::writer{};
  out.begin_object()
      .key("format")
      .value("centurion.plan.v1")
      .key("run_id")
      .value(std::string_view{stored.run_id_})
      .key("revision")
      .value(stored.revision_)
      .key("writer_run_id")
      .value(std::string_view{stored.writer_run_id_})
      .key("summary")
      .value(std::string_view{stored.content_.summary_})
      .key("sha256")
      .value(std::string_view{stored.sha256_})
      .key("recorded_at_ms")
      .value(stored.recorded_at_ms_)
      .key("steps")
      .begin_array();
  for (auto const& step : stored.content_.steps_) {
    out.begin_object()
        .key("id")
        .value(std::string_view{step.id_})
        .key("title")
        .value(std::string_view{step.title_})
        .key("commit")
        .value(std::string_view{step.commit_message_})
        .key("paths")
        .begin_array();
    for (auto const& path : step.paths_) {
      out.value(std::string_view{path});
    }
    out.end_array().key("checks").begin_array();
    for (auto const& check : step.checks_) {
      out.begin_object().key("name").value(std::string_view{check.name_}).key("argv").begin_array();
      for (auto const& word : check.argv_) {
        out.value(std::string_view{word});
      }
      out.end_array().end_object();
    }
    out.end_array().key("instructions").value(std::string_view{step.instructions_}).end_object();
  }
  out.end_array().end_object();
  invocation.out_ << out.finish().value_or("{}") << '\n';
}

// Writes @p text indented, one escaped line at a time, so a multi-line text stays readable and a control character in it
// never reaches the terminal.
auto write_lines(engine::commands::context& invocation, std::string_view indent, std::string_view text) -> void {
  auto rest = text;
  while (true) {
    auto const end = rest.find('\n');
    invocation.out_ << indent << display(rest.substr(0, end)) << '\n';
    if (end == std::string_view::npos) {
      break;
    }
    rest.remove_prefix(end + 1);
  }
}

auto write_text(engine::commands::context& invocation, store::stored_plan const& stored) -> void {
  invocation.out_ << std::format("Plan revision {} of run {}, recorded {} by run {}\n", stored.revision_, display(stored.run_id_),
                                 stamp(stored.recorded_at_ms_), display(stored.writer_run_id_));
  invocation.out_ << "sha256 " << stored.sha256_ << "\n\n";
  write_lines(invocation, "", stored.content_.summary_);
  auto position = std::size_t{};
  for (auto const& step : stored.content_.steps_) {
    invocation.out_ << std::format("\n{}. {}  {}\n", ++position, display(step.id_), display(step.title_));
    invocation.out_ << std::format("   commit: {}\n", display(step.commit_message_));
    if (!step.paths_.empty()) {
      auto joined = std::string{};
      for (auto const& path : step.paths_) {
        joined += (joined.empty() ? "" : ", ") + display(path);
      }
      invocation.out_ << "   paths: " << joined << '\n';
    }
    for (auto const& check : step.checks_) {
      auto joined = std::string{};
      for (auto const& word : check.argv_) {
        joined += (joined.empty() ? "" : " ") + display(word);
      }
      invocation.out_ << std::format("   check {}: {}\n", display(check.name_), joined);
    }
    write_lines(invocation, "   ", step.instructions_);
  }
}

auto missing(engine::commands::context& invocation, std::string_view run, std::optional<std::int64_t> revision) -> exit_code {
  if (revision) {
    invocation.err_ << std::format("error: no plan recorded for {} at revision {}\n", display(run), *revision);
  } else {
    invocation.err_ << std::format("error: no plan recorded for {}\n", display(run));
  }
  return exit_code::failure;
}

} // namespace

auto plan_show(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code {
  auto const run      = *args.value("run");
  auto       revision = std::optional<std::int64_t>{};
  if (auto const text = args.value("revision")) {
    revision = parse_revision(*text);
    if (!revision) {
      invocation.err_ << "error: --revision is a whole number from 1\n";
      return exit_code::usage;
    }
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
  if (!*opened) {
    return missing(invocation, run, revision);
  }
  if (!(*opened)->warning_.empty()) {
    invocation.err_ << "warning: " << display((*opened)->warning_) << '\n';
  }
  auto found = store::get_plan((*opened)->connection_, run, revision);
  if (!found) {
    invocation.err_ << "error: " << display(found.error().message()) << '\n';
    return exit_code::failure;
  }
  if (!*found) {
    return missing(invocation, run, revision);
  }
  if (invocation.json_) {
    write_json(invocation, **found);
  } else {
    write_text(invocation, **found);
  }
  return exit_code::ok;
}

} // namespace centurion::cmd::centurion
