/// @file
/// @brief Implements Centurion's telemetry hosts and the capability wrapper.
module;

#include <unistd.h>

module centurion.capabilities.telemetry;

import std;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.log;
import centurion.engine.telemetry;

namespace centurion::capabilities::telemetry {

namespace {

namespace cap  = engine::capability;
namespace json = engine::json;
namespace log  = engine::log;
namespace otel = engine::telemetry;

constexpr log::logger agent_log{"centurion.agent"};
constexpr log::logger model_log{"centurion.model"};
constexpr log::logger session_log{"centurion.session"};
constexpr log::logger workspace_log{"centurion.workspace"};
constexpr log::logger check_log{"centurion.check"};
constexpr log::logger publish_log{"centurion.publish"};
/// The check activity's registered name, before its `@version`.
constexpr std::string_view check_activity = "centurion.check@";

/// What a capability's calls are, for the logs and metrics only some of them get.
enum class call_kind : std::uint8_t { agent, turn, session, snapshot, take, exec, publish, other };

auto kind_of(std::string_view name) -> call_kind {
  if (name == "agent.run") {
    return call_kind::agent;
  }
  if (name == "turn.call") {
    return call_kind::turn;
  }
  if (name == "session.run") {
    return call_kind::session;
  }
  if (name == "workspace.changes") {
    return call_kind::snapshot;
  }
  if (name == "workspace.take") {
    return call_kind::take;
  }
  if (name == "process.exec") {
    return call_kind::exec;
  }
  if (name == "git.publish") {
    return call_kind::publish;
  }
  return call_kind::other;
}

auto text_at(json::value root, std::string_view key) -> std::optional<std::string> {
  auto found = root.at_key(key).and_then([](json::value item) { return item.get<std::string>(); });
  return found ? std::optional{std::move(*found)} : std::nullopt;
}

auto number_at(json::value root, std::string_view key) -> std::optional<double> {
  auto found = root.at_key(key);
  if (!found) {
    return std::nullopt;
  }
  if (auto whole = found->get<std::int64_t>()) {
    return static_cast<double>(*whole);
  }
  if (auto real = found->get<double>()) {
    return *real;
  }
  return std::nullopt;
}

auto text(std::string key, std::string value) -> otel::attribute {
  return otel::attribute{.key_ = std::move(key), .value_ = std::move(value)};
}

auto metric(std::string name, std::string unit, otel::instrument kind, double value, otel::attributes attributes)
    -> otel::metric_point {
  return otel::metric_point{.name_       = std::move(name),
                            .unit_       = std::move(unit),
                            .instrument_ = kind,
                            .value_      = value,
                            .attributes_ = std::move(attributes),
                            .time_       = std::chrono::system_clock::now()};
}

/// What one call came to: `ok`, or the result's own outcome (an agent's `completed`, `vendor_failed`, ...), or the
/// failure's code.
struct settled {
  bool        failed_{};
  std::string outcome_;
};

/// A closed label: @p value when it is one of @p allowed, else `other`.
auto closed(std::string_view value, std::initializer_list<std::string_view> allowed) -> std::string {
  return std::ranges::find(allowed, value) != allowed.end() ? std::string{value} : std::string{"other"};
}

auto vendor_label(std::string_view vendor) -> std::string {
  return closed(vendor, {"claude", "codex", "anthropic"});
}

/// A model's name as a label: `unknown` when the call named none, else bounded by the engine's guard.
auto model_label(std::string_view model) -> std::string {
  return model.empty() ? std::string{"unknown"} : otel::bounded_label("centurion.agent", "model", model);
}

/// The outcomes of an agent call and of a turn; anything else, such as a failure's code, is `other`.
auto outcome_label(std::string_view outcome) -> std::string {
  return closed(outcome,
                {"completed", "blocked", "vendor_failed", "schema_unmet", "invalid_stdout", "output_limit", "answer_limit",
                 "nonzero_exit", "timed_out", "cancelled", "evidence_failure", "launch_failure", "refused", "backend_unavailable",
                 "rate_limited", "budget_exceeded", "invalid_output", "vendor_action_used", "deadline_exceeded"});
}

auto billing_label(std::string_view billing) -> std::string {
  return closed(billing, {"cli_reported", "tokens_only", "api_list_price", "api_unpriced", "codex_list_price_estimate",
                          "codex_unpriced", "subscription"});
}

/// The tool of a refusal as a label: Claude Code's own tools as they are, any MCP tool as `mcp`, anything else `other`.
auto tool_label(std::string_view tool) -> std::string {
  if (tool.starts_with("mcp__")) {
    return "mcp";
  }
  return closed(tool, {"Bash", "Read", "Grep", "Glob", "Edit", "Write", "MultiEdit", "NotebookEdit", "WebFetch", "WebSearch",
                       "Task", "TodoWrite", "command", "unknown"});
}

/// What a model call used and cost, read from an agent call's receipt or a turn's result: counts, a cost, a billing and the
/// vendor's own ids. Never any text.
struct model_usage {
  std::string           vendor_;
  std::string           model_;
  std::string           billing_{};
  std::string           implementation_{};
  std::string           session_{};
  std::string           stop_reason_{};
  std::optional<double> input_{};
  std::optional<double> output_{};
  std::optional<double> cache_read_{};
  std::optional<double> cache_write_{};
  std::optional<double> cost_{};
  std::optional<double> turns_{};

