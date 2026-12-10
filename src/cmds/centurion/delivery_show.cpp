/// @file
/// @brief `centurion pr show` and `centurion review show` (ADR-0096 section 3): read the delivery records of a run from
/// Centurion's store.
///
/// Both commands read the store alone. They do not open the engine's database, contact a daemon or read a run's history, so they
/// behave the same whether `centurion serve` runs or not. A root run can have more than one writer (more than one conductor
/// under it); without `--writer` the commands refuse to choose and list the writers.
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

auto joined(std::vector<std::string> const& list) -> std::string {
  auto text = std::string{};
  for (auto const& item : list) {
    text += (text.empty() ? "" : ", ") + display(item);
  }
  return text;
}

// A store opened for reading, or the exit code that says why not. An absent store holds nothing: the reader is empty.
using opened_store = std::expected<std::optional<store::reader>, exit_code>;

auto open_records(engine::commands::context& invocation) -> opened_store {
  auto const where = store::environment_location(invocation.options_.database_.path_);
  if (!where) {
    invocation.err_ << "error: no store configured: the database is in memory and CENTURION_STORE is not set\n";
    return std::unexpected(exit_code::failure);
  }
  auto opened = store::open_reader(*where, store::identity_of(invocation.options_.database_.path_));
  if (!opened) {
    invocation.err_ << "error: " << display(opened.error().message()) << '\n';
    return std::unexpected(store_exit_code(opened.error()));
  }
  if (*opened && !(*opened)->warning_.empty()) {
    invocation.err_ << "warning: " << display((*opened)->warning_) << '\n';
  }
  return std::move(*opened);
}

auto storage_failed(engine::commands::context& invocation, store::error const& failure) -> exit_code {
  invocation.err_ << "error: " << display(failure.message()) << '\n';
  return exit_code::failure;
}

// A root run that has records from more than one writer is not guessed at: the writers are listed and the exit code is a usage
// error.
auto ambiguous(engine::commands::context& invocation, std::string_view run, std::string_view what,
               std::vector<std::string> const& writers) -> exit_code {
  invocation.err_ << std::format("error: run {} has {} from more than one conductor run ({}); choose one with --writer\n",
                                 display(run), what, joined(writers));
  return exit_code::usage;
}

// ---------------------------------------------------------------------------
// pr show

auto write_pull_request_json(engine::commands::context& invocation, store::stored_pull_request const& stored) -> void {
  auto out = engine::json::writer{};
  out.begin_object()
      .key("format")
      .value("centurion.pull_request.v1")
      .key("run_id")
      .value(std::string_view{stored.run_id_})
      .key("writer_run_id")
      .value(std::string_view{stored.writer_run_id_})
      .key("verdict")
      .value(std::string_view{stored.content_.verdict_})
      .key("reason")
      .value(std::string_view{stored.content_.reason_})
      .key("title")
      .value(std::string_view{stored.content_.title_})
      .key("body")
      .value(std::string_view{stored.content_.body_})
      .key("branch")
      .value(std::string_view{stored.content_.branch_})
      .key("head");
  if (stored.content_.head_) {
    out.value(std::string_view{*stored.content_.head_});
  } else {
    out.null();
  }
  out.key("sha256").value(std::string_view{stored.sha256_}).key("recorded_at_ms").value(stored.recorded_at_ms_).end_object();
  invocation.out_ << out.finish().value_or("{}") << '\n';
}

auto write_pull_request_text(engine::commands::context& invocation, store::stored_pull_request const& stored) -> void {
  auto const& request = stored.content_;
  invocation.out_ << std::format("Pull request of run {}, recorded {} by run {}\n", display(stored.run_id_),
                                 stamp(stored.recorded_at_ms_), display(stored.writer_run_id_));
  invocation.out_ << std::format("sha256 {}\n", stored.sha256_);
  invocation.out_ << std::format("verdict {}  branch {}  head {}\n", display(request.verdict_), display(request.branch_),
                                 request.head_ ? *request.head_ : std::string{"none (no worktree)"});
  if (!request.reason_.empty()) {
    invocation.out_ << "reason: " << display(request.reason_) << '\n';
  }
  invocation.out_ << "\nTitle: " << display(request.title_) << "\n\n";
  write_lines(invocation, "", request.body_);
}

