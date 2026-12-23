/// @file
/// @brief The `store.put` capability.
module centurion.capabilities.store_capability;

import std;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.store;

namespace centurion::capabilities::store_capability {
namespace {

namespace cap   = engine::capability;
namespace json  = engine::json;
namespace async = engine::async;
namespace store = centurion::store;

constexpr auto input_schema = std::string_view{
    R"({"type":"object","required":["record","key","value"],"additionalProperties":false,"properties":{"record":{"enum":["plan","gate","gate_settlement","delivery_request","pull_request","review","decision","eval_case","eval_summary"]},"key":{"type":"string","minLength":1,"maxLength":64},"value":{"type":"object"}}})"};
constexpr auto result_schema = std::string_view{
    R"({"type":"object","required":["record","run_id","key","sha256","created"],"additionalProperties":false,"properties":{"record":{"enum":["plan","gate","gate_settlement","delivery_request","pull_request","review","decision","eval_case","eval_summary"]},"run_id":{"type":"string"},"key":{"type":"string"},"sha256":{"type":"string","pattern":"^[0-9a-f]{64}$"},"created":{"type":"boolean"}}})"};
constexpr auto limits_schema = std::string_view{
    R"({"type":"object","required":["records"],"additionalProperties":false,"properties":{"records":{"type":"array","minItems":1,"uniqueItems":true,"items":{"enum":["plan","gate","gate_settlement","delivery_request","pull_request","review","decision","eval_case","eval_summary"]}}}})"};

// The failures a call returns. `invalid_input` and the others are the codes a workflow sees.

auto fixed(std::string_view text) -> std::unexpected<std::string> {
  return std::unexpected{std::string{text}};
}

// ---------------------------------------------------------------------------
// The value of a plan record: {summary, steps: [{id, title, commit, instructions, paths, checks: [{name, argv}]}]}.
// Closed keys and types are checked here; the bounds of each text, the step count and the size are the store's.

using parsed = std::expected<store::plan, std::string>;

auto only_keys(json::value const& element, std::initializer_list<std::string_view> keys, std::string_view where)
    -> std::expected<void, std::string> {
  auto const object = element.get_object();
  if (!object) {
    return std::unexpected(std::format("{} is not an object", where));
  }
  if (object->size() != keys.size()) {
    return std::unexpected(std::format("{} must have exactly the keys of its schema", where));
  }
  for (auto const member : *object) {
    if (!std::ranges::contains(keys, member.key_)) {
      return std::unexpected(std::format("{} has an unknown key", where));
    }
  }
  return {};
}

auto text_at(json::value const& element, std::string_view key, std::string_view where)
    -> std::expected<std::string, std::string> {
  auto text = element.at_key(key).and_then([](json::value const& v) { return v.get<std::string>(); });
  if (!text) {
    return std::unexpected(std::format("{} {} must be a string", where, key));
  }
  return std::move(*text);
}

auto words_at(json::value const& element, std::string_view key, std::string_view where)
    -> std::expected<std::vector<std::string>, std::string> {
  auto const list = element.at_key(key).and_then([](json::value const& v) { return v.get_array(); });
  if (!list) {
    return std::unexpected(std::format("{} {} must be a list", where, key));
  }
  auto words = std::vector<std::string>{};
  for (auto const item : *list) {
    auto text = item.get<std::string>();
    if (!text) {
      return std::unexpected(std::format("{} {} must hold only strings", where, key));
    }
    words.push_back(std::move(*text));
  }
  return words;
}

auto parse_check(json::value const& element, std::string_view where) -> std::expected<store::plan_check, std::string> {
  if (auto closed = only_keys(element, {"name", "argv"}, where); !closed) {
    return std::unexpected(std::move(closed.error()));
  }
  auto name = text_at(element, "name", where);
  auto argv = words_at(element, "argv", where);
  if (!name) {
    return std::unexpected(std::move(name.error()));
  }
  if (!argv) {
    return std::unexpected(std::move(argv.error()));
  }
  return store::plan_check{.name_ = std::move(*name), .argv_ = std::move(*argv)};
}

auto parse_step(json::value const& element, std::string_view where) -> std::expected<store::plan_step, std::string> {
  if (auto closed = only_keys(element, {"id", "title", "commit", "instructions", "paths", "checks"}, where); !closed) {
    return std::unexpected(std::move(closed.error()));
  }
  auto id           = text_at(element, "id", where);
  auto title        = text_at(element, "title", where);
  auto commit       = text_at(element, "commit", where);
  auto instructions = text_at(element, "instructions", where);
  auto paths        = words_at(element, "paths", where);
  for (auto const* problem : {&id, &title, &commit, &instructions}) {
    if (!*problem) {
      return std::unexpected(problem->error());
    }
  }
  if (!paths) {
    return std::unexpected(std::move(paths.error()));
  }
  auto const checks = element.at_key("checks").and_then([](json::value const& v) { return v.get_array(); });
  if (!checks) {
    return std::unexpected(std::format("{} checks must be a list", where));
  }
  auto step = store::plan_step{.id_             = std::move(*id),
                               .title_          = std::move(*title),
                               .commit_message_ = std::move(*commit),
                               .paths_          = std::move(*paths),
                               .checks_         = {},
                               .instructions_   = std::move(*instructions)};
  // A bound on the list keeps a hostile value from building a large vector before the store counts it.
  if (checks->size() > store::max_checks) {
    return std::unexpected(std::format("{} checks must be at most {} checks", where, store::max_checks));
  }
  auto position = std::size_t{0};
  for (auto const check : *checks) {
    auto parsed_check = parse_check(check, std::format("{} checks[{}]", where, ++position));
    if (!parsed_check) {
      return std::unexpected(std::move(parsed_check.error()));
    }
    step.checks_.push_back(std::move(*parsed_check));
  }
  return step;
}

auto parse_plan(json::value const& element) -> parsed {
  if (auto closed = only_keys(element, {"summary", "steps"}, "value"); !closed) {
    return std::unexpected(std::move(closed.error()));
  }
  auto summary = text_at(element, "summary", "value");
  if (!summary) {
    return std::unexpected(std::move(summary.error()));
  }
  auto const steps = element.at_key("steps").and_then([](json::value const& v) { return v.get_array(); });
  if (!steps) {
    return std::unexpected("value steps must be a list");
  }
  auto content = store::plan{.summary_ = std::move(*summary), .steps_ = {}};
  if (steps->size() > store::max_steps) {
    return std::unexpected(std::format("value steps must be 1 to {} steps", store::max_steps));
  }
  auto position = std::size_t{0};
  for (auto const step : *steps) {
    auto parsed_step = parse_step(step, std::format("steps[{}]", ++position));
    if (!parsed_step) {
      return std::unexpected(std::move(parsed_step.error()));
    }
    content.steps_.push_back(std::move(*parsed_step));
  }
  return content;
}

// The value of a gate: {name, summary, answers: [...]}. The bounds of each are the store's.
auto parse_gate(json::value const& element, std::optional<std::string>& publication) -> std::expected<store::gate, std::string> {
  // The `publication` key is optional: a gate that shows a publication carries it, any other gate does not.
  auto const shows = element.at_key("publication").has_value();
  if (auto closed = shows ? only_keys(element, {"name", "summary", "answers", "publication"}, "value")
                          : only_keys(element, {"name", "summary", "answers"}, "value");
      !closed) {
    return std::unexpected(std::move(closed.error()));
  }
  auto name    = text_at(element, "name", "value");
  auto summary = text_at(element, "summary", "value");
  auto answers = words_at(element, "answers", "value");
  if (!name) {
    return std::unexpected(std::move(name.error()));
  }
  if (!summary) {
    return std::unexpected(std::move(summary.error()));
  }
  if (!answers) {
    return std::unexpected(std::move(answers.error()));
  }
  if (shows) {
    auto shown = text_at(element, "publication", "value");
    if (!shown) {
      return std::unexpected(std::move(shown.error()));
    }
    auto const hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); };
    if (shown->size() != 64 || !std::ranges::all_of(*shown, hex)) {
      return std::unexpected("value.publication must be 64 lowercase hexadecimal digits");
    }
    publication = std::move(*shown);
  }
  return store::gate{.name_ = std::move(*name), .summary_ = std::move(*summary), .answers_ = std::move(*answers)};
}

