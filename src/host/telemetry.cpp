/// @file
/// @brief Implements Centurion's telemetry hosts and the capability wrapper.
module;

#include <unistd.h>

module centurion.host.telemetry;

import std;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.log;
import centurion.engine.telemetry;

namespace centurion::host::telemetry {

namespace {

namespace cap  = engine::capability;
namespace json = engine::json;
namespace log  = engine::log;
namespace otel = engine::telemetry;

constexpr log::logger agent_log{"centurion.agent"};
constexpr log::logger session_log{"centurion.session"};
constexpr log::logger workspace_log{"centurion.workspace"};
constexpr log::logger check_log{"centurion.check"};
/// The check activity's registered name, before its `@version`.
constexpr std::string_view check_activity = "centurion.check@";

/// What a capability's calls are, for the logs and metrics only some of them get.
enum class call_kind : std::uint8_t { agent, session, snapshot, exec, other };

auto kind_of(std::string_view name) -> call_kind {
  if (name == "agent.run") {
    return call_kind::agent;
  }
  if (name == "session.run") {
    return call_kind::session;
  }
  if (name == "workspace.changes") {
    return call_kind::snapshot;
  }
  if (name == "process.exec") {
    return call_kind::exec;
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

/// The model-usage metrics of an agent call's receipt, by vendor and model.
auto agent_metrics(json::value result, std::string const& vendor, std::string const& model, double milliseconds) -> void {
  auto const series = [&](std::optional<std::string> direction) {
    auto attributes = otel::attributes{text("vendor", vendor), text("model", model)};
    if (direction) {
      attributes.push_back(text("direction", *direction));
    }
    return attributes;
  };
  if (auto usage = result.at_key("usage"); usage && usage->type() == json::value_type::object) {
    for (auto const& [key, direction] :
         {std::pair{"input_tokens", "input"}, std::pair{"output_tokens", "output"}, std::pair{"cache_read_tokens", "cache_read"},
          std::pair{"cache_write_tokens", "cache_write"}}) {
      if (auto const count = number_at(*usage, key)) {
        otel::emit(metric("centurion.agent.tokens", "{token}", otel::instrument::counter, *count, series(direction)));
      }
    }
  }
  if (auto const cost = number_at(result, "cost_usd")) {
    otel::emit(metric("centurion.agent.cost", "USD", otel::instrument::counter, *cost, series(std::nullopt)));
  }
  otel::emit(metric("centurion.agent.duration", "ms", otel::instrument::histogram, milliseconds, series(std::nullopt)));
}

/// The tool names an agent call's result reports: each refused tool use's name, in order, and how
/// many tool uses it lists other than Bash plus its commands. Targets are never read.
struct tool_counts {
  std::vector<std::string> denied_;
  std::int64_t             uses_{};
};

auto tools_of(json::value result) -> tool_counts {
  auto out = tool_counts{};
  if (auto denials = result.at_key("permission_denials").and_then([](json::value v) { return v.get_array(); })) {
    for (auto const denial : *denials) {
      out.denied_.push_back(text_at(denial, "tool_name").value_or("unknown"));
    }
  }
  for (auto const key : {"tools", "commands"}) {
    if (auto list = result.at_key(key).and_then([](json::value v) { return v.get_array(); })) {
      out.uses_ += static_cast<std::int64_t>(list->size());
    }
  }
  return out;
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
    auto const trace_id  = otel::trace_id_of(root_id);
    auto const span_id   = otel::span_id_of(attempt.empty() ? run_id : attempt, context.position_ + 1);
    auto const in_span   = log::trace_context{.trace_id_ = trace_id, .span_id_ = span_id};
    auto const vendor_in = kind == call_kind::agent ? text_at(input, "vendor").value_or("claude") : std::string{};
    auto const model_in  = kind == call_kind::agent ? text_at(input, "model").value_or("") : std::string{};
    // The activity that makes the call. A check is a process.exec call of centurion.check@1.
    auto const activity_type = context.activity_type_;
    auto const is_check      = kind == call_kind::exec && activity_type.starts_with(check_activity);

    if (kind == call_kind::agent) {
      agent_log.in(in_span).info("agent run started",
                                 {{"run_id", run_id}, {"attempt_id", attempt}, {"vendor", vendor_in}, {"model", model_in}});
    } else if (kind == call_kind::session) {
      session_log.in(in_span).info("session started", {{"run_id", run_id}, {"attempt_id", attempt}});
    }

    auto const started_at = std::chrono::system_clock::now();
    auto const started    = std::chrono::steady_clock::now();
    auto       outcome    = co_await inner()->call(std::move(context), input, limits);
    auto const ended_at   = std::chrono::system_clock::now();
    auto const elapsed    = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();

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

    auto const tools = kind == call_kind::agent && outcome ? tools_of(outcome->value_.root()) : tool_counts{};
    auto const end   = kind == call_kind::agent && outcome ? agent_end_of(outcome->value_.root(), result.outcome_) : agent_end{};
    auto const host_pid = static_cast<std::int64_t>(::getpid());
    auto const ended    = kind == call_kind::exec && outcome ? std::optional{end_of(outcome->value_.root())} : std::nullopt;
    switch (kind) {
    case call_kind::agent:
      for (auto const& tool : tools.denied_) {
        agent_log.in(in_span).warn("agent tool denied",
                                   {{"run_id", run_id}, {"attempt_id", attempt}, {"vendor", vendor}, {"tool", tool}});
      }
      if (result.failed_) {
        agent_log.in(in_span).error(
            "agent run failed",
            {{"run_id", run_id}, {"attempt_id", attempt}, {"vendor", vendor}, {"model", model}, {"code", result.outcome_}});
      } else {
        // How the process ended and which process ran it: a call stopped by the host names the host's pid, so a call
        // that another process's runtime claimed and stopped can be told apart.
        auto const uses    = std::to_string(tools.uses_);
        auto const denials = std::to_string(tools.denied_.size());
        auto const logger  = agent_log.in(in_span);
        if (end.exit_code_ && end.signal_) {
          logger.info("agent run exited", {{"run_id", run_id},
                                           {"attempt_id", attempt},
                                           {"vendor", vendor},
                                           {"model", model},
                                           {"outcome", result.outcome_},
                                           {"tool_uses", uses},
                                           {"tool_denials", denials},
                                           {"exit_code", *end.exit_code_},
                                           {"signal", *end.signal_},
                                           {"ended_by", end.ended_by_},
                                           {"host_pid", host_pid}});
        } else if (end.exit_code_) {
          logger.info("agent run exited", {{"run_id", run_id},
                                           {"attempt_id", attempt},
                                           {"vendor", vendor},
                                           {"model", model},
                                           {"outcome", result.outcome_},
                                           {"tool_uses", uses},
                                           {"tool_denials", denials},
                                           {"exit_code", *end.exit_code_},
                                           {"ended_by", end.ended_by_},
                                           {"host_pid", host_pid}});
        } else {
          logger.info("agent run exited", {{"run_id", run_id},
                                           {"attempt_id", attempt},
                                           {"vendor", vendor},
                                           {"model", model},
                                           {"outcome", result.outcome_},
                                           {"tool_uses", uses},
                                           {"tool_denials", denials},
                                           {"ended_by", end.ended_by_},
                                           {"host_pid", host_pid}});
        }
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
    case call_kind::other:
      break;
    }

    if (otel::installed()) {
      auto attributes = otel::attributes{text("capability", name), text("outcome", result.outcome_), text("run_id", run_id),
                                         text("attempt_id", attempt),
                                         otel::attribute{.key_ = "position", .value_ = static_cast<std::int64_t>(position)}};
      if (kind == call_kind::agent) {
        attributes.push_back(text("vendor", vendor));
        attributes.push_back(text("model", model));
        if (outcome) {
          if (end.exit_code_) {
            attributes.push_back(otel::attribute{.key_ = "exit_code", .value_ = *end.exit_code_});
          }
          if (end.signal_) {
            attributes.push_back(otel::attribute{.key_ = "signal", .value_ = *end.signal_});
          }
          attributes.push_back(text("ended_by", std::string{end.ended_by_}));
          attributes.push_back(otel::attribute{.key_ = "host_pid", .value_ = host_pid});
        }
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
      if (!activity_type.empty()) {
        attributes.push_back(text("activity_type", activity_type));
      }
      otel::emit(otel::span{.trace_id_       = trace_id,
                            .span_id_        = span_id,
                            .parent_span_id_ = otel::span_id_of(run_id, 0),
                            .name_           = std::string{capability_span},
                            .kind_           = otel::span_kind::internal,
                            .start_          = started_at,
                            .end_            = ended_at,
                            .status_         = result.failed_ ? otel::span_status::error : otel::span_status::unset,
                            .attributes_     = std::move(attributes),
                            .links_          = {}});
      for (auto const& tool : tools.denied_) {
        otel::emit(metric("centurion.agent.tool_denials", "{denial}", otel::instrument::counter, 1,
                          {text("vendor", vendor), text("tool", tool)}));
      }
      if (ended && is_check && !ended->passed()) {
        otel::emit(
            metric("centurion.check.failures", "{failure}", otel::instrument::counter, 1, {text("reason", ended->reason())}));
      }
      if (kind == call_kind::agent && outcome) {
        agent_metrics(outcome->value_.root(), vendor, model, elapsed);
      } else if (kind == call_kind::agent) {
        otel::emit(metric("centurion.agent.duration", "ms", otel::instrument::histogram, elapsed,
                          {text("vendor", vendor), text("model", model)}));
      } else if (kind == call_kind::session) {
        otel::emit(
            metric("centurion.session.duration", "ms", otel::instrument::histogram, elapsed, {text("outcome", result.outcome_)}));
      } else if (kind == call_kind::snapshot) {
        otel::emit(metric("centurion.snapshot.duration", "ms", otel::instrument::histogram, elapsed,
                          {text("outcome", result.outcome_)}));
      }
    }
    co_return outcome;
  }
};

} // namespace

host_telemetry::host_telemetry(std::shared_ptr<engine::telemetry::pipeline> pipeline, bool sink) noexcept
    : _pipeline(std::move(pipeline)), _sink(sink) {
}

host_telemetry::~host_telemetry() {
  if (_sink) {
    log::set_sink({});
  }
  if (_pipeline) {
    otel::install({});
    _pipeline->shutdown();
  }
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

auto observe_all(std::vector<std::shared_ptr<engine::capability::capability>>& capabilities) -> void {
  for (auto& each : capabilities) {
    // Only a declared capability is wrapped, and every capability this host composes is one.
    if (auto declared = capability::as_declared(each)) {
      each = observe(std::move(declared));
    }
  }
}

auto path_digest(std::string_view path) -> std::string {
  return engine::crypto::sha256_hex(path);
}

} // namespace centurion::host::telemetry