// ---------------------------------------------------------------------------
// request show

auto dollars(std::int64_t micro_usd) -> std::string {
  return std::format("{}.{:06}", micro_usd / 1'000'000, micro_usd % 1'000'000);
}

auto write_request_json(engine::commands::context& invocation, store::stored_delivery_request const& stored) -> void {
  auto const& request = stored.content_;
  auto        out     = engine::json::writer{};
  out.begin_object()
      .key("format")
      .value("centurion.delivery_request.v1")
      .key("run_id")
      .value(std::string_view{stored.run_id_})
      .key("writer_run_id")
      .value(std::string_view{stored.writer_run_id_})
      .key("prompt")
      .value(std::string_view{request.prompt_})
      .key("spec_path")
      .value(std::string_view{request.spec_path_})
      .key("branch")
      .value(std::string_view{request.branch_})
      .key("shape_name")
      .value(std::string_view{request.shape_name_})
      .key("max_rounds")
      .value(request.max_rounds_)
      .key("fix_rounds")
      .value(request.fix_rounds_)
      .key("max_revisions")
      .value(request.max_revisions_)
      .key("attempt_budget")
      .value(request.attempt_budget_)
      .key("budget_micro_usd")
      .value(request.budget_micro_usd_)
      .key("max_call_micro_usd")
      .value(request.max_call_micro_usd_)
      .key("lenses")
      .begin_array();
  for (auto const& lens : request.lenses_) {
    out.value(std::string_view{lens});
  }
  out.end_array()
      .key("block_on_major")
      .value(request.block_on_major_)
      .key("sha256")
      .value(std::string_view{stored.sha256_})
      .key("recorded_at_ms")
      .value(stored.recorded_at_ms_)
      .end_object();
  invocation.out_ << out.finish().value_or("{}") << '\n';
}

auto write_request_text(engine::commands::context& invocation, store::stored_delivery_request const& stored) -> void {
  auto const& request = stored.content_;
  invocation.out_ << std::format("Delivery request of run {}, recorded {} by run {}\n", display(stored.run_id_),
                                 stamp(stored.recorded_at_ms_), display(stored.writer_run_id_));
  invocation.out_ << std::format("sha256 {}\n", stored.sha256_);
  invocation.out_ << std::format("branch {}  specification {}  shape {}\n", display(request.branch_), display(request.spec_path_),
                                 display(request.shape_name_));
  invocation.out_ << std::format("rounds {}  fix rounds {}  spec revisions {}  attempts {}  budget {} USD  per call {} USD\n",
                                 request.max_rounds_, request.fix_rounds_, request.max_revisions_, request.attempt_budget_,
                                 dollars(request.budget_micro_usd_), dollars(request.max_call_micro_usd_));
  invocation.out_ << std::format("review lenses {}  a major finding {}\n", joined(request.lenses_),
                                 request.block_on_major_ ? "blocks" : "does not block");
  invocation.out_ << "\nTask:\n";
  write_lines(invocation, "", request.prompt_);
}

// ---------------------------------------------------------------------------
// review show

auto write_finding_json(engine::json::writer& out, store::review_finding const& finding, bool with_lens) -> void {
  out.begin_object()
      .key("severity")
      .value(std::string_view{finding.severity_})
      .key("scope")
      .value(std::string_view{finding.scope_})
      .key("title")
      .value(std::string_view{finding.title_})
      .key("detail")
      .value(std::string_view{finding.detail_})
      .key("path");
  finding.path_ ? out.value(std::string_view{*finding.path_}) : out.null();
  out.key("line");
  finding.line_ ? out.value(*finding.line_) : out.null();
  if (with_lens) {
    out.key("lens");
    finding.lens_ ? out.value(std::string_view{*finding.lens_}) : out.null();
  }
  out.end_object();
}