// The value of a gate's outcome: {decision} or {decision, answer_id}.
auto parse_settlement(json::value const& element) -> std::expected<store::gate_settlement, std::string> {
  auto const object = element.get_object();
  if (!object || object->size() < 1 || object->size() > 2) {
    return std::unexpected("value must be an object with decision, and answer_id when there is one");
  }
  for (auto const member : *object) {
    if (member.key_ != "decision" && member.key_ != "answer_id") {
      return std::unexpected("value has an unknown key");
    }
  }
  auto decision = text_at(element, "decision", "value");
  if (!decision) {
    return std::unexpected(std::move(decision.error()));
  }
  auto settlement = store::gate_settlement{.answer_id_ = std::nullopt, .decision_ = std::move(*decision)};
  if (object->size() == 2) {
    auto answer = text_at(element, "answer_id", "value");
    if (!answer) {
      return std::unexpected(std::move(answer.error()));
    }
    settlement.answer_id_ = std::move(*answer);
  }
  return settlement;
}

// An object whose keys are all in @p required or @p optional, with every required key present.
auto keys_within(json::value const& element, std::initializer_list<std::string_view> required,
                 std::initializer_list<std::string_view> optional, std::string_view where) -> std::expected<void, std::string> {
  auto const object = element.get_object();
  if (!object) {
    return std::unexpected(std::format("{} is not an object", where));
  }
  for (auto const member : *object) {
    if (!std::ranges::contains(required, member.key_) && !std::ranges::contains(optional, member.key_)) {
      return std::unexpected(std::format("{} has an unknown key", where));
    }
  }
  for (auto const key : required) {
    if (!element.at_key(key)) {
      return std::unexpected(std::format("{} must have {}", where, key));
    }
  }
  return {};
}

auto optional_text_at(json::value const& element, std::string_view key, std::string_view where)
    -> std::expected<std::optional<std::string>, std::string> {
  if (!element.at_key(key)) {
    return std::optional<std::string>{};
  }
  auto text = text_at(element, key, where);
  if (!text) {
    return std::unexpected(std::move(text.error()));
  }
  return std::optional<std::string>{std::move(*text)};
}

auto optional_integer_at(json::value const& element, std::string_view key, std::string_view where)
    -> std::expected<std::optional<std::int64_t>, std::string> {
  if (!element.at_key(key)) {
    return std::optional<std::int64_t>{};
  }
  auto number = element.at_key(key).and_then([](json::value const& v) { return v.get<std::int64_t>(); });
  if (!number) {
    return std::unexpected(std::format("{} {} must be an integer", where, key));
  }
  return std::optional<std::int64_t>{*number};
}

auto integer_at(json::value const& element, std::string_view key, std::string_view where)
    -> std::expected<std::int64_t, std::string> {
  auto number = element.at_key(key).and_then([](json::value const& v) { return v.get<std::int64_t>(); });
  if (!number) {
    return std::unexpected(std::format("{} {} must be an integer", where, key));
  }
  return *number;
}

auto flag_at(json::value const& element, std::string_view key, std::string_view where) -> std::expected<bool, std::string> {
  auto flag = element.at_key(key).and_then([](json::value const& v) { return v.get<bool>(); });
  if (!flag) {
    return std::unexpected(std::format("{} {} must be a boolean", where, key));
  }
  return *flag;
}

// The list at @p key, at most @p most long, so a hostile value cannot build a large vector before the store counts it.
auto list_at(json::value const& element, std::string_view key, std::size_t most, std::string_view where)
    -> std::expected<json::array, std::string> {
  auto list = element.at_key(key).and_then([](json::value const& v) { return v.get_array(); });
  if (!list) {
    return std::unexpected(std::format("{} {} must be a list", where, key));
  }
  if (list->size() > most) {
    return std::unexpected(std::format("{} {} must hold at most {} items", where, key, most));
  }
  return *list;
}

auto parse_finding(json::value const& element, std::string_view where) -> std::expected<store::review_finding, std::string> {
  if (auto closed = keys_within(element, {"severity", "scope", "title", "detail"}, {"path", "line", "lens"}, where); !closed) {
    return std::unexpected(std::move(closed.error()));
  }
  auto severity = text_at(element, "severity", where);
  auto scope    = text_at(element, "scope", where);
  auto title    = text_at(element, "title", where);
  auto detail   = text_at(element, "detail", where);
  auto path     = optional_text_at(element, "path", where);
  auto lens     = optional_text_at(element, "lens", where);
  auto line     = optional_integer_at(element, "line", where);
  for (auto const* problem : {&severity, &scope, &title, &detail}) {
    if (!*problem) {
      return std::unexpected(problem->error());
    }
  }
  if (!path) {
    return std::unexpected(std::move(path.error()));
  }
  if (!lens) {
    return std::unexpected(std::move(lens.error()));
  }
  if (!line) {
    return std::unexpected(std::move(line.error()));
  }
  return store::review_finding{.severity_ = std::move(*severity),
                               .scope_    = std::move(*scope),
                               .title_    = std::move(*title),
                               .detail_   = std::move(*detail),
                               .path_     = std::move(*path),
                               .line_     = *line,
                               .lens_     = std::move(*lens)};
}