  [[nodiscard]] auto any_tokens() const -> bool {
    return input_ || output_ || cache_read_ || cache_write_;
  }
};

auto usage_of(call_kind kind, json::value result, std::string const& vendor, std::string const& model) -> model_usage {
  auto out    = model_usage{.vendor_ = vendor, .model_ = model};
  auto source = result;
  if (kind == call_kind::turn) {
    out.stop_reason_ = text_at(result, "stop_reason").value_or("");
    auto entry       = std::optional<json::value>{};
    if (auto calls = result.at_key("model_calls").and_then([](json::value v) { return v.get_array(); })) {
      for (auto const call : *calls) {
        entry = call;
        break;
      }
    }
    if (!entry) {
      return out;
    }
    source       = *entry;
    out.billing_ = text_at(source, "billing").value_or("");
  } else {
    out.implementation_ = text_at(result, "implementation").value_or("");
    out.session_        = text_at(result, "session_id").value_or("");
    out.turns_          = number_at(result, "num_turns");
  }
  out.vendor_ = text_at(source, "vendor").value_or(out.vendor_);
  if (auto const served = text_at(source, "model"); served && !served->empty()) {
    out.model_ = *served;
  }
  if (auto usage = source.at_key("usage"); usage && usage->type() == json::value_type::object) {
    out.input_       = number_at(*usage, "input_tokens");
    out.output_      = number_at(*usage, "output_tokens");
    out.cache_read_  = number_at(*usage, "cache_read_tokens");
    out.cache_write_ = number_at(*usage, "cache_write_tokens");
  }
  out.cost_ = number_at(source, "cost_usd");
  return out;
}

/// The model-usage metrics of a finished model call, by vendor, model and kind: tokens and cost carry the billing, the
/// duration the outcome.
auto model_metrics(call_kind kind, model_usage const& used, std::string const& outcome, double milliseconds) -> void {
  auto const kind_name = std::string{kind == call_kind::turn ? "turn" : "agent"};
  auto const billing   = billing_label(used.billing_);
  auto const series    = [&](std::optional<std::string> direction, bool billed) {
    auto attributes = otel::attributes{text("vendor", vendor_label(used.vendor_)), text("model", model_label(used.model_)),
                                       text("kind", kind_name)};
    if (billed) {
      attributes.push_back(text("billing", billing));
    }
    if (direction) {
      attributes.push_back(text("direction", *direction));
    }
    return attributes;
  };
  for (auto const& [value, direction] :
       {std::pair{used.input_, "input"}, std::pair{used.output_, "output"}, std::pair{used.cache_read_, "cache_read"},
        std::pair{used.cache_write_, "cache_write"}}) {
    if (value) {
      otel::emit(metric("centurion.agent.tokens", "{token}", otel::instrument::counter, *value, series(direction, true)));
    }
  }
  if (used.cost_) {
    otel::emit(metric("centurion.agent.cost", "USD", otel::instrument::counter, *used.cost_, series(std::nullopt, true)));
  }
  auto duration = series(std::nullopt, false);
  duration.push_back(text("outcome", outcome_label(outcome)));
  otel::emit(metric("centurion.agent.duration", "ms", otel::instrument::histogram, milliseconds, std::move(duration)));
}

/// The usage a span or a log record carries, under OpenTelemetry's names for it.
auto usage_attributes(model_usage const& used) -> otel::attributes {
  auto       out   = otel::attributes{};
  auto const count = [&](std::string name, std::optional<double> const& value) {
    if (value) {
      out.push_back(otel::attribute{.key_ = std::move(name), .value_ = static_cast<std::int64_t>(*value)});
    }
  };
  count("gen_ai.usage.input_tokens", used.input_);
  count("gen_ai.usage.output_tokens", used.output_);
  count("gen_ai.usage.cache_read.input_tokens", used.cache_read_);
  count("gen_ai.usage.cache_creation.input_tokens", used.cache_write_);
  if (used.cost_) {
    out.push_back(otel::attribute{.key_ = "cost_usd", .value_ = *used.cost_});
  }
  if (!used.billing_.empty()) {
    out.push_back(text("billing", used.billing_));
  }
  count("num_turns", used.turns_);
  if (!used.implementation_.empty()) {
    out.push_back(text("implementation", used.implementation_));
  }
  if (!used.session_.empty()) {
    out.push_back(text("vendor_session_id", used.session_));
  }
  if (!used.stop_reason_.empty()) {
    out.push_back(text("stop_reason", used.stop_reason_));
  }
  return out;
}

/// The same facts as log fields, as strings and integers; @p keep holds the strings the fields view.
auto usage_fields(model_usage const& used, std::vector<std::string>& keep) -> std::vector<log::field> {
  keep.reserve(16);
  auto       out   = std::vector<log::field>{};
  auto const count = [&](std::string_view key, std::optional<double> const& value) {
    if (value) {
      out.emplace_back(key, static_cast<std::int64_t>(*value));
    }
  };
  count("gen_ai.usage.input_tokens", used.input_);
  count("gen_ai.usage.output_tokens", used.output_);
  count("gen_ai.usage.cache_read.input_tokens", used.cache_read_);
  count("gen_ai.usage.cache_creation.input_tokens", used.cache_write_);
  if (used.cost_) {
    keep.push_back(std::format("{:.6f}", *used.cost_));
    out.emplace_back("cost_usd", keep.back());
  }
  if (!used.billing_.empty()) {
    out.emplace_back("billing", used.billing_);
  }
  count("num_turns", used.turns_);
  if (!used.implementation_.empty()) {
    out.emplace_back("implementation", used.implementation_);
  }
  if (!used.session_.empty()) {
    out.emplace_back("vendor_session_id", used.session_);
  }
  return out;
}

/// One refusal an agent call's result reports: the tool, and the layer that refused it where that is known. Claude Code
/// refuses through its permission rules, which carry the grant's command prefixes and read directories; Codex declines a
/// command its permission profile does not allow, which is its sandbox. A command the operating system's sandbox stopped
/// inside an allowed call is a failed command, not a refusal, and is not counted.
struct refusal {
  std::string      tool_;
  std::string_view layer_;
};

/// A command of an agent call that the vendor reports as failed. Its text is never read, only its place and its exit code.
struct failed_command {
  std::int64_t                index_{};
  std::optional<std::int64_t> exit_code_{};
};

/// The layers that may be named for a failed command. The host reads the vendor's result and not the operating system's, so
/// it cannot tell which layer stopped a command, and the only word is `unknown`.
constexpr auto command_layers = std::array<std::string_view, 1>{"unknown"};

/// The layer of a failed command as a label: one of `command_layers`, else `other`.
auto command_layer(std::string_view layer) -> std::string {
  return std::ranges::find(command_layers, layer) != command_layers.end() ? std::string{layer} : std::string{"other"};
}

/// The refusals an agent call's result reports, in order, and how many tool uses it lists other than Bash plus its
/// commands. A tool's name and a command's status are read; targets and command texts never are.
struct tool_counts {
  std::vector<refusal> denied_;
  std::int64_t         uses_{};
  /// The commands the vendor reports as failed, by their place in the call's `commands`: no refusal, and the layer that
  /// stopped one, if any did, is not known to the host.
  std::vector<failed_command> failed_;
};

auto tools_of(json::value result, std::string_view vendor) -> tool_counts {
  auto out = tool_counts{};
  if (auto denials = result.at_key("permission_denials").and_then([](json::value v) { return v.get_array(); })) {
    for (auto const denial : *denials) {
      out.denied_.push_back(refusal{text_at(denial, "tool_name").value_or("unknown"), "permission_rule"});
    }
  }
  // A denied command is in `commands` and not in `permission_denials`: it does not end the call.
  if (auto commands = result.at_key("commands").and_then([](json::value v) { return v.get_array(); })) {
    auto index = std::int64_t{0};
    for (auto const command : *commands) {
      if (text_at(command, "status") == std::optional<std::string>{"denied"}) {
        out.denied_.push_back(vendor == "codex" ? refusal{"command", "sandbox"} : refusal{"Bash", "permission_rule"});
      } else if (text_at(command, "status") == std::optional<std::string>{"failed"}) {
        auto code = std::optional<std::int64_t>{};
        if (auto exit = command.at_key("exit_code")) {
          if (auto number = exit->get<std::int64_t>()) {
            code = *number;
          }
        }
        out.failed_.push_back({index, code});
      }
      ++index;
    }
  }
  for (auto const key : {"tools", "commands"}) {
    if (auto list = result.at_key(key).and_then([](json::value v) { return v.get_array(); })) {
      out.uses_ += static_cast<std::int64_t>(list->size());
    }
  }
  return out;
}

/// What the capability inside `observe` tells it about one call, by the call's attempt and position: it launched its
/// process, the call was answered from an earlier run, or it ran live in a resumed run for a reason.
struct call_mark {
  bool                  launched_{};
  bool                  reused_{};
  std::string           source_run_;
  std::string           miss_;
  std::function<void()> on_launch_;
  /// How the host billed the call and what it cost, when the capability tells (a Codex call's receipt carries neither).
  std::string           billing_;
  std::optional<double> cost_;
  /// The sandbox the call ran under, when the capability tells.
  std::optional<sandbox_note> sandbox_;
  /// What a take came to, when the capability tells.
  std::optional<take_note> take_;
};

std::mutex                       marks_mutex;
std::map<std::string, call_mark> marks;

auto mark_key(cap::capability_context const& context) -> std::string {
  return std::format("{}/{}", context.attempt_id_.empty() ? context.run_id_ : context.attempt_id_, context.position_);
}

/// Runs @p change on the mark of @p context's call, when `observe` made one.
void with_mark(cap::capability_context const& context, std::function<void(call_mark&)> const& change) {
  auto const lock  = std::scoped_lock{marks_mutex};
  auto const found = marks.find(mark_key(context));
  if (found != marks.end()) {
    change(found->second);
  }
}

/// How a `process.exec` command ended: its exit status, or the signal that ended it, and whether it
/// timed out. Its argv and output are never read.
struct command_end {
  std::optional<std::int64_t> exit_status_;
  std::optional<std::int64_t> signal_;
  bool                        timed_out_{};

