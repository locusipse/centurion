/// @file
/// @brief `centurion run metrics`: what a run tree's model turns and agent calls came to.
///
/// The command reads the `model_calls` rows of Centurion's store, which `turn.call` and `agent.run` write when a call ends,
/// and sums them by vendor and model, then lists the resume notes of a resumed run: why a call was not answered from the earlier
/// run. It never migrates the store. When an engine is reachable it asks that engine one thing, whether the invocation's
/// principal owns the run; the metrics go only to the root's owner. A row holds ids, a model, counts, a cost and a latency, never
/// a prompt or a reply.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.store;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;

void write_count(engine::json::writer& out, std::string_view key, std::optional<std::uint64_t> count) {
  out.key(key);
  if (count) {
    out.value(*count);
  } else {
    out.null();
  }
}

void write_json(engine::commands::context& invocation, std::string_view root, store::model_call_metrics const& metrics,
                std::vector<store::resume_note_row> const& notes) {
  auto out = engine::json::writer{};
  out.begin_object().key("format").value("centurion.run_metrics.v1").key("root_run_id").value(root).key("models").begin_array();
  for (auto const& group : metrics.groups_) {
    out.begin_object().key("vendor").value(std::string_view{group.vendor_}).key("model").value(std::string_view{group.model_});
    write_model_call_totals(out, group);
    out.end_object();
  }
  out.end_array().key("total").begin_object();
  write_model_call_totals(out, metrics.total_);
  out.end_object().key("resume_notes").begin_array();
  for (auto const& note : notes) {
    out.begin_object()
        .key("run_id")
        .value(std::string_view{note.run_id_})
        .key("activity_id")
        .value(std::string_view{note.activity_id_})
        .key("kind")
        .value(std::string_view{note.kind_})
        .key("reason")
        .value(std::string_view{note.reason_})
        .key("detail")
        .value(std::string_view{note.detail_})
        .end_object();
  }
  out.end_array().end_object();
  invocation.out_ << out.finish().value_or("{}") << '\n';
}

auto tokens_text(store::model_call_totals const& totals) -> std::string {
  auto const part = [](std::string_view name, std::optional<std::uint64_t> count) {
    return count ? std::format("{} {}", name, *count) : std::format("{} -", name);
  };
  return std::format("{}, {}, {}, {}", part("in", totals.input_tokens_), part("out", totals.output_tokens_),
                     part("cache read", totals.cache_read_tokens_), part("cache write", totals.cache_write_tokens_));
}

void write_block(engine::commands::context& invocation, std::string_view heading, store::model_call_totals const& totals) {
  invocation.out_ << std::format("  {}: {} call{}", heading, totals.calls_, totals.calls_ == 1 ? "" : "s");
  if (totals.replayed_calls_ > 0) {
    invocation.out_ << std::format(", {} replayed", totals.replayed_calls_);
  }
  if (totals.reused_calls_ > 0) {
    invocation.out_ << std::format(", {} reused from an earlier run", totals.reused_calls_);
  }
  invocation.out_ << '\n';
  if (totals.calls_ == 0) {
    return;
  }
  auto outcomes = std::string{};
  for (auto const& [name, count] : totals.outcomes_) {
    outcomes += std::format("{}{} {}", outcomes.empty() ? "" : ", ", display(name), count);
  }
  invocation.out_ << std::format("    outcomes: {}\n    tokens: {}\n", outcomes, tokens_text(totals));
  // A Codex call is priced from OpenAI's list prices, an estimate (a lower bound), so it is said apart.
  auto cost = std::format("{:.6f} USD", totals.cost_usd_);
  if (totals.cost_estimated_usd_ > 0.0) {
    cost += std::format(", of which {:.6f} estimated", totals.cost_estimated_usd_);
  }
  invocation.out_ << std::format("    cost: {} ({} unpriced call{}", cost, totals.unpriced_calls_,
                                 totals.unpriced_calls_ == 1 ? "" : "s");
  if (totals.subscription_calls_ > 0) {
    invocation.out_ << std::format(", {} on a subscription at no cost per token", totals.subscription_calls_);
  }
  invocation.out_ << ")\n";
  invocation.out_ << std::format("    latency: p50 {} ms, p95 {} ms\n", totals.latency_p50_ms_.value_or(0),
                                 totals.latency_p95_ms_.value_or(0));
}