auto parse_findings(json::value const& element, std::string_view key, std::string_view where)
    -> std::expected<std::vector<store::review_finding>, std::string> {
  auto list = list_at(element, key, store::max_findings, where);
  if (!list) {
    return std::unexpected(std::move(list.error()));
  }
  auto findings = std::vector<store::review_finding>{};
  auto position = std::size_t{0};
  for (auto const item : *list) {
    auto finding = parse_finding(item, std::format("{} {}[{}]", where, key, ++position));
    if (!finding) {
      return std::unexpected(std::move(finding.error()));
    }
    findings.push_back(std::move(*finding));
  }
  return findings;
}

// The value of a delivery request: {prompt, spec_path, branch, shape_name, max_rounds, fix_rounds, max_revisions,
// attempt_budget, budget_micro_usd, max_call_micro_usd, lenses, block_on_major}.
auto parse_delivery_request(json::value const& element) -> std::expected<store::delivery_request, std::string> {
  if (auto closed = keys_within(element,
                                {"prompt", "spec_path", "branch", "shape_name", "max_rounds", "fix_rounds", "max_revisions",
                                 "attempt_budget", "budget_micro_usd", "max_call_micro_usd", "lenses", "block_on_major"},
                                {}, "value");
      !closed) {
    return std::unexpected(std::move(closed.error()));
  }
  auto prompt    = text_at(element, "prompt", "value");
  auto spec_path = text_at(element, "spec_path", "value");
  auto branch    = text_at(element, "branch", "value");
  auto shape     = text_at(element, "shape_name", "value");
  for (auto const* problem : {&prompt, &spec_path, &branch, &shape}) {
    if (!*problem) {
      return std::unexpected(problem->error());
    }
  }
  auto rounds    = integer_at(element, "max_rounds", "value");
  auto fixes     = integer_at(element, "fix_rounds", "value");
  auto revisions = integer_at(element, "max_revisions", "value");
  auto attempts  = integer_at(element, "attempt_budget", "value");
  auto budget    = integer_at(element, "budget_micro_usd", "value");
  auto per_call  = integer_at(element, "max_call_micro_usd", "value");
  for (auto const* problem : {&rounds, &fixes, &revisions, &attempts, &budget, &per_call}) {
    if (!*problem) {
      return std::unexpected(problem->error());
    }
  }
  auto lenses = list_at(element, "lenses", 3, "value");
  if (!lenses) {
    return std::unexpected(std::move(lenses.error()));
  }
  auto names = words_at(element, "lenses", "value");
  if (!names) {
    return std::unexpected(std::move(names.error()));
  }
  auto major = flag_at(element, "block_on_major", "value");
  if (!major) {
    return std::unexpected(std::move(major.error()));
  }
  return store::delivery_request{.prompt_             = std::move(*prompt),
                                 .spec_path_          = std::move(*spec_path),
                                 .branch_             = std::move(*branch),
                                 .shape_name_         = std::move(*shape),
                                 .max_rounds_         = *rounds,
                                 .fix_rounds_         = *fixes,
                                 .max_revisions_      = *revisions,
                                 .attempt_budget_     = *attempts,
                                 .budget_micro_usd_   = *budget,
                                 .max_call_micro_usd_ = *per_call,
                                 .lenses_             = std::move(*names),
                                 .block_on_major_     = *major};
}

// The value of a pull request: {verdict, reason, title, body, branch, head?}.
auto parse_pull_request(json::value const& element) -> std::expected<store::pull_request, std::string> {
  if (auto closed = keys_within(element, {"verdict", "reason", "title", "body", "branch"}, {"head"}, "value"); !closed) {
    return std::unexpected(std::move(closed.error()));
  }
  auto verdict = text_at(element, "verdict", "value");
  auto reason  = text_at(element, "reason", "value");
  auto title   = text_at(element, "title", "value");
  auto body    = text_at(element, "body", "value");
  auto branch  = text_at(element, "branch", "value");
  auto head    = optional_text_at(element, "head", "value");
  for (auto const* problem : {&verdict, &reason, &title, &body, &branch}) {
    if (!*problem) {
      return std::unexpected(problem->error());
    }
  }
  if (!head) {
    return std::unexpected(std::move(head.error()));
  }
  return store::pull_request{.verdict_ = std::move(*verdict),
                             .reason_  = std::move(*reason),
                             .title_   = std::move(*title),
                             .body_    = std::move(*body),
                             .branch_  = std::move(*branch),
                             .head_    = std::move(*head)};
}

// The value of a review: {actor, summary, lenses, truncated, files_changed?, findings}.
auto parse_review(json::value const& element) -> std::expected<store::review, std::string> {
  if (auto closed = keys_within(element, {"actor", "summary", "lenses", "truncated", "findings"}, {"files_changed"}, "value");
      !closed) {
    return std::unexpected(std::move(closed.error()));
  }
  auto actor     = text_at(element, "actor", "value");
  auto summary   = text_at(element, "summary", "value");
  auto truncated = flag_at(element, "truncated", "value");
  auto files     = optional_integer_at(element, "files_changed", "value");
  auto findings  = parse_findings(element, "findings", "value");
  auto lenses    = std::vector<std::string>{};
  if (auto list = list_at(element, "lenses", 3, "value"); !list) {
    return std::unexpected(std::move(list.error()));
  } else {
    for (auto const item : *list) {
      auto lens = item.get<std::string>();
      if (!lens) {
        return std::unexpected("value lenses must hold only strings");
      }
      lenses.push_back(std::move(*lens));
    }
  }
  if (!actor) {
    return std::unexpected(std::move(actor.error()));
  }
  if (!summary) {
    return std::unexpected(std::move(summary.error()));
  }
  if (!truncated) {
    return std::unexpected(std::move(truncated.error()));
  }
  if (!files) {
    return std::unexpected(std::move(files.error()));
  }
  if (!findings) {
    return std::unexpected(std::move(findings.error()));
  }
  return store::review{.actor_         = std::move(*actor),
                       .summary_       = std::move(*summary),
                       .lenses_        = std::move(lenses),
                       .truncated_     = *truncated,
                       .files_changed_ = *files,
                       .findings_      = std::move(*findings)};
}