  [[nodiscard]] auto passed() const -> bool {
    return exit_status_ == 0 && !timed_out_;
  }
  /// Why a failed command failed, for the counter: `timeout`, `signal` or `exit`.
  [[nodiscard]] auto reason() const -> std::string {
    return timed_out_ ? "timeout" : (signal_ ? "signal" : "exit");
  }
};

auto end_of(json::value result) -> command_end {
  auto const whole = [&](std::string_view key) -> std::optional<std::int64_t> {
    auto found = result.at_key(key).and_then([](json::value v) { return v.get<std::int64_t>(); });
    return found ? std::optional{*found} : std::nullopt;
  };
  auto const timed_out = result.at_key("timed_out").and_then([](json::value v) { return v.get<bool>(); });
  return command_end{.exit_status_ = whole("exit_status"), .signal_ = whole("signal"), .timed_out_ = timed_out.value_or(false)};
}

/// How an agent's process ended, from its receipt: its status (an exit code, or 128 + N when signal N ended it), the
/// signal, and who ended it. `host_stop`, `host_deadline` and `host_output_limit` are this host's SIGKILL on a stop
/// request (the run was cancelled, or the process running the attempt was stopping), on the call's deadline and on its
/// stdout bound; `signal` is a signal from outside the host; `exit` is the vendor's own exit; `unknown` is no status.
struct agent_end {
  std::optional<std::int64_t> exit_code_;
  std::optional<std::int64_t> signal_;
  std::string_view            ended_by_{"unknown"};
};

auto agent_end_of(json::value receipt, std::string_view outcome) -> agent_end {
  auto       end  = agent_end{};
  auto const code = receipt.at_key("exit_code").and_then([](json::value v) { return v.get<std::int64_t>(); });
  if (code) {
    end.exit_code_ = *code;
  }
  if (outcome == "cancelled") {
    end.ended_by_ = "host_stop";
  } else if (outcome == "timed_out") {
    end.ended_by_ = "host_deadline";
  } else if (outcome == "output_limit") {
    end.ended_by_ = "host_output_limit";
  } else if (end.exit_code_) {
    end.ended_by_ = *end.exit_code_ > 128 ? "signal" : "exit";
  }
  if (end.exit_code_ && *end.exit_code_ > 128 && end.ended_by_ != "exit") {
    end.signal_ = *end.exit_code_ - 128;
  }
  return end;
}

/// The outcome label of a `git.publish` call: how it ended, from the closed set of the capability's results and refusal codes.
auto publish_outcome_label(std::string_view outcome) -> std::string {
  return closed(outcome, {"ok",
                          "opened",
                          "adopted",
                          "recorded",
                          "invalid_grant",
                          "invalid_input",
                          "branch_invalid",
                          "branch_not_prefixed",
                          "branch_is_base",
                          "title_invalid",
                          "body_too_large",
                          "text_invalid",
                          "mention_in_text",
                          "too_many_commits",
                          "too_many_paths",
                          "path_not_listable",
                          "path_dropped",
                          "head_missing",
                          "no_commits",
                          "base_unreadable",
                          "url_rewritten",
                          "repository_unreadable",
                          "publication_not_shown",
                          "not_approved",
                          "publication_mismatch",
                          "remote_branch_diverged",
                          "pull_request_exists",
                          "push_rejected",
                          "push_failed",
                          "git_unauthenticated",
                          "gh_unauthenticated",
                          "gh_failed",
                          "store_unavailable",
                          "store_mismatch",
                          "store_conflict",
                          "publish_admission_refused"});
}

/// A capability with its calls observed. Its descriptor is the wrapped capability's, so the engine records the same
/// contract and the same implementation.
class observed_capability final : public centurion::capability::forwarding {
public:
  explicit observed_capability(std::shared_ptr<centurion::capability::declared_capability> inner) : forwarding(std::move(inner)) {
  }

