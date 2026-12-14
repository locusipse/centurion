/// @file
/// @brief `centurion turn progress` (ADR-0116 section 10, ADR-0123): lists the model turns of a run tree running now.
///
/// The command reads the progress rows of Centurion's store, which the `turn.call` capability writes at most once a second
/// and deletes when a turn ends. When an engine is reachable it asks that engine one thing, whether the invocation's
/// principal owns the run. A row holds ids, a model, counts and times, and what the turn shows so far: the last 4 KiB of
/// its text and the tool uses it asked for with their targets (ADR-0123 section 4). It goes only to the root's owner.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.cli;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.store;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;

auto write_json(engine::commands::context& invocation, std::string_view root, std::vector<store::turn_progress_row> const& rows)
    -> void {
  auto out = engine::json::writer{};
  out.begin_object().key("format").value("centurion.turn_progress.v2").key("root_run_id").value(root).key("turns").begin_array();
  for (auto const& row : rows) {
    out.begin_object()
        .key("caller_run_id")
        .value(std::string_view{row.caller_run_id_})
        .key("activity_id")
        .value(std::string_view{row.activity_id_})
        .key("attempt_id")
        .value(std::string_view{row.attempt_id_})
        .key("model")
        .value(std::string_view{row.model_})
        .key("output_tokens")
        .value(row.output_tokens_)
        .key("block_type")
        .value(std::string_view{row.block_type_})
        .key("started_at_ms")
        .value(row.started_at_ms_)
        .key("last_event_at_ms")
        .value(row.last_event_at_ms_)
        .key("vendor")
        .value(std::string_view{row.vendor_})
        .key("text")
        .value(std::string_view{row.text_})
        .key("tools")
        .begin_array();
    for (auto const& use : row.tools_) {
      out.begin_object().key("tool").value(std::string_view{use.tool_}).key("target");
      if (use.target_) {
        out.value(std::string_view{*use.target_});
      } else {
        out.null();
      }
      out.key("status").value(std::string_view{use.status_}).end_object();
    }
    out.end_array().key("tools_truncated").value(row.tools_truncated_);
    for (auto const& [name, count] :
         {std::pair{"input_tokens", row.input_tokens_}, std::pair{"cache_read_tokens", row.cache_read_tokens_},
          std::pair{"cache_write_tokens", row.cache_write_tokens_}}) {
      out.key(name);
      if (count) {
        out.value(*count);
      } else {
        out.null();
      }
    }
    out.end_object();
  }
  out.end_array().end_object();
  invocation.out_ << out.finish().value_or("{}") << '\n';
}

auto write_text(engine::commands::context& invocation, std::string_view root, std::vector<store::turn_progress_row> const& rows)
    -> void {
  if (rows.empty()) {
    invocation.out_ << std::format("No turn of run {} is streaming\n", display(root));
    return;
  }
  invocation.out_ << std::format("Turns of run {} streaming now\n", display(root));
  for (auto const& row : rows) {
    invocation.out_ << std::format("  {} {} (run {})  {} {}  {} output tokens  {}\n", display(row.activity_id_),
                                   display(row.attempt_id_), display(row.caller_run_id_), display(row.vendor_),
                                   display(row.model_), row.output_tokens_,
                                   row.block_type_.empty() ? std::string{"between blocks"} : display(row.block_type_));
    if (!row.tools_.empty()) {
      invocation.out_ << std::format("    {} tool use{}\n", row.tools_.size(), row.tools_.size() == 1 ? "" : "s");
    }
    // The last line the model wrote, at most 100 bytes of it.
    auto last = std::string_view{row.text_};
    while (!last.empty() && (last.back() == '\n' || last.back() == ' ')) {
      last.remove_suffix(1);
    }
    if (auto const newline = last.rfind('\n'); newline != std::string_view::npos) {
      last.remove_prefix(newline + 1);
    }
    if (!last.empty()) {
      auto cut = std::min<std::size_t>(last.size(), 100);
      while (cut < last.size() && cut > 0 && (static_cast<unsigned char>(last[cut]) & 0xC0U) == 0x80U) {
        --cut;
      }
      invocation.out_ << std::format("    {}{}\n", display(last.substr(0, cut)), cut < last.size() ? "…" : "");
    }
  }
}

} // namespace

auto turn_progress(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code {
  auto const root  = std::string{*args.value("root")};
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
  auto const visibility = engine_run_visibility(invocation, root);
  if (!visibility) {
    invocation.err_ << "error: " << display(visibility.error()) << '\n';
    return exit_code::failure;
  }
  if (*visibility == run_visibility::absent) {
    invocation.err_ << std::format("error: workflow run {} not found\n", display(root));
    return exit_code::failure;
  }
  auto rows = std::vector<store::turn_progress_row>{};
  // A store that does not exist yet has no running turn, and one from before migration 0012 reads as having none.
  if (*opened) {
    if (!(*opened)->warning_.empty()) {
      invocation.err_ << "warning: " << display((*opened)->warning_) << '\n';
    }
    auto found = store::turn_progress((*opened)->connection_, root);
    if (!found) {
      invocation.err_ << "error: " << display(found.error().message()) << '\n';
      return exit_code::failure;
    }
    rows = std::move(*found);
  }
  if (invocation.json_) {
    write_json(invocation, root, rows);
  } else {
    write_text(invocation, root, rows);
  }
  return exit_code::ok;
}

} // namespace centurion::cmd::centurion