// The value of a decision: {action, reason, blocking, acceptance: [{name, passed}], steps: [{id, passed, commit?, failure?}],
// rework?: {summary, findings}}.
auto parse_decision(json::value const& element) -> std::expected<store::decision, std::string> {
  if (auto closed = keys_within(element, {"action", "reason", "blocking", "acceptance", "steps"}, {"rework"}, "value"); !closed) {
    return std::unexpected(std::move(closed.error()));
  }
  auto action   = text_at(element, "action", "value");
  auto reason   = text_at(element, "reason", "value");
  auto blocking = element.at_key("blocking").and_then([](json::value const& v) { return v.get<std::int64_t>(); });
  if (!action) {
    return std::unexpected(std::move(action.error()));
  }
  if (!reason) {
    return std::unexpected(std::move(reason.error()));
  }
  if (!blocking) {
    return std::unexpected("value blocking must be an integer");
  }
  auto value  = store::decision{.action_     = std::move(*action),
                                .reason_     = std::move(*reason),
                                .blocking_   = *blocking,
                                .acceptance_ = {},
                                .steps_      = {},
                                .rework_     = std::nullopt};
  auto checks = list_at(element, "acceptance", store::max_acceptance_checks, "value");
  if (!checks) {
    return std::unexpected(std::move(checks.error()));
  }
  auto position = std::size_t{0};
  for (auto const item : *checks) {
    auto const where = std::format("value acceptance[{}]", ++position);
    if (auto closed = keys_within(item, {"name", "passed"}, {}, where); !closed) {
      return std::unexpected(std::move(closed.error()));
    }
    auto name   = text_at(item, "name", where);
    auto passed = flag_at(item, "passed", where);
    if (!name) {
      return std::unexpected(std::move(name.error()));
    }
    if (!passed) {
      return std::unexpected(std::move(passed.error()));
    }
    value.acceptance_.push_back(store::check_outcome{.name_ = std::move(*name), .passed_ = *passed});
  }
  auto steps = list_at(element, "steps", store::max_decision_steps, "value");
  if (!steps) {
    return std::unexpected(std::move(steps.error()));
  }
  position = 0;
  for (auto const item : *steps) {
    auto const where = std::format("value steps[{}]", ++position);
    if (auto closed = keys_within(item, {"id", "passed"}, {"commit", "failure"}, where); !closed) {
      return std::unexpected(std::move(closed.error()));
    }
    auto id      = text_at(item, "id", where);
    auto passed  = flag_at(item, "passed", where);
    auto commit  = optional_text_at(item, "commit", where);
    auto failure = optional_text_at(item, "failure", where);
    if (!id) {
      return std::unexpected(std::move(id.error()));
    }
    if (!passed) {
      return std::unexpected(std::move(passed.error()));
    }
    if (!commit) {
      return std::unexpected(std::move(commit.error()));
    }
    if (!failure) {
      return std::unexpected(std::move(failure.error()));
    }
    value.steps_.push_back(store::step_outcome{
        .id_ = std::move(*id), .passed_ = *passed, .commit_ = std::move(*commit), .failure_ = std::move(*failure)});
  }
  if (auto sent_back = element.at_key("rework"); sent_back) {
    if (auto closed = keys_within(*sent_back, {"summary", "findings"}, {}, "value rework"); !closed) {
      return std::unexpected(std::move(closed.error()));
    }
    auto summary  = text_at(*sent_back, "summary", "value rework");
    auto findings = parse_findings(*sent_back, "findings", "value rework");
    if (!summary) {
      return std::unexpected(std::move(summary.error()));
    }
    if (!findings) {
      return std::unexpected(std::move(findings.error()));
    }
    value.rework_ = store::rework{.summary_ = std::move(*summary), .findings_ = std::move(*findings)};
  }
  return value;
}

// The value of an eval case: {name, verdict, scores: [{name, kind, passed | score, threshold?, met, note?}], note?, child_group?,
// child_item?}. Closed keys and types are checked here; the bounds and the rules between the fields are the store's. The two
// `child_` members name the child group and the item that ran the case; the capability replaces them with the run's
// identifier (`case_run_id`), which the workflow cannot see.
auto eval_keys_within(json::value const& element, std::initializer_list<std::string_view> keys, std::string_view where)
    -> std::expected<void, std::string> {
  auto const object = element.get_object();
  if (!object) {
    return std::unexpected(std::format("{} is not an object", where));
  }
  for (auto const member : *object) {
    if (!std::ranges::contains(keys, member.key_)) {
      return std::unexpected(std::format("{} has an unknown key", where));
    }
  }
  return {};
}

auto eval_optional_text(json::value const& element, std::string_view key, std::string_view where)
    -> std::expected<std::optional<std::string>, std::string> {
  auto const member = element.at_key(key);
  if (!member) {
    return std::optional<std::string>{};
  }
  auto text = member->get<std::string>();
  if (!text) {
    return std::unexpected(std::format("{} {} must be a string", where, key));
  }
  return std::optional<std::string>{std::move(*text)};
}

auto optional_number_at(json::value const& element, std::string_view key, std::string_view where)
    -> std::expected<std::optional<double>, std::string> {
  auto const member = element.at_key(key);
  if (!member) {
    return std::optional<double>{};
  }
  auto number = member->get<double>();
  if (!number) {
    return std::unexpected(std::format("{} {} must be a number", where, key));
  }
  return std::optional<double>{*number};
}

auto count_at(json::value const& element, std::string_view key, std::string_view where)
    -> std::expected<std::int64_t, std::string> {
  auto number = element.at_key(key).and_then([](json::value const& v) { return v.get<std::int64_t>(); });
  if (!number) {
    return std::unexpected(std::format("{} {} must be a whole number", where, key));
  }
  return *number;
}

auto parse_eval_score(json::value const& element, std::string_view where) -> std::expected<store::eval_score, std::string> {
  if (auto closed = eval_keys_within(element, {"name", "kind", "passed", "score", "threshold", "met", "note"}, where); !closed) {
    return std::unexpected(std::move(closed.error()));
  }
  auto name      = text_at(element, "name", where);
  auto kind      = text_at(element, "kind", where);
  auto met       = element.at_key("met").and_then([](json::value const& v) { return v.get<bool>(); });
  auto passed    = element.at_key("passed");
  auto score     = optional_number_at(element, "score", where);
  auto threshold = optional_number_at(element, "threshold", where);
  auto note      = eval_optional_text(element, "note", where);
  if (!name) {
    return std::unexpected(std::move(name.error()));
  }
  if (!kind) {
    return std::unexpected(std::move(kind.error()));
  }
  if (!met) {
    return std::unexpected(std::format("{} met must be a boolean", where));
  }
  for (auto const* problem : {&score, &threshold}) {
    if (!*problem) {
      return std::unexpected(problem->error());
    }
  }
  if (!note) {
    return std::unexpected(std::move(note.error()));
  }
  auto value = store::eval_score{.name_ = std::move(*name), .kind_ = std::move(*kind), .met_ = *met};
  if (passed) {
    auto flag = passed->get<bool>();
    if (!flag) {
      return std::unexpected(std::format("{} passed must be a boolean", where));
    }
    value.passed_ = *flag;
  }
  value.score_     = *score;
  value.threshold_ = *threshold;
  value.note_      = std::move(*note);
  return value;
}