  /// The capability this one observes.
  [[nodiscard]] auto wrapped() const -> std::shared_ptr<centurion::capability::declared_capability> const& {
    return inner();
  }

  auto call(cap::capability_context context, json::value input, json::value limits)
      -> engine::async::task<cap::call_outcome> override {
    auto const name     = std::string{inner()->descriptor().name_};
    auto const kind     = kind_of(name);
    auto const run_id   = context.run_id_;
    auto const root_id  = context.root_run_id_.empty() ? context.run_id_ : context.root_run_id_;
    auto const attempt  = context.attempt_id_;
    auto const position = context.position_;
    // The run's trace, and a span of its own under the run's span: the attempt's span closes only when its result
    // commits, so a call cannot name it yet. The id is fixed by the attempt and the call's position.
    auto const trace_id = otel::trace_id_of(root_id);
    auto const span_id  = otel::span_id_of(attempt.empty() ? run_id : attempt, context.position_ + 1);
    auto const in_span  = log::trace_context{.trace_id_ = trace_id, .span_id_ = span_id};
    auto const is_model = kind == call_kind::agent || kind == call_kind::turn;
    // Which of `git.publish`'s two operations the call is, from a closed set; the input's title, body and branch are never read.
    auto const publish_step =
        kind == call_kind::publish ? closed(text_at(input, "operation").value_or(""), {"prepare", "publish"}) : std::string{};
    auto const vendor_in = is_model ? text_at(input, "vendor").value_or("claude") : std::string{};
    auto const model_in  = is_model ? text_at(input, "model").value_or("") : std::string{};
    // The activity that makes the call. A check is a process.exec call of centurion.check@1.
    auto const activity_type = context.activity_type_;
    auto const granted_by    = context.granted_by_.name_;
    auto const is_check      = kind == call_kind::exec && activity_type.starts_with(check_activity);

    // An agent call's start is logged when its process is about to launch, and only then: a call refused or cancelled before
    // that, or answered from an earlier run, launches nothing and is not logged as if it did.
    auto const key = mark_key(context);
    {
      auto mark = call_mark{};
      if (kind == call_kind::agent) {
        mark.on_launch_ = [=] {
          agent_log.in(in_span).info("agent run started",
                                     {{"run_id", run_id}, {"attempt_id", attempt}, {"vendor", vendor_in}, {"model", model_in}});
        };
      } else if (kind == call_kind::turn) {
        mark.on_launch_ = [=] {
          model_log.in(in_span).info("model turn started",
                                     {{"run_id", run_id}, {"attempt_id", attempt}, {"vendor", vendor_in}, {"model", model_in}});
        };
      }
      auto const lock = std::scoped_lock{marks_mutex};
      marks.insert_or_assign(key, std::move(mark));
    }
    if (kind == call_kind::session) {
      session_log.in(in_span).info("session started", {{"run_id", run_id}, {"attempt_id", attempt}});
    }

    auto const started_at = std::chrono::system_clock::now();
    auto const started    = std::chrono::steady_clock::now();
    auto       outcome    = co_await inner()->call(std::move(context), input, limits);
    auto const ended_at   = std::chrono::system_clock::now();
    auto const elapsed    = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    auto       mark       = call_mark{};
    {
      auto const lock  = std::scoped_lock{marks_mutex};
      auto const found = marks.find(key);
      if (found != marks.end()) {
        mark = std::move(found->second);
        marks.erase(found);
      }
    }
    auto const answered = mark.reused_ && outcome.has_value();

    auto result = settled{};
    if (outcome) {
      result.outcome_ = text_at(outcome->value_.root(), "outcome").value_or("ok");
    } else {
      result.failed_  = true;
      result.outcome_ = outcome.error().code_;
    }
    auto vendor = vendor_in;
    auto model  = model_in;
    if (kind == call_kind::agent && outcome) {
      vendor = text_at(outcome->value_.root(), "vendor").value_or(vendor);
      model  = text_at(outcome->value_.root(), "model").value_or(model);
    }
    // What the call used and cost: from the receipt or the turn's result, with the billing and the cost the capability
    // told when the result carries none (Codex).
    auto used = model_usage{.vendor_ = vendor, .model_ = model};
    if (is_model && outcome && !answered) {
      used = usage_of(kind, outcome->value_.root(), vendor, model);
      if (!mark.billing_.empty()) {
        used.billing_ = mark.billing_;
        used.cost_    = mark.cost_;
      }
      if (used.billing_.empty() && (used.cost_ || used.any_tokens())) {
        used.billing_ = used.vendor_ == "codex" ? "codex_unpriced" : "cli_reported";
      }
      vendor = used.vendor_;
      model  = used.model_;
    }

    auto const live     = kind == call_kind::agent && outcome && !answered;
    auto const tools    = live ? tools_of(outcome->value_.root(), vendor) : tool_counts{};
    auto const end      = live ? agent_end_of(outcome->value_.root(), result.outcome_) : agent_end{};
    auto const host_pid = static_cast<std::int64_t>(::getpid());
    auto const ended    = kind == call_kind::exec && outcome ? std::optional{end_of(outcome->value_.root())} : std::nullopt;
    switch (kind) {
    case call_kind::agent:
      if (answered) {
        // The result is the earlier call's record: its usage, cost, refusals and exit are not this call's.
        agent_log.in(in_span).info("agent call reused", {{"run_id", run_id},
                                                         {"attempt_id", attempt},
                                                         {"vendor", vendor},
                                                         {"model", model},
                                                         {"outcome", result.outcome_},
                                                         {"source_run_id", mark.source_run_}});
        break;
      }
      for (auto const& refused : tools.denied_) {
        agent_log.in(in_span).warn("agent tool denied", {{"run_id", run_id},
                                                         {"attempt_id", attempt},
                                                         {"vendor", vendor},
                                                         {"tool", refused.tool_},
                                                         {"layer", refused.layer_}});
      }
      {
        auto const sandbox =
            mark.sandbox_ ? closed(mark.sandbox_->sandbox_, {"claude_sandbox", "codex_profile", "none"}) : std::string{"none"};
        // The fields hold views: the words they name must outlive the records.
        auto const layer = command_layer("unknown");
        for (auto const& failed : tools.failed_) {
          auto fields =
              std::vector<log::field>{{"run_id", run_id}, {"attempt_id", attempt}, {"vendor", vendor}, {"index", failed.index_}};
          if (failed.exit_code_) {
            fields.emplace_back("exit_code", *failed.exit_code_);
          }
          fields.emplace_back("sandbox", sandbox);
          fields.emplace_back("layer", layer);
          log::emit(log::level::info, agent_log.component(), "agent command failed", fields, in_span);
        }
      }
      if (result.failed_) {
        agent_log.in(in_span).error("agent run failed", {{"run_id", run_id},
                                                         {"attempt_id", attempt},
                                                         {"vendor", vendor},
                                                         {"model", model},
                                                         {"code", result.outcome_},
                                                         {"error_code", result.outcome_}});
      } else {
        // How the process ended and which process ran it: a call stopped by the host names the host's pid, so a call
        // that another process's runtime claimed and stopped can be told apart.
        auto const uses    = std::to_string(tools.uses_);
        auto const denials = std::to_string(tools.denied_.size());
        auto       fields  = std::vector<log::field>{{"run_id", run_id},       {"attempt_id", attempt},      {"vendor", vendor},
                                                     {"model", model},         {"outcome", result.outcome_}, {"tool_uses", uses},
                                                     {"tool_denials", denials}};
        if (end.exit_code_) {
          fields.emplace_back("exit_code", *end.exit_code_);
        }
        if (end.exit_code_ && end.signal_) {
          fields.emplace_back("signal", *end.signal_);
        }
        fields.emplace_back("ended_by", end.ended_by_);
        fields.emplace_back("host_pid", host_pid);
        if (!mark.miss_.empty()) {
          fields.emplace_back("resume_miss", mark.miss_);
        }
        auto keep = std::vector<std::string>{};
        for (auto const& each : usage_fields(used, keep)) {
          fields.push_back(each);
        }
        log::emit(log::level::info, agent_log.component(), "agent run exited", fields, in_span);
      }
      break;
    case call_kind::turn:
      if (result.failed_) {
        model_log.in(in_span).error(
            "model turn failed",
            {{"run_id", run_id}, {"attempt_id", attempt}, {"vendor", vendor}, {"model", model}, {"error_code", result.outcome_}});
      } else {
        auto keep   = std::vector<std::string>{};
        auto fields = std::vector<log::field>{
            {"run_id", run_id}, {"attempt_id", attempt}, {"vendor", vendor}, {"model", model}, {"outcome", result.outcome_}};
        if (!used.stop_reason_.empty()) {
          fields.emplace_back("stop_reason", used.stop_reason_);
        }
        for (auto const& each : usage_fields(used, keep)) {
          fields.push_back(each);
        }
        fields.emplace_back("latency_ms", static_cast<std::int64_t>(elapsed));
        log::emit(log::level::info, model_log.component(), "model turn exited", fields, in_span);
      }
      break;
    case call_kind::session:
      if (result.failed_) {
        session_log.in(in_span).error("session failed", {{"run_id", run_id}, {"attempt_id", attempt}, {"code", result.outcome_}});
      } else {
        session_log.in(in_span).info("session exited",
                                     {{"run_id", run_id}, {"attempt_id", attempt}, {"outcome", result.outcome_}});
      }
      break;
    case call_kind::snapshot:
      if (result.failed_) {
        workspace_log.in(in_span).warn("workspace snapshot failed",
                                       {{"run_id", run_id}, {"attempt_id", attempt}, {"code", result.outcome_}});
      } else {
        workspace_log.in(in_span).info("workspace snapshot recorded", {{"run_id", run_id}, {"attempt_id", attempt}});
      }
      break;
    case call_kind::take:
      if (mark.take_ && mark.take_->conflicted_) {
        workspace_log.in(in_span).warn("kept work conflict", {{"run_id", run_id},
                                                              {"attempt_id", attempt},
                                                              {"kept_activity_id", mark.take_->kept_activity_id_},
                                                              {"conflicts", static_cast<std::int64_t>(mark.take_->conflicts_)}});
      } else if (mark.take_ && !result.failed_) {
        workspace_log.in(in_span).info("kept work taken", {{"run_id", run_id},
                                                           {"attempt_id", attempt},
                                                           {"kept_activity_id", mark.take_->kept_activity_id_},
                                                           {"outcome", result.outcome_},
                                                           {"files", static_cast<std::int64_t>(mark.take_->files_)}});
      }
      break;
    case call_kind::exec:
      // Only a failure is logged: a check's own git calls exit 0 or make the activity raise, and a passing check's span
      // says how it ended.
      if (ended && is_check && !ended->passed()) {
        auto const logger = check_log.in(in_span);
        if (ended->exit_status_) {
          logger.warn("check failed", {{"run_id", run_id},
                                       {"attempt_id", attempt},
                                       {"position", position},
                                       {"exit_status", *ended->exit_status_},
                                       {"timed_out", ended->timed_out_}});
        } else if (ended->signal_) {
          logger.warn("check failed", {{"run_id", run_id},
                                       {"attempt_id", attempt},
                                       {"position", position},
                                       {"signal", *ended->signal_},
                                       {"timed_out", ended->timed_out_}});
        } else {
          logger.warn("check failed",
                      {{"run_id", run_id}, {"attempt_id", attempt}, {"position", position}, {"timed_out", ended->timed_out_}});
        }
      }
      break;
    case call_kind::publish:
      if (result.failed_) {
        publish_log.in(in_span).warn("publish refused", {{"run_id", run_id},
                                                         {"attempt_id", attempt},
                                                         {"step", publish_step},
                                                         {"code", publish_outcome_label(result.outcome_)}});
      }
      break;
    case call_kind::other:
      break;
    }

    if (otel::installed()) {
      auto attributes = otel::attributes{text("capability", name), text("outcome", result.outcome_), text("run_id", run_id),
                                         text("attempt_id", attempt),
                                         otel::attribute{.key_ = "position", .value_ = static_cast<std::int64_t>(position)}};
      if (result.failed_) {
        attributes.push_back(text("error_code", result.outcome_));
      }
      if (is_model) {
        attributes.push_back(text("vendor", vendor));
        attributes.push_back(text("model", model));
        for (auto& each : usage_attributes(used)) {
          attributes.push_back(std::move(each));
        }
      }
      if (kind == call_kind::agent) {
        if (live && mark.sandbox_) {
          attributes.push_back(text("sandbox", mark.sandbox_->sandbox_));
          attributes.push_back(otel::attribute{.key_ = "network", .value_ = mark.sandbox_->network_});
          attributes.push_back(
              otel::attribute{.key_ = "read_dirs", .value_ = static_cast<std::int64_t>(mark.sandbox_->read_dirs_)});
          attributes.push_back(
              otel::attribute{.key_ = "deny_read", .value_ = static_cast<std::int64_t>(mark.sandbox_->deny_read_)});
          attributes.push_back(text("grant", granted_by));
        }
        if (live) {
          if (end.exit_code_) {
            attributes.push_back(otel::attribute{.key_ = "exit_code", .value_ = *end.exit_code_});
          }
          if (end.signal_) {
            attributes.push_back(otel::attribute{.key_ = "signal", .value_ = *end.signal_});
          }
          attributes.push_back(text("ended_by", std::string{end.ended_by_}));
          attributes.push_back(otel::attribute{.key_ = "host_pid", .value_ = host_pid});
          if (!tools.failed_.empty()) {
            attributes.push_back(
                otel::attribute{.key_ = "commands_failed", .value_ = static_cast<std::int64_t>(tools.failed_.size())});
          }
        }
      }
      // In a resumed run: whether the call was answered from the earlier run, and if it ran live, why.
      if (answered) {
        attributes.push_back(otel::attribute{.key_ = "reused", .value_ = true});
        attributes.push_back(text("reuse_source_run", mark.source_run_));
      } else if (!mark.miss_.empty()) {
        attributes.push_back(otel::attribute{.key_ = "reused", .value_ = false});
        attributes.push_back(text("resume_miss", mark.miss_));
      }
      if (ended) {
        if (ended->exit_status_) {
          attributes.push_back(otel::attribute{.key_ = "exit_status", .value_ = *ended->exit_status_});
        }
        if (ended->signal_) {
          attributes.push_back(otel::attribute{.key_ = "signal", .value_ = *ended->signal_});
        }
        attributes.push_back(otel::attribute{.key_ = "timed_out", .value_ = ended->timed_out_});
      }
      if (kind == call_kind::snapshot && outcome) {
        // How big the snapshot is: the files it lists and the bytes of its diff, never either.
        auto const root = outcome->value_.root();
        if (auto files = root.at_key("files").and_then([](json::value v) { return v.get_array(); })) {
          attributes.push_back(otel::attribute{.key_ = "files_changed", .value_ = static_cast<std::int64_t>(files->size())});
        }
        if (auto diff = root.at_key("diff").and_then([](json::value v) { return v.get<std::string_view>(); })) {
          attributes.push_back(otel::attribute{.key_ = "bytes_changed", .value_ = static_cast<std::int64_t>(diff->size())});
        }
      }
      if (kind == call_kind::take && mark.take_) {
        // Ids and counts only: never a path, a diff or a conflict's message.
        attributes.push_back(text("kept_activity_id", mark.take_->kept_activity_id_));
        if (!mark.take_->state_commit_.empty()) {
          attributes.push_back(text("state_commit", mark.take_->state_commit_));
          attributes.push_back(text("kept_commit", mark.take_->kept_commit_));
          attributes.push_back(otel::attribute{.key_ = "files", .value_ = static_cast<std::int64_t>(mark.take_->files_)});
        }
        if (mark.take_->conflicted_) {
          attributes.push_back(otel::attribute{.key_ = "conflicts", .value_ = static_cast<std::int64_t>(mark.take_->conflicts_)});
        }
      }
      if (kind == call_kind::publish) {
        // Ids and a count only: never a title, a body, an address, a branch or a path.
        attributes.push_back(text("operation", publish_step));
        if (outcome) {
          if (auto id = text_at(outcome->value_.root(), "publication_id")) {
            attributes.push_back(text("publication_id", *id));
          }
          if (auto number =
                  outcome->value_.root().at_key("pr_number").and_then([](json::value v) { return v.get<std::int64_t>(); })) {
            attributes.push_back(otel::attribute{.key_ = "pr_number", .value_ = *number});
          }
        }
      }
      if (!activity_type.empty()) {
        attributes.push_back(text("activity_type", activity_type));
      }
      otel::emit(otel::span{.trace_id_       = trace_id,
                            .span_id_        = span_id,
                            .parent_span_id_ = otel::span_id_of(attempt.empty() ? run_id : attempt, 0),
                            .name_ = kind == call_kind::publish ? std::string{"centurion.publish"} : std::string{capability_span},
                            .kind_ = otel::span_kind::internal,
                            .start_      = started_at,
                            .end_        = ended_at,
                            .status_     = result.failed_ ? otel::span_status::error : otel::span_status::unset,
                            .attributes_ = std::move(attributes),
                            .links_      = {}});
      for (auto const& refused : tools.denied_) {
        otel::emit(metric("centurion.agent.tool_denials", "{denial}", otel::instrument::counter, 1,
                          {text("vendor", vendor_label(vendor)), text("tool", tool_label(refused.tool_)),
                           text("layer", std::string{refused.layer_})}));
      }
      for (auto const& failed : tools.failed_) {
        static_cast<void>(failed);
        otel::emit(
            metric("centurion.agent.command_failures", "{failure}", otel::instrument::counter, 1,
                   {text("vendor", vendor_label(vendor)),
                    text("sandbox", mark.sandbox_ ? closed(mark.sandbox_->sandbox_, {"claude_sandbox", "codex_profile", "none"})
                                                  : std::string{"none"})}));
      }
      if (ended && !ended->passed()) {
        otel::emit(metric("centurion.exec.failures", "{failure}", otel::instrument::counter, 1,
                          {text("activity_type", activity_type.empty() ? std::string{"unknown"}
                                                                       : otel::bounded_label("centurion.exec.failures",
                                                                                             "activity_type", activity_type)),
                           text("reason", ended->reason())}));
      }
      if (ended && is_check && !ended->passed()) {
        otel::emit(
            metric("centurion.check.failures", "{failure}", otel::instrument::counter, 1, {text("reason", ended->reason())}));
      }
      if (live && mark.sandbox_) {
        otel::emit(metric("centurion.sandbox.calls", "{call}", otel::instrument::counter, 1,
                          {text("vendor", vendor_label(vendor)), text("sandbox", mark.sandbox_->sandbox_)}));
      }
      if (kind == call_kind::agent && answered) {
        // Counted apart: the earlier call spent the tokens and the money, and this one took no time.
        otel::emit(metric("centurion.agent.calls_reused", "{call}", otel::instrument::counter, 1,
                          {text("vendor", vendor_label(vendor)), text("model", model_label(model))}));
      } else if (is_model) {
        model_metrics(kind, used, result.outcome_, elapsed);
      } else if (kind == call_kind::session) {
        otel::emit(
            metric("centurion.session.duration", "ms", otel::instrument::histogram, elapsed, {text("outcome", result.outcome_)}));
      } else if (kind == call_kind::take) {
        otel::emit(metric(
            "centurion.workspace.takes", "{take}", otel::instrument::counter, 1,
            {text("outcome", mark.take_ && mark.take_->conflicted_
                                 ? std::string{"conflict"}
                                 : closed(result.outcome_, {"taken", "unchanged", "take_nothing_kept", "take_worktree_busy",
                                                            "take_worktree_changed", "take_failed"}))}));
      } else if (kind == call_kind::snapshot) {
        otel::emit(metric("centurion.snapshot.duration", "ms", otel::instrument::histogram, elapsed,
                          {text("outcome", result.outcome_)}));
      } else if (kind == call_kind::publish) {
        otel::emit(metric("centurion.publish.outcomes", "{call}", otel::instrument::counter, 1,
                          {text("step", publish_step), text("outcome", publish_outcome_label(result.outcome_))}));
      }
    }
    co_return outcome;
  }
};

} // namespace

namespace {

/// The pipeline `flush` sends, set by the installation that holds it.
std::mutex                                 flushable_mutex;
std::weak_ptr<engine::telemetry::pipeline> flushable;

} // namespace

host_telemetry::host_telemetry(std::shared_ptr<engine::telemetry::pipeline> pipeline, bool sink) noexcept
    : _pipeline(std::move(pipeline)), _sink(sink) {
  std::scoped_lock const lock{flushable_mutex};
  flushable = _pipeline;
}

host_telemetry::~host_telemetry() {
  if (_sink) {
    log::set_sink({});
  }
  if (_pipeline) {
    otel::install({});
    {
      std::scoped_lock const lock{flushable_mutex};
      flushable.reset();
    }
    _pipeline->shutdown();
  }
}

auto flush(std::chrono::milliseconds timeout) -> bool {
  auto const active = [] {
    std::scoped_lock const lock{flushable_mutex};
    return flushable.lock();
  }();
  return !active || active->flush(timeout);
}

host_telemetry::host_telemetry(host_telemetry&& other) noexcept
    : _pipeline(std::exchange(other._pipeline, {})), _sink(std::exchange(other._sink, false)) {
}

auto host_telemetry::operator=(host_telemetry&& other) noexcept -> host_telemetry& {
  if (this != &other) {
    std::swap(_pipeline, other._pipeline);
    std::swap(_sink, other._sink);
  }
  return *this;
}

auto host_telemetry::exporting() const noexcept -> bool {
  return _pipeline != nullptr;
}

auto stderr_sink(stderr_logs logs, engine::log::sink base) -> engine::log::sink {
  if (logs == stderr_logs::all) {
    return base;
  }
  return [base = std::move(base)](log::record const& entry) {
    if (entry.component_.starts_with("centurion.") && entry.level_ < log::level::warn) {
      return;
    }
    base(entry);
  };
}

auto install(engine::telemetry::environment const& lookup, std::string_view service, stderr_logs logs,
             engine::telemetry::diagnostic report) -> host_telemetry {
  auto pipeline = otel::install_from(lookup, service, std::move(report));
  if (pipeline) {
    log::set_sink(otel::log_sink(stderr_sink(logs)));
    return host_telemetry{std::move(pipeline), true};
  }
  if (logs != stderr_logs::all) {
    log::set_sink(stderr_sink(logs));
    return host_telemetry{{}, true};
  }
  return host_telemetry{};
}

auto observe(std::shared_ptr<capability::declared_capability> inner) -> std::shared_ptr<capability::declared_capability> {
  if (!inner || std::dynamic_pointer_cast<observed_capability>(inner)) {
    return inner;
  }
  return std::make_shared<observed_capability>(std::move(inner));
}

auto unwrap(std::shared_ptr<engine::capability::capability> wrapped) -> std::shared_ptr<engine::capability::capability> {
  if (auto const observed = std::dynamic_pointer_cast<observed_capability>(wrapped)) {
    return observed->wrapped();
  }
  return wrapped;
}

auto observe_all(std::vector<std::shared_ptr<engine::capability::capability>>& capabilities) -> std::expected<void, std::string> {
  // A capability that declares no admission is refused before any is wrapped, so a refusal leaves the list as it was.
  auto declared = std::vector<std::shared_ptr<capability::declared_capability>>{};
  for (auto const& each : capabilities) {
    auto const found = capability::require_declared(each);
    if (!found) {
      return std::unexpected(found.error());
    }
    declared.push_back(*found);
  }
  for (auto index = std::size_t{0}; index < capabilities.size(); ++index) {
    capabilities[index] = observe(std::move(declared[index]));
  }
  return {};
}

auto trace_of(engine::capability::capability_context const& context) -> engine::log::trace_context {
  auto const root = context.root_run_id_.empty() ? context.run_id_ : context.root_run_id_;
  return log::trace_context{
      .trace_id_ = otel::trace_id_of(root),
      .span_id_  = otel::span_id_of(context.attempt_id_.empty() ? context.run_id_ : context.attempt_id_, context.position_ + 1)};
}

void launching(engine::capability::capability_context const& context) {
  auto started = std::function<void()>{};
  with_mark(context, [&started](call_mark& mark) {
    if (!mark.launched_) {
      mark.launched_ = true;
      started        = std::move(mark.on_launch_);
    }
  });
  if (started) {
    started();
  }
}

void reused(engine::capability::capability_context const& context, std::string_view source_run) {
  with_mark(context, [source_run](call_mark& mark) {
    mark.reused_     = true;
    mark.source_run_ = std::string{source_run};
  });
}

void missed(engine::capability::capability_context const& context, std::string_view reason) {
  with_mark(context, [reason](call_mark& mark) { mark.miss_ = std::string{reason}; });
}

void billed(engine::capability::capability_context const& context, std::string_view billing, std::optional<double> cost_usd) {
  with_mark(context, [&](call_mark& mark) {
    mark.billing_ = std::string{billing};
    mark.cost_    = cost_usd;
  });
}

auto agent_sandbox(std::string_view vendor, bool commands_granted, std::size_t read_dirs, std::size_t deny_read) -> sandbox_note {
  return {.sandbox_   = vendor == "codex" ? "codex_profile" : (commands_granted ? "claude_sandbox" : "none"),
          .network_   = false,
          .read_dirs_ = read_dirs,
          .deny_read_ = deny_read};
}

void took(engine::capability::capability_context const& context, take_note note) {
  with_mark(context, [&](call_mark& mark) { mark.take_ = std::move(note); });
}

void sandboxed(engine::capability::capability_context const& context, sandbox_note note) {
  with_mark(context, [&](call_mark& mark) { mark.sandbox_ = std::move(note); });
}

void admission_refused(engine::capability::capability_context const& context, admission_refusal const& refused) {
  // The vendor comes from the call's input, so the log names it from the closed sets as the metric does.
  auto const vendor  = vendor_label(refused.vendor_);
  auto const refusal = closed(refused.refusal_, {"vendor", "model", "effort", "tools", "budget", "deadline", "commands",
                                                 "run_tokens", "isolated_worktrees", "read_dirs"});
  auto       fields  = std::vector<log::field>{{"run_id", context.run_id_},
                                               {"attempt_id", context.attempt_id_},
                                               {"vendor", vendor},
                                               {"refusal", refusal},
                                               {"error_code", refused.error_code_}};
  if (refused.run_tokens_used_) {
    fields.emplace_back("run_tokens_used", *refused.run_tokens_used_);
  }
  if (refused.run_tokens_limit_) {
    fields.emplace_back("run_tokens_limit", *refused.run_tokens_limit_);
  }
  log::emit(log::level::warn, agent_log.component(), "agent admission refused", fields, trace_of(context));
  if (otel::installed()) {
    otel::emit(metric("centurion.agent.admission_refusals", "{refusal}", otel::instrument::counter, 1,
                      {text("vendor", vendor), text("refusal", refusal)}));
  }
}

void worktree(std::string_view action) {
  if (otel::installed()) {
    otel::emit(metric("centurion.worktrees", "{worktree}", otel::instrument::counter, 1,
                      {text("action", closed(action, {"created", "removed", "kept"}))}));
  }
}

void call_processes_ended(engine::capability::capability_context const& context, processes_end const& end) {
  auto const found = static_cast<std::int64_t>(end.found_);
  auto const left  = static_cast<std::int64_t>(end.left_.size());
  auto const ended = found > left ? found - left : std::int64_t{0};
  auto       pids  = std::string{};
  for (auto const pid : end.left_) {
    pids += (pids.empty() ? "" : ",") + std::to_string(pid);
  }
  auto           counts = std::array<std::int64_t, 4>{};
  constexpr auto ways   = std::to_array<std::string_view>({"group", "session", "responsible", "descendant"});
  for (auto const& way : end.found_by_) {
    if (auto const at = std::ranges::find(ways, way); at != ways.end()) {
      ++counts[static_cast<std::size_t>(at - ways.begin())];
    }
  }
  auto by = std::string{};
  for (auto index = std::size_t{0}; index < ways.size(); ++index) {
    by += (by.empty() ? "" : ",") + std::string{ways[index]} + ":" + std::to_string(counts[index]);
  }
  auto const lost_anchor = end.anchor_ == "lost" || end.anchor_ == "unread" || end.anchor_ == "failed";
#if defined(__APPLE__)
  auto const without_anchor = end.mark_ == "descendant";
#else
  auto const without_anchor = false;
#endif
  // The first 32 of each list, in the order they were found or seen; the rest are counted. Every word is from a closed set.
  constexpr auto listed = std::size_t{32};
  auto           named  = std::string{};
  for (auto const& each : end.entries_ | std::views::take(listed)) {
    named += std::format("{}{}:{}:{}:{}", named.empty() ? "" : ",", each.pid_,
                         closed(each.found_by_, {"group", "session", "responsible", "descendant"}), each.start_ms_,
                         closed(each.end_, {"signalled", "gone_before_signal", "left"}));
  }
  auto gone = std::string{};
  for (auto const& each : end.gone_ | std::views::take(listed)) {
    gone += std::format("{}{}:{}:{}", gone.empty() ? "" : ",", each.pid_, closed(each.seen_by_, {"tracked", "polled"}),
                        each.start_ms_);
  }
  auto const omitted      = static_cast<std::int64_t>(end.entries_.size() > listed ? end.entries_.size() - listed : 0);
  auto const gone_omitted = static_cast<std::int64_t>(end.gone_.size() > listed ? end.gone_.size() - listed : 0);
  auto const gone_total   = static_cast<std::int64_t>(end.gone_.size());
  auto const observed     = closed(end.observed_, {"tracked", "polled", "none"});
  auto const fields       = std::vector<log::field>{log::field{"run_id", context.run_id_},
                                                    log::field{"attempt_id", context.attempt_id_},
                                                    log::field{"vendor", end.vendor_},
                                                    log::field{"found", found},
                                                    log::field{"ended", ended},
                                                    log::field{"left", left},
                                                    log::field{"left_pids", pids},
                                                    log::field{"found_by", by},
                                                    log::field{"mark", end.mark_},
                                                    log::field{"anchor", end.anchor_},
                                                    log::field{"fallback", end.fallback_},
                                                    log::field{"leftover_marker", end.leftover_marked_},
                                                    log::field{"unread_marker", end.unread_marked_},
                                                    log::field{"processes", named},
                                                    log::field{"processes_omitted", omitted},
                                                    log::field{"gone", gone},
                                                    log::field{"gone_omitted", gone_omitted},
                                                    log::field{"observed", observed},
                                                    log::field{"poll_ms", end.poll_ms_}};
  log::emit(left > 0 || end.unread_marked_ || lost_anchor || without_anchor ? log::level::warn : log::level::info,
            agent_log.component(), "agent call processes ended", fields, trace_of(context));
  if (otel::installed()) {
    for (auto const& [state, count] :
         {std::pair{"found", found}, std::pair{"ended", ended}, std::pair{"left", left}, std::pair{"gone", gone_total}}) {
      otel::emit(metric("centurion.agent.call_processes", "{process}", otel::instrument::counter, static_cast<double>(count),
                        {text("vendor", end.vendor_), text("state", state)}));
    }
    // The found ones again by how they were named, so that a dashboard can see which mark finds what.
    for (auto index = std::size_t{0}; index < ways.size(); ++index) {
      if (counts[index] > 0) {
        otel::emit(metric("centurion.agent.call_processes", "{process}", otel::instrument::counter,
                          static_cast<double>(counts[index]),
                          {text("vendor", end.vendor_), text("state", "found"), text("found_by", std::string{ways[index]})}));
      }
    }
  }
}

auto path_digest(std::string_view path) -> std::string {
  return engine::crypto::sha256_hex(path);
}

} // namespace centurion::capabilities::telemetry