/// What a resumed run said about its calls: why no earlier call answered one, and where a worktree state may hold a sibling's
/// edits.
void write_notes(engine::commands::context& invocation, std::vector<store::resume_note_row> const& notes) {
  if (notes.empty()) {
    return;
  }
  invocation.out_ << "Resume notes\n";
  for (auto const& note : notes) {
    invocation.out_ << std::format("  call {}: {} {}: {}\n", display(note.activity_id_), display(note.kind_),
                                   display(note.reason_), display(note.detail_));
  }
}

void write_text(engine::commands::context& invocation, std::string_view root, store::model_call_metrics const& metrics,
                std::vector<store::resume_note_row> const& notes) {
  if (metrics.groups_.empty()) {
    invocation.out_ << std::format("No model call of run {} is recorded. A run made before Centurion's store kept model calls "
                                   "has none, and a run that made none has none.\n",
                                   display(root));
    write_notes(invocation, notes);
    return;
  }
  invocation.out_ << std::format("Model calls of run {}\n", display(root));
  for (auto const& group : metrics.groups_) {
    write_block(invocation, std::format("{} {}", display(group.vendor_), display(group.model_)), group);
  }
  write_block(invocation, "all", metrics.total_);
  write_notes(invocation, notes);
}

} // namespace

void write_model_call_totals(engine::json::writer& out, store::model_call_totals const& totals) {
  out.key("calls")
      .value(totals.calls_)
      .key("replayed_calls")
      .value(totals.replayed_calls_)
      .key("reused_calls")
      .value(totals.reused_calls_)
      .key("outcomes")
      .begin_object();
  for (auto const& [name, count] : totals.outcomes_) {
    out.key(name).value(count);
  }
  out.end_object().key("tokens").begin_object();
  write_count(out, "input", totals.input_tokens_);
  write_count(out, "output", totals.output_tokens_);
  write_count(out, "cache_read", totals.cache_read_tokens_);
  write_count(out, "cache_write", totals.cache_write_tokens_);
  out.end_object().key("cost_usd").value(totals.cost_usd_).key("unpriced_calls").value(totals.unpriced_calls_);
  out.key("cost_estimated_usd").value(totals.cost_estimated_usd_).key("subscription_calls").value(totals.subscription_calls_);
  out.key("latency_ms").begin_object();
  write_count(out, "p50", totals.latency_p50_ms_);
  write_count(out, "p95", totals.latency_p95_ms_);
  out.end_object();
}

auto run_metrics(engine::commands::context& invocation, run_argument const& args) -> engine::commands::exit_code {
  auto const root  = std::string{args.run_};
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
  auto rows  = std::vector<store::model_call_row>{};
  auto notes = std::vector<store::resume_note_row>{};
  // A store that does not exist yet, or one from before migration 0014, has recorded no call.
  if (*opened) {
    if (!(*opened)->warning_.empty()) {
      invocation.err_ << "warning: " << display((*opened)->warning_) << '\n';
    }
    auto found = store::model_calls((*opened)->connection_, root);
    if (!found) {
      invocation.err_ << "error: " << display(found.error().message()) << '\n';
      return exit_code::failure;
    }
    rows            = std::move(*found);
    auto const said = store::resume_notes((*opened)->connection_, root);
    if (!said) {
      invocation.err_ << "error: " << display(said.error().message()) << '\n';
      return exit_code::failure;
    }
    notes = *said;
  }
  auto const metrics = store::summarize_model_calls(rows);
  if (invocation.json_) {
    write_json(invocation, root, metrics, notes);
  } else {
    write_text(invocation, root, metrics, notes);
  }
  return exit_code::ok;
}

} // namespace centurion::cmd::centurion