// A case as a workflow writes it: the case and, when it names the run that ran it, the child group and item to look up.
struct parsed_eval_case {
  store::eval_case                                   value_;
  std::optional<std::pair<std::string, std::string>> run_;
};

auto parse_eval_case(json::value const& element) -> std::expected<parsed_eval_case, std::string> {
  if (auto closed = eval_keys_within(element, {"name", "verdict", "scores", "note", "child_group", "child_item"}, "value");
      !closed) {
    return std::unexpected(std::move(closed.error()));
  }
  auto       name    = text_at(element, "name", "value");
  auto       verdict = text_at(element, "verdict", "value");
  auto       note    = eval_optional_text(element, "note", "value");
  auto       group   = eval_optional_text(element, "child_group", "value");
  auto       item    = eval_optional_text(element, "child_item", "value");
  auto const scores  = element.at_key("scores").and_then([](json::value const& v) { return v.get_array(); });
  if (!name) {
    return std::unexpected(std::move(name.error()));
  }
  if (!verdict) {
    return std::unexpected(std::move(verdict.error()));
  }
  if (!note) {
    return std::unexpected(std::move(note.error()));
  }
  if (!group) {
    return std::unexpected(std::move(group.error()));
  }
  if (!item) {
    return std::unexpected(std::move(item.error()));
  }
  if (group->has_value() != item->has_value()) {
    return std::unexpected("value child_group and child_item are given together or not at all");
  }
  if (!scores) {
    return std::unexpected("value scores must be a list");
  }
  if (scores->size() > store::max_eval_scores) {
    return std::unexpected(std::format("value scores must be at most {} scores", store::max_eval_scores));
  }
  auto value =
      store::eval_case{.name_ = std::move(*name), .verdict_ = std::move(*verdict), .scores_ = {}, .note_ = std::move(*note)};
  auto position = std::size_t{0};
  for (auto const each : *scores) {
    auto score = parse_eval_score(each, std::format("scores[{}]", ++position));
    if (!score) {
      return std::unexpected(std::move(score.error()));
    }
    value.scores_.push_back(std::move(*score));
  }
  auto parsed = parsed_eval_case{.value_ = std::move(value), .run_ = std::nullopt};
  if (group->has_value()) {
    parsed.run_ = std::pair{std::move(**group), std::move(**item)};
  }
  return parsed;
}

// The value of an eval summary: {mode, models: {vendor: model}, spent_usd, ceiling_usd?, cases, passed, failed, errors, skipped,
// eval_sha256, case_files: {file: sha256}, recordings_sha256?}.
auto string_members_at(json::value const& element, std::string_view key, std::string_view where)
    -> std::expected<std::map<std::string, std::string, std::less<>>, std::string> {
  auto const object = element.at_key(key).and_then([](json::value const& v) { return v.get_object(); });
  if (!object) {
    return std::unexpected(std::format("{} {} must be an object", where, key));
  }
  auto map = std::map<std::string, std::string, std::less<>>{};
  for (auto const member : *object) {
    auto text = member.value_.get<std::string>();
    if (!text) {
      return std::unexpected(std::format("{} {} must hold only strings", where, key));
    }
    map.emplace(std::string{member.key_}, std::move(*text));
  }
  return map;
}

auto parse_eval_summary(json::value const& element) -> std::expected<store::eval_summary, std::string> {
  if (auto closed = eval_keys_within(element,
                                     {"mode", "models", "spent_usd", "ceiling_usd", "cases", "passed", "failed", "errors",
                                      "skipped", "eval_sha256", "case_files", "recordings_sha256"},
                                     "value");
      !closed) {
    return std::unexpected(std::move(closed.error()));
  }
  auto mode      = text_at(element, "mode", "value");
  auto models    = string_members_at(element, "models", "value");
  auto spent     = element.at_key("spent_usd").and_then([](json::value const& v) { return v.get<double>(); });
  auto ceiling   = optional_number_at(element, "ceiling_usd", "value");
  auto sha       = text_at(element, "eval_sha256", "value");
  auto files     = string_members_at(element, "case_files", "value");
  auto recording = eval_optional_text(element, "recordings_sha256", "value");
  auto counts    = std::array<std::expected<std::int64_t, std::string>, 5>{
      count_at(element, "cases", "value"), count_at(element, "passed", "value"), count_at(element, "failed", "value"),
      count_at(element, "errors", "value"), count_at(element, "skipped", "value")};
  if (!mode) {
    return std::unexpected(std::move(mode.error()));
  }
  if (!models) {
    return std::unexpected(std::move(models.error()));
  }
  if (!spent) {
    return std::unexpected("value spent_usd must be a number");
  }
  if (!ceiling) {
    return std::unexpected(std::move(ceiling.error()));
  }
  if (!sha) {
    return std::unexpected(std::move(sha.error()));
  }
  if (!files) {
    return std::unexpected(std::move(files.error()));
  }
  if (!recording) {
    return std::unexpected(std::move(recording.error()));
  }
  for (auto const& count : counts) {
    if (!count) {
      return std::unexpected(count.error());
    }
  }
  return store::eval_summary{.mode_              = std::move(*mode),
                             .models_            = std::move(*models),
                             .spent_usd_         = *spent,
                             .ceiling_usd_       = *ceiling,
                             .cases_             = *counts[0],
                             .passed_            = *counts[1],
                             .failed_            = *counts[2],
                             .errors_            = *counts[3],
                             .skipped_           = *counts[4],
                             .eval_sha256_       = std::move(*sha),
                             .case_files_        = std::move(*files),
                             .recordings_sha256_ = std::move(*recording)};
}

/// What one call writes: the parsed value of its kind.
struct publishing_gate {
  store::gate content_;        ///< The gate.
  std::string publication_id_; ///< The publication its summary shows.
};