auto write_review_json(engine::json::writer& out, store::stored_review const& stored) -> void {
  auto const& review = stored.content_;
  out.begin_object()
      .key("actor")
      .value(std::string_view{review.actor_})
      .key("summary")
      .value(std::string_view{review.summary_})
      .key("lenses")
      .begin_array();
  for (auto const& lens : review.lenses_) {
    out.value(std::string_view{lens});
  }
  out.end_array().key("truncated").value(review.truncated_).key("files_changed");
  review.files_changed_ ? out.value(*review.files_changed_) : out.null();
  out.key("findings").begin_array();
  for (auto const& finding : review.findings_) {
    write_finding_json(out, finding, true);
  }
  out.end_array()
      .key("sha256")
      .value(std::string_view{stored.sha256_})
      .key("recorded_at_ms")
      .value(stored.recorded_at_ms_)
      .end_object();
}

auto write_decision_json(engine::json::writer& out, store::stored_decision const& stored) -> void {
  auto const& decision = stored.content_;
  out.begin_object()
      .key("action")
      .value(std::string_view{decision.action_})
      .key("reason")
      .value(std::string_view{decision.reason_})
      .key("blocking")
      .value(decision.blocking_)
      .key("acceptance")
      .begin_array();
  for (auto const& check : decision.acceptance_) {
    out.begin_object().key("name").value(std::string_view{check.name_}).key("passed").value(check.passed_).end_object();
  }
  out.end_array().key("steps").begin_array();
  for (auto const& step : decision.steps_) {
    out.begin_object().key("id").value(std::string_view{step.id_}).key("passed").value(step.passed_).key("commit");
    step.commit_ ? out.value(std::string_view{*step.commit_}) : out.null();
    out.key("failure");
    step.failure_ ? out.value(std::string_view{*step.failure_}) : out.null();
    out.end_object();
  }
  out.end_array().key("rework");
  if (decision.rework_) {
    out.begin_object().key("summary").value(std::string_view{decision.rework_->summary_}).key("findings").begin_array();
    for (auto const& finding : decision.rework_->findings_) {
      write_finding_json(out, finding, false);
    }
    out.end_array().end_object();
  } else {
    out.null();
  }
  out.key("sha256").value(std::string_view{stored.sha256_}).key("recorded_at_ms").value(stored.recorded_at_ms_).end_object();
}

// One round: the review and the decision that were recorded for it; either can be absent.
struct round_records {
  std::int64_t                          round_;
  std::optional<store::stored_review>   review_;
  std::optional<store::stored_decision> decision_;
};

auto write_review_json_document(engine::commands::context& invocation, std::string_view run, std::string_view writer,
                                std::vector<round_records> const& rounds) -> void {
  auto out = engine::json::writer{};
  out.begin_object()
      .key("format")
      .value("centurion.review.v1")
      .key("root_run_id")
      .value(run)
      .key("writer_run_id")
      .value(writer)
      .key("rounds")
      .begin_array();
  for (auto const& entry : rounds) {
    out.begin_object().key("round").value(entry.round_).key("review");
    if (entry.review_) {
      write_review_json(out, *entry.review_);
    } else {
      out.null();
    }
    out.key("decision");
    if (entry.decision_) {
      write_decision_json(out, *entry.decision_);
    } else {
      out.null();
    }
    out.end_object();
  }
  out.end_array().end_object();
  invocation.out_ << out.finish().value_or("{}") << '\n';
}

auto write_finding_text(engine::commands::context& invocation, store::review_finding const& finding) -> void {
  auto where = std::string{};
  if (finding.path_) {
    where = " " + display(*finding.path_) + (finding.line_ ? std::format(":{}", *finding.line_) : std::string{});
  }
  invocation.out_ << std::format("  [{} {}{}{}] {}\n", display(finding.severity_), display(finding.scope_),
                                 finding.lens_ ? " " + display(*finding.lens_) : std::string{}, where, display(finding.title_));
  write_lines(invocation, "      ", finding.detail_);
}