using record_value = std::variant<store::plan, store::gate, publishing_gate, store::gate_settlement, store::delivery_request,
                                  store::pull_request, store::review, store::decision, store::eval_case, store::eval_summary>;

// A plan's key is its revision: digits, no leading zero, at most nine of them.
auto revision_of(std::string_view key) -> std::optional<std::int64_t> {
  if (key.empty() || key.size() > 9 || key.front() == '0' ||
      !std::ranges::all_of(key, [](char c) { return c >= '0' && c <= '9'; })) {
    return std::nullopt;
  }
  auto number = std::int64_t{};
  std::from_chars(key.data(), key.data() + key.size(), number);
  return number;
}

// A review's or a decision's key is its round: digits, no leading zero, 1 to 99.
auto round_of(std::string_view key) -> std::optional<std::int64_t> {
  auto const number = revision_of(key);
  if (!number || *number > store::max_round) {
    return std::nullopt;
  }
  return number;
}

// An eval case's key is its position: digits, no leading zero, 1 to 64.
auto position_of(std::string_view key) -> std::optional<std::int64_t> {
  auto const number = revision_of(key);
  if (!number || *number > static_cast<std::int64_t>(store::max_eval_cases)) {
    return std::nullopt;
  }
  return number;
}

// ---------------------------------------------------------------------------

auto result_of(record_kind kind, std::string_view run_id, std::string_view key, store::put_result const& put)
    -> std::expected<json::document, std::string> {
  auto text = json::writer{}
                  .begin_object()
                  .key("record")
                  .value(record_name(kind))
                  .key("run_id")
                  .value(run_id)
                  .key("key")
                  .value(key)
                  .key("sha256")
                  .value(std::string_view{put.sha256_})
                  .key("created")
                  .value(put.created_)
                  .end_object()
                  .finish();
  if (!text) {
    return fixed("the result could not be encoded");
  }
  auto document = json::document::parse(*text);
  if (!document) {
    return fixed("the result could not be encoded");
  }
  return std::move(*document);
}

class store_putter {
  cap::capability_descriptor _descriptor{.name_                 = std::string{capability_name},
                                         .version_              = 1,
                                         .input_schema_digest_  = input_schema_sha256(),
                                         .output_schema_digest_ = result_schema_sha256(),
                                         .limits_schema_digest_ = limits_schema_sha256(),
                                         .default_              = cap::call_default::run_again,
                                         .implementation_       = std::string{implementation}};
  options                    _settings;

  // One write on a connection of its own: open (creating and migrating), write in one transaction, commit, close.
  auto write(record_kind kind, std::string_view run_id, std::string_view writer_run_id, std::string_view key,
             record_value const& value) -> cap::call_outcome {
    if (_settings.identity_.empty()) {
      return centurion::capability::refuse("store_unavailable", "the host names no engine database for the store");
    }
    // The host is the one writer that always migrates: the run that writes is evaluated here.
    auto opened = store::open_writer(*_settings.file_, _settings.identity_);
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
    auto put = std::visit(
        [&](auto const& content) -> std::expected<store::put_result, store::error> {
          using content_type = std::decay_t<decltype(content)>;
          if constexpr (std::is_same_v<content_type, store::plan>) {
            auto const revision = revision_of(key);
            if (!revision) {
              return std::unexpected(
                  store::error(store::error_code::invalid_input, "key must be the revision: digits, no leading zero"));
            }
            return store::put_plan(*opened, run_id, writer_run_id, *revision, content);
          } else if constexpr (std::is_same_v<content_type, store::gate>) {
            return store::put_gate(*opened, run_id, writer_run_id, key, content);
          } else if constexpr (std::is_same_v<content_type, publishing_gate>) {
            return store::put_gate(*opened, run_id, writer_run_id, key, content.content_, content.publication_id_);
          } else if constexpr (std::is_same_v<content_type, store::gate_settlement>) {
            return store::put_gate_settlement(*opened, run_id, writer_run_id, key, content);
          } else if constexpr (std::is_same_v<content_type, store::delivery_request>) {
            return store::put_delivery_request(*opened, run_id, writer_run_id, content);
          } else if constexpr (std::is_same_v<content_type, store::pull_request>) {
            return store::put_pull_request(*opened, run_id, writer_run_id, content);
          } else if constexpr (std::is_same_v<content_type, store::review>) {
            return store::put_review(*opened, run_id, writer_run_id, round_of(key).value_or(0), content);
          } else if constexpr (std::is_same_v<content_type, store::decision>) {
            return store::put_decision(*opened, run_id, writer_run_id, round_of(key).value_or(0), content);
          } else if constexpr (std::is_same_v<content_type, store::eval_case>) {
            return store::put_eval_case(*opened, run_id, writer_run_id, position_of(key).value_or(0), content);
          } else {
            return store::put_eval_summary(*opened, run_id, writer_run_id, content);
          }
        },
        value);
    if (!put) {
      switch (put.error().code()) {
      case store::error_code::record_conflict:
        return centurion::capability::refuse("record_conflict", std::string{put.error().message()});
      case store::error_code::invalid_input:
        return centurion::capability::refuse("invalid_input", std::string{put.error().message()});
      case store::error_code::publication_not_shown:
        return centurion::capability::refuse("publication_not_shown", std::string{put.error().message()});
      default:
        return centurion::capability::refuse("store_unavailable", std::string{put.error().message()}, true);
      }
    }
    if (_settings.probe_) {
      auto expected = _settings.probe_->fail_after_commit_.load();
      while (expected > 0 && !_settings.probe_->fail_after_commit_.compare_exchange_weak(expected, expected - 1)) {
      }
      if (expected > 0) {
        return centurion::capability::refuse("store_unavailable",
                                             "the store write was committed and the call failed after it (test seam)", true);
      }
    }
    auto value_doc    = result_of(kind, run_id, key, *put);
    auto recorded_doc = result_of(kind, run_id, key, *put);
    if (!value_doc || !recorded_doc) {
      return centurion::capability::refuse("store_unavailable", "the store result could not be encoded");
    }
    return cap::capability_result{.value_ = std::move(*value_doc), .recorded_ = std::move(*recorded_doc)};
  }

public:
  static constexpr auto admission_policy =
      capability::admission::installed_bundles_only("store_admission_refused", "only an installed bundle may write to the store");
  static constexpr auto pool = capability::pool_size{.workers_ = 2, .capacity_ = 16};
  using limits               = store_capability::limits;

  static auto parse_limits(std::string_view text) -> std::expected<limits, std::string> {
    return validate_limits(text);
  }

  explicit store_putter(options settings) : _settings(std::move(settings)) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& {
    return _descriptor;
  }

  auto run(cap::capability_context context, json::value input, limits const& granted, capability::lazy_pool& workers)
      -> async::task<cap::call_outcome> {
    auto const object = input.get_object();
    if (!object || object->size() != 3) {
      co_return centurion::capability::refuse("invalid_input", "the input must have exactly record, key and value");
    }
    for (auto const member : *object) {
      if (member.key_ != "record" && member.key_ != "key" && member.key_ != "value") {
        co_return centurion::capability::refuse("invalid_input", "the input must have exactly record, key and value");
      }
    }
    auto const name = input.at_key("record").and_then([](json::value const& v) { return v.get<std::string>(); });
    auto const key  = input.at_key("key").and_then([](json::value const& v) { return v.get<std::string>(); });
    auto const body = input.at_key("value");
    if (!name || !key || !body || key->empty() || key->size() > 64) {
      co_return centurion::capability::refuse("invalid_input", "record and key must be strings, and value an object");
    }
    auto const kind = record_kind_named(*name);
    if (!kind) {
      co_return centurion::capability::refuse("invalid_input", "record is not a kind the store keeps");
    }
    if (!workflow_writes(*kind)) {
      // The CLI writes answers and notes, and the workspace capability writes snapshots, so a workflow cannot forge one.
      co_return centurion::capability::refuse("record_not_writable", "a workflow does not write this kind of record");
    }
    if (!std::ranges::contains(granted.records_, *kind)) {
      co_return centurion::capability::refuse("record_not_granted", "the grant does not allow this kind of record");
    }
    auto const body_text = json::minify(*body);
    if (!body_text || body_text->size() > max_value_bytes) {
      co_return centurion::capability::refuse("invalid_input",
                                              std::format("value must be an object of at most {} bytes", max_value_bytes));
    }

    // One branch per kind; each has its own parser and table.
    auto content  = std::expected<record_value, std::string>{};
    auto case_run = std::optional<std::pair<std::string, std::string>>{};
    switch (*kind) {
    case record_kind::plan: {
      auto parsed_plan = parse_plan(*body);
      if (!parsed_plan) {
        co_return centurion::capability::refuse("invalid_input", std::move(parsed_plan.error()));
      }
      if (auto valid = store::validate(*parsed_plan); !valid) {
        co_return centurion::capability::refuse("invalid_input", std::string{valid.error().message()});
      }
      if (!revision_of(*key)) {
        co_return centurion::capability::refuse("invalid_input", "key must be the revision: digits, no leading zero");
      }
      content = record_value{std::move(*parsed_plan)};
      break;
    }
    case record_kind::gate: {
      auto shown       = std::optional<std::string>{};
      auto parsed_gate = parse_gate(*body, shown);
      if (!parsed_gate) {
        co_return centurion::capability::refuse("invalid_input", std::move(parsed_gate.error()));
      }
      // A gate that shows a publication may hold a longer summary; the store checks it against its own bound.
      if (auto valid = shown ? std::expected<void, store::error>{} : store::validate(*parsed_gate); !valid) {
        co_return centurion::capability::refuse("invalid_input", std::string{valid.error().message()});
      }
      if (auto valid = store::validate_gate_key(*key); !valid) {
        co_return centurion::capability::refuse("invalid_input", std::string{valid.error().message()});
      }
      content = shown ? record_value{publishing_gate{std::move(*parsed_gate), std::move(*shown)}}
                      : record_value{std::move(*parsed_gate)};
      break;
    }
    case record_kind::gate_settlement: {
      auto parsed_settlement = parse_settlement(*body);
      if (!parsed_settlement) {
        co_return centurion::capability::refuse("invalid_input", std::move(parsed_settlement.error()));
      }
      if (auto valid = store::validate(*parsed_settlement); !valid) {
        co_return centurion::capability::refuse("invalid_input", std::string{valid.error().message()});
      }
      if (auto valid = store::validate_gate_key(*key); !valid) {
        co_return centurion::capability::refuse("invalid_input", std::string{valid.error().message()});
      }
      content = record_value{std::move(*parsed_settlement)};
      break;
    }
    case record_kind::delivery_request: {
      auto parsed_request = parse_delivery_request(*body);
      if (!parsed_request) {
        co_return centurion::capability::refuse("invalid_input", std::move(parsed_request.error()));
      }
      if (auto valid = store::validate(*parsed_request); !valid) {
        co_return centurion::capability::refuse("invalid_input", std::string{valid.error().message()});
      }
      if (*key != "request") {
        co_return centurion::capability::refuse("invalid_input", "key must be request");
      }
      content = record_value{std::move(*parsed_request)};
      break;
    }
    case record_kind::pull_request: {
      auto parsed_request = parse_pull_request(*body);
      if (!parsed_request) {
        co_return centurion::capability::refuse("invalid_input", std::move(parsed_request.error()));
      }
      if (auto valid = store::validate(*parsed_request); !valid) {
        co_return centurion::capability::refuse("invalid_input", std::string{valid.error().message()});
      }
      if (*key != "pr") {
        co_return centurion::capability::refuse("invalid_input", "key must be pr");
      }
      content = record_value{std::move(*parsed_request)};
      break;
    }
    case record_kind::review: {
      auto parsed_review = parse_review(*body);
      if (!parsed_review) {
        co_return centurion::capability::refuse("invalid_input", std::move(parsed_review.error()));
      }
      if (auto valid = store::validate(*parsed_review); !valid) {
        co_return centurion::capability::refuse("invalid_input", std::string{valid.error().message()});
      }
      if (!round_of(*key)) {
        co_return centurion::capability::refuse("invalid_input", "key must be the round: digits from 1 to 99, no leading zero");
      }
      content = record_value{std::move(*parsed_review)};
      break;
    }
    case record_kind::decision: {
      auto parsed_decision = parse_decision(*body);
      if (!parsed_decision) {
        co_return centurion::capability::refuse("invalid_input", std::move(parsed_decision.error()));
      }
      if (auto valid = store::validate(*parsed_decision); !valid) {
        co_return centurion::capability::refuse("invalid_input", std::string{valid.error().message()});
      }
      if (!round_of(*key)) {
        co_return centurion::capability::refuse("invalid_input", "key must be the round: digits from 1 to 99, no leading zero");
      }
      content = record_value{std::move(*parsed_decision)};
      break;
    }
    case record_kind::eval_case: {
      auto parsed_case = parse_eval_case(*body);
      if (!parsed_case) {
        co_return centurion::capability::refuse("invalid_input", std::move(parsed_case.error()));
      }
      if (parsed_case->run_) {
        if (!_settings.children_ || !_settings.children_->bound()) {
          co_return centurion::capability::refuse("invalid_input", "this runtime does not name the runs of an eval's cases");
        }
        case_run = std::move(parsed_case->run_);
      }
      if (auto valid = store::validate(parsed_case->value_); !valid) {
        co_return centurion::capability::refuse("invalid_input", std::string{valid.error().message()});
      }
      if (!position_of(*key)) {
        co_return centurion::capability::refuse("invalid_input",
                                                "key must be the case's position: digits from 1 to 64, no leading zero");
      }
      content = record_value{std::move(parsed_case->value_)};
      break;
    }
    case record_kind::eval_summary: {
      auto parsed_summary = parse_eval_summary(*body);
      if (!parsed_summary) {
        co_return centurion::capability::refuse("invalid_input", std::move(parsed_summary.error()));
      }
      if (auto valid = store::validate(*parsed_summary); !valid) {
        co_return centurion::capability::refuse("invalid_input", std::string{valid.error().message()});
      }
      if (*key != "summary") {
        co_return centurion::capability::refuse("invalid_input", "key must be summary");
      }
      content = record_value{std::move(*parsed_summary)};
      break;
    }
    default:
      co_return centurion::capability::refuse("record_not_writable", "a workflow does not write this kind of record");
    }
    if (!_settings.file_) {
      co_return centurion::capability::refuse("store_unavailable", "no store is configured");
    }
    if (_settings.probe_) {
      _settings.probe_->puts_.fetch_add(1);
    }
    co_await async::resume_on(workers.get());
    if (case_run) {
      // On the capability's own pool: the lookup reads the engine's child groups.
      std::get<store::eval_case>(*content).case_run_id_ =
          _settings.children_->find(context.root_run_id_, case_run->first, case_run->second);
    }
    co_return write(*kind, context.root_run_id_, context.run_id_, *key, *content);
  }
};

} // namespace