auto write_review_text(engine::commands::context& invocation, std::string_view run, std::string_view writer,
                       std::vector<round_records> const& rounds) -> void {
  invocation.out_ << std::format("Reviews and decisions of run {} by run {}\n", display(run), display(writer));
  for (auto const& entry : rounds) {
    invocation.out_ << std::format("\nRound {}\n", entry.round_);
    if (entry.review_) {
      auto const& review = entry.review_->content_;
      invocation.out_ << std::format("Review by {}, recorded {}, sha256 {}\n", display(review.actor_),
                                     stamp(entry.review_->recorded_at_ms_), entry.review_->sha256_);
      invocation.out_ << std::format("  lenses: {}{}{}\n", review.lenses_.empty() ? "none" : joined(review.lenses_),
                                     review.files_changed_ ? std::format("  files changed: {}", *review.files_changed_) : "",
                                     review.truncated_ ? "  (the diff the reviewers read was cut)" : "");
      write_lines(invocation, "  ", review.summary_);
      if (review.findings_.empty()) {
        invocation.out_ << "  no findings\n";
      }
      for (auto const& finding : review.findings_) {
        write_finding_text(invocation, finding);
      }
    } else {
      invocation.out_ << "No review recorded for this round.\n";
    }
    if (entry.decision_) {
      auto const& decision = entry.decision_->content_;
      invocation.out_ << std::format("Decision: {}, recorded {}, sha256 {}\n", display(decision.action_),
                                     stamp(entry.decision_->recorded_at_ms_), entry.decision_->sha256_);
      write_lines(invocation, "  ", decision.reason_);
      invocation.out_ << std::format("  blocking findings: {}\n", decision.blocking_);
      for (auto const& check : decision.acceptance_) {
        invocation.out_ << std::format("  acceptance {}: {}\n", display(check.name_), check.passed_ ? "passed" : "FAILED");
      }
      for (auto const& step : decision.steps_) {
        invocation.out_ << std::format("  step {}: {}{}{}\n", display(step.id_), step.passed_ ? "passed" : "FAILED",
                                       step.commit_ ? ", commit " + display(*step.commit_) : std::string{},
                                       step.failure_ ? ", failure " + display(*step.failure_) : std::string{});
      }
      if (decision.rework_) {
        invocation.out_ << "  sent back:\n";
        write_lines(invocation, "    ", decision.rework_->summary_);
        for (auto const& finding : decision.rework_->findings_) {
          write_finding_text(invocation, finding);
        }
      }
    } else {
      invocation.out_ << "No decision recorded for this round.\n";
    }
  }
}

// The round `--round` names: digits only, from 1 to the most a run has.
auto parse_round(std::string_view text) -> std::optional<std::int64_t> {
  auto number             = std::int64_t{};
  auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), number);
  if (text.empty() || error != std::errc{} || end != text.data() + text.size() || number < 1 || number > store::max_round ||
      text.front() == '0') {
    return std::nullopt;
  }
  return number;
}

} // namespace