/// @cond implementation
void child_runs::bind(lookup found) {
  auto const guard = std::scoped_lock{_mutex};
  _lookup          = std::move(found);
}

auto child_runs::bound() const -> bool {
  auto const guard = std::scoped_lock{_mutex};
  return static_cast<bool>(_lookup);
}

auto child_runs::find(std::string_view root_run_id, std::string_view group, std::string_view item) const
    -> std::optional<std::string> {
  auto found = lookup{};
  {
    auto const guard = std::scoped_lock{_mutex};
    found            = _lookup;
  }
  return found ? found(root_run_id, group, item) : std::nullopt;
}

auto record_name(record_kind kind) -> std::string_view {
  switch (kind) {
  case record_kind::plan:
    return "plan";
  case record_kind::gate:
    return "gate";
  case record_kind::gate_settlement:
    return "gate_settlement";
  case record_kind::delivery_request:
    return "delivery_request";
  case record_kind::pull_request:
    return "pull_request";
  case record_kind::review:
    return "review";
  case record_kind::decision:
    return "decision";
  case record_kind::gate_answer:
    return "gate_answer";
  case record_kind::steering_note:
    return "steering_note";
  case record_kind::workspace_snapshot:
    return "workspace_snapshot";
  case record_kind::eval_case:
    return "eval_case";
  case record_kind::eval_summary:
    return "eval_summary";
  case record_kind::model_calls:
    return "model_calls";
  }
  return {};
}

auto record_kind_named(std::string_view name) -> std::optional<record_kind> {
  for (auto const kind : {record_kind::plan, record_kind::gate, record_kind::gate_settlement, record_kind::delivery_request,
                          record_kind::pull_request, record_kind::review, record_kind::decision, record_kind::gate_answer,
                          record_kind::steering_note, record_kind::workspace_snapshot, record_kind::eval_case,
                          record_kind::eval_summary, record_kind::model_calls}) {
    if (record_name(kind) == name) {
      return kind;
    }
  }
  return std::nullopt;
}

auto workflow_writes(record_kind kind) -> bool {
  return kind == record_kind::plan || kind == record_kind::gate || kind == record_kind::gate_settlement ||
         kind == record_kind::delivery_request || kind == record_kind::pull_request || kind == record_kind::review ||
         kind == record_kind::decision || kind == record_kind::eval_case || kind == record_kind::eval_summary;
}

auto workflow_reads(record_kind kind) -> bool {
  return kind == record_kind::gate_answer || kind == record_kind::steering_note || kind == record_kind::model_calls;
}

auto input_schema_json() -> std::string_view {
  return input_schema;
}
auto result_schema_json() -> std::string_view {
  return result_schema;
}
auto limits_schema_json() -> std::string_view {
  return limits_schema;
}
auto input_schema_sha256() -> std::string {
  return engine::crypto::sha256_hex(input_schema);
}
auto result_schema_sha256() -> std::string {
  return engine::crypto::sha256_hex(result_schema);
}
auto limits_schema_sha256() -> std::string {
  return engine::crypto::sha256_hex(limits_schema);
}

auto validate_limits(std::string_view limits_json) -> std::expected<limits, std::string> {
  return validate_limits_for(limits_json, workflow_writes);
}

auto validate_limits_for(std::string_view limits_json, bool (*allowed)(record_kind)) -> std::expected<limits, std::string> {
  if (limits_json.empty() || limits_json.size() > 1'024) {
    return fixed("limits are empty or too large");
  }
  auto const document = json::document::parse(limits_json);
  if (!document) {
    return fixed("limits are not one JSON object");
  }
  auto const root   = document->root();
  auto const object = root.get_object();
  if (!object || object->size() != 1) {
    return fixed("limits must have exactly records");
  }
  for (auto const member : *object) {
    if (member.key_ != "records") {
      return fixed("limits must have exactly records");
    }
  }
  auto const list = root.at_key("records").and_then([](json::value const& v) { return v.get_array(); });
  if (!list || list->size() == 0) {
    return fixed("records must be a non-empty list");
  }
  auto granted = limits{};
  for (auto const item : *list) {
    auto const name = item.get<std::string_view>();
    auto const kind = name ? record_kind_named(*name) : std::nullopt;
    if (!kind || !allowed(*kind)) {
      return fixed("records must name kinds this capability serves");
    }
    if (std::ranges::contains(granted.records_, *kind)) {
      return fixed("records must not repeat a kind");
    }
    granted.records_.push_back(*kind);
  }
  return granted;
}

auto make(options settings) -> std::shared_ptr<capability::declared_capability> {
  return capability::make<store_putter>(std::move(settings));
}
/// @endcond

} // namespace centurion::capabilities::store_capability