auto pr_show(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code {
  auto const run    = *args.value("run");
  auto const writer = args.value("writer");
  if (writer && writer->empty()) {
    invocation.err_ << "error: --writer is a run identifier\n";
    return exit_code::usage;
  }
  auto none = [&] {
    invocation.err_ << std::format("error: no pull request recorded for {}\n", display(run));
    return exit_code::failure;
  };
  auto opened = open_records(invocation);
  if (!opened) {
    return opened.error();
  }
  if (!*opened) {
    return none();
  }
  auto found =
      store::list_pull_requests((*opened)->connection_, run, writer ? std::optional<std::string_view>{*writer} : std::nullopt);
  if (!found) {
    return storage_failed(invocation, found.error());
  }
  if (found->empty()) {
    return none();
  }
  if (found->size() > 1) {
    auto writers = std::vector<std::string>{};
    for (auto const& item : *found) {
      writers.push_back(item.writer_run_id_);
    }
    return ambiguous(invocation, run, "pull requests", writers);
  }
  if (invocation.json_) {
    write_pull_request_json(invocation, found->front());
  } else {
    write_pull_request_text(invocation, found->front());
  }
  return exit_code::ok;
}

auto request_show(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code {
  auto const run    = *args.value("run");
  auto const writer = args.value("writer");
  if (writer && writer->empty()) {
    invocation.err_ << "error: --writer is a run identifier\n";
    return exit_code::usage;
  }
  auto none = [&] {
    invocation.err_ << std::format("error: no delivery request recorded for {}\n", display(run));
    return exit_code::failure;
  };
  auto opened = open_records(invocation);
  if (!opened) {
    return opened.error();
  }
  if (!*opened) {
    return none();
  }
  auto found = store::list_delivery_requests((*opened)->connection_, run,
                                             writer ? std::optional<std::string_view>{*writer} : std::nullopt);
  if (!found) {
    return storage_failed(invocation, found.error());
  }
  if (found->empty()) {
    return none();
  }
  if (found->size() > 1) {
    auto writers = std::vector<std::string>{};
    for (auto const& item : *found) {
      writers.push_back(item.writer_run_id_);
    }
    return ambiguous(invocation, run, "delivery requests", writers);
  }
  if (invocation.json_) {
    write_request_json(invocation, found->front());
  } else {
    write_request_text(invocation, found->front());
  }
  return exit_code::ok;
}

auto review_show(engine::cli::arguments const& args, engine::commands::context& invocation) -> engine::commands::exit_code {
  auto const run    = *args.value("run");
  auto const writer = args.value("writer");
  auto       round  = std::optional<std::int64_t>{};
  if (writer && writer->empty()) {
    invocation.err_ << "error: --writer is a run identifier\n";
    return exit_code::usage;
  }
  if (auto const text = args.value("round")) {
    round = parse_round(*text);
    if (!round) {
      invocation.err_ << std::format("error: --round is a whole number from 1 to {}\n", store::max_round);
      return exit_code::usage;
    }
  }
  auto none = [&] {
    if (round) {
      invocation.err_ << std::format("error: no review or decision recorded for {} at round {}\n", display(run), *round);
    } else {
      invocation.err_ << std::format("error: no review or decision recorded for {}\n", display(run));
    }
    return exit_code::failure;
  };
  auto opened = open_records(invocation);
  if (!opened) {
    return opened.error();
  }
  if (!*opened) {
    return none();
  }
  auto& connection = (*opened)->connection_;
  auto  writers    = store::list_delivery_writers(connection, run);
  if (!writers) {
    return storage_failed(invocation, writers.error());
  }
  auto chosen = std::string{};
  if (writer) {
    if (!std::ranges::contains(*writers, std::string{*writer})) {
      return none();
    }
    chosen = std::string{*writer};
  } else if (writers->empty()) {
    return none();
  } else if (writers->size() > 1) {
    return ambiguous(invocation, run, "reviews and decisions", *writers);
  } else {
    chosen = writers->front();
  }
  auto reviews   = store::list_reviews(connection, run, std::string_view{chosen}, round);
  auto decisions = store::list_decisions(connection, run, std::string_view{chosen}, round);
  if (!reviews) {
    return storage_failed(invocation, reviews.error());
  }
  if (!decisions) {
    return storage_failed(invocation, decisions.error());
  }
  auto       rounds    = std::vector<round_records>{};
  auto const entry_for = [&](std::int64_t number) -> round_records& {
    auto const found = std::ranges::find(rounds, number, &round_records::round_);
    if (found != rounds.end()) {
      return *found;
    }
    return rounds.emplace_back(round_records{.round_ = number, .review_ = std::nullopt, .decision_ = std::nullopt});
  };
  for (auto& item : *reviews) {
    entry_for(item.round_).review_ = std::move(item);
  }
  for (auto& item : *decisions) {
    entry_for(item.round_).decision_ = std::move(item);
  }
  if (rounds.empty()) {
    return none();
  }
  std::ranges::sort(rounds, {}, &round_records::round_);
  if (invocation.json_) {
    write_review_json_document(invocation, run, chosen, rounds);
  } else {
    write_review_text(invocation, run, chosen, rounds);
  }
  return exit_code::ok;
}

} // namespace centurion::cmd::centurion
