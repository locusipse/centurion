/// @file
/// @brief The telemetry of Centurion's operations on `centuriond`: each `centurion.*` call's
/// span, duration and accepted-or-refused log record, and the logs of the write operations' effects (a gate answered,
/// steering sent, a spec batch sent, a ready verdict recorded).
///
/// A handler notes, on its own thread, the actor, the grant and the run it resolved; the wrapper reads the notes when the
/// handler returns. Neither copies an argument or a result other than ids, names and counts: a gate's reason, a steering
/// note, a comment and a path never leave the process.
module centurion.daemon;

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.log;
import centurion.engine.telemetry;
import centurion.engine.transport;
import centurion.engine.wire;
import centurion.store;

namespace centurion::daemon {

namespace {

namespace json = engine::json;
namespace log  = engine::log;
namespace otel = engine::telemetry;
namespace wire = engine::wire;

constexpr log::logger operation_log{"centurion.operation"};
constexpr log::logger gate_log{"centurion.gate"};
constexpr log::logger steer_log{"centurion.steer"};
constexpr log::logger spec_log{"centurion.spec"};
constexpr log::logger daemon_log{"centurion.daemon"};

/// What the operation call on this thread resolved, as its handler noted it.
struct call_note {
  bool         active_{};
  std::string  actor_kind_;
  std::string  actor_id_;
  std::string  grant_;
  std::string  run_;
  std::string  root_;
  std::int64_t gate_opened_ms_{};
};

thread_local call_note current_note{};

auto active_note() -> call_note {
  auto note    = call_note{};
  note.active_ = true;
  return note;
}

/// Clears the note for a call, and restores the one around it when the call ends.
class note_scope {
  call_note _outer;

public:
  note_scope() : _outer(std::exchange(current_note, active_note())) {
  }
  ~note_scope() {
    current_note = std::move(_outer);
  }
  note_scope(note_scope const&)                    = delete;
  note_scope(note_scope&&)                         = delete;
  auto operator=(note_scope const&) -> note_scope& = delete;
  auto operator=(note_scope&&) -> note_scope&      = delete;
};

auto text_at(json::value root, std::string_view key) -> std::string {
  return root.at_key(key).and_then([](json::value item) { return item.get<std::string>(); }).value_or("");
}

auto reason_of(wire::failure const& failure) -> std::string {
  auto details = json::document::parse(failure.details_json_);
  return details ? text_at(details->root(), "reason") : std::string{};
}

auto text(std::string key, std::string value) -> otel::attribute {
  return otel::attribute{.key_ = std::move(key), .value_ = std::move(value)};
}

/// Fills what the handler did not note from the arguments and the result: the run they name, and a result's actor.
auto complete(call_note& note, std::string_view args_json, std::optional<std::string_view> result_json) -> void {
  if (note.run_.empty()) {
    if (auto args = json::document::parse(args_json)) {
      note.run_ = text_at(args->root(), "run_id");
    }
  }
  if (result_json) {
    if (auto result = json::document::parse(*result_json)) {
      if (note.run_.empty()) {
        note.run_ = text_at(result->root(), "run_id");
      }
      if (note.grant_.empty()) {
        note.grant_ = text_at(result->root(), "grant");
      }
      if (note.actor_kind_.empty()) {
        if (auto actor = result->root().at_key("actor")) {
          note.actor_kind_ = text_at(*actor, "kind");
        }
      }
    }
  }
}

/// The SHA-256 of the `path` argument, when the call names one: a workspace operation's span carries it in place of the
/// path.
auto path_digest_of(std::string_view args_json) -> std::string {
  auto args = json::document::parse(args_json);
  if (!args) {
    return {};
  }
  auto const path = text_at(args->root(), "path");
  return path.empty() ? std::string{} : engine::crypto::sha256_hex(path);
}

/// The trace context the call's span and log records share: the run's trace when the call names a run, else a trace of
/// its own.
struct call_trace {
  otel::trace_id               trace_id_{};
  otel::span_id                span_id_{};
  std::optional<otel::span_id> parent_{};
};

auto trace_of(call_note const& note, std::string_view key) -> call_trace {
  if (note.run_.empty()) {
    return call_trace{.trace_id_ = otel::trace_id_of(key), .span_id_ = otel::span_id_of(key, 0), .parent_ = std::nullopt};
  }
  auto const root = note.root_.empty() ? note.run_ : note.root_;
  return call_trace{
      .trace_id_ = otel::trace_id_of(root), .span_id_ = otel::span_id_of(key, 0), .parent_ = otel::span_id_of(note.run_, 0)};
}

/// Emits the call's span, its duration and its log record.
auto finish(std::string_view operation, std::string_view args_json, std::optional<std::string_view> result_json,
            wire::failure const* failed, std::chrono::system_clock::time_point started_at,
            std::chrono::steady_clock::time_point started) -> void {
  auto note = current_note;
  complete(note, args_json, result_json);
  auto const key     = engine::crypto::random_hex_token();
  auto const trace   = trace_of(note, key);
  auto const outcome = failed ? std::string{wire::to_string(failed->code_)} : std::string{"accepted"};
  auto const reason  = failed ? reason_of(*failed) : std::string{};
  auto const digest  = path_digest_of(args_json);
  auto const context = log::trace_context{.trace_id_ = trace.trace_id_, .span_id_ = trace.span_id_};
  auto       fields  = std::vector<log::field>{log::field{"operation", operation}, log::field{"outcome", outcome}};
  using named        = std::pair<std::string_view, std::string const*>;
  for (auto const& [name, value] :
       std::array{named{"reason", &reason}, named{"actor_kind", &note.actor_kind_}, named{"actor_id", &note.actor_id_},
                  named{"grant", &note.grant_}, named{"run_id", &note.run_}, named{"root_run_id", &note.root_},
                  named{"path_sha256", &digest}}) {
    if (!value->empty()) {
      fields.emplace_back(name, *value);
    }
  }
  auto const severity = failed ? log::level::warn : log::level::info;
  if (log::enabled(severity)) {
    log::emit(severity, operation_log.component(), failed ? "operation refused" : "operation accepted", fields, context);
  }
  if (!otel::installed()) {
    return;
  }
  auto attributes = otel::attributes{text("operation", std::string{operation}), text("outcome", outcome)};
  for (auto const& each : fields | std::views::drop(2)) {
    attributes.push_back(text(std::string{each.key_}, std::string{std::get<std::string_view>(each.value_)}));
  }
  auto const now = std::chrono::system_clock::now();
  otel::emit(otel::span{.trace_id_       = trace.trace_id_,
                        .span_id_        = trace.span_id_,
                        .parent_span_id_ = trace.parent_,
                        .name_           = std::string{operation_span},
                        .kind_           = otel::span_kind::server,
                        .start_          = started_at,
                        .end_            = now,
                        .status_         = failed ? otel::span_status::error : otel::span_status::unset,
                        .attributes_     = std::move(attributes),
                        .links_          = {}});
  otel::emit(
      otel::metric_point{.name_       = "centurion.operation.duration",
                         .unit_       = "ms",
                         .instrument_ = otel::instrument::histogram,
                         .value_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count(),
                         .attributes_ = {text("operation", std::string{operation}), text("outcome", outcome)},
                         .time_       = now});
}

} // namespace

auto note_actor(store::actor const& who) -> void {
  current_note.actor_kind_ = std::string{store::to_string(who.kind_)};
  current_note.actor_id_   = who.actor_id_;
}

auto note_grant(std::string_view grant) -> void {
  current_note.grant_ = std::string{grant};
}

auto note_run(std::string_view run, std::string_view root) -> void {
  current_note.run_  = std::string{run};
  current_note.root_ = std::string{root};
}

auto note_gate_opened(std::int64_t opened_at_ms) -> void {
  current_note.gate_opened_ms_ = opened_at_ms;
}

namespace {

auto count(std::string name, std::string unit, std::string label, std::string_view value,
           std::initializer_list<std::string_view> allowed) -> void {
  if (!otel::installed()) {
    return;
  }
  auto const known = std::ranges::find(allowed, value) != allowed.end();
  otel::emit(otel::metric_point{.name_       = std::move(name),
                                .unit_       = std::move(unit),
                                .instrument_ = otel::instrument::counter,
                                .value_      = 1,
                                .attributes_ = {{.key_ = std::move(label), .value_ = std::string{known ? value : "other"}}},
                                .time_       = std::chrono::system_clock::now()});
}

} // namespace

auto count_daemon_start(std::string_view mode) -> void {
  count("centurion.daemon.starts", "{start}", "mode", mode, {"on_demand", "long_running"});
}

auto count_daemon_retirement(std::string_view reason) -> void {
  count("centurion.daemon.retirements", "{retirement}", "reason", reason, {"idle", "stop", "signal", "error"});
}

auto log_daemon_retiring(std::string_view reason) -> void {
  constexpr auto allowed = std::array<std::string_view, 4>{"idle", "stop", "signal", "error"};
  daemon_log.info("daemon retiring",
                  {{"reason", std::ranges::find(allowed, reason) != allowed.end() ? reason : std::string_view{"other"}}});
}

auto observed_call(std::string_view operation, std::string_view args_json,
                   std::function<std::expected<std::string, engine::wire::failure>()> const& body)
    -> std::expected<std::string, engine::wire::failure> {
  // A call inside an observed call (the CLI's `--local` handler under the daemon's wrapper) is part of it.
  if (current_note.active_) {
    return body();
  }
  auto const scope      = note_scope{};
  auto const started_at = std::chrono::system_clock::now();
  auto const started    = std::chrono::steady_clock::now();
  auto       result     = body();
  if (result) {
    finish(operation, args_json, std::string_view{*result}, nullptr, started_at, started);
  } else {
    finish(operation, args_json, std::nullopt, &result.error(), started_at, started);
  }
  return result;
}

auto observe_operations(std::vector<engine::transport::consumer_operation> served)
    -> std::vector<engine::transport::consumer_operation> {
  for (auto& each : served) {
    if (each.handler_) {
      each.handler_ = [name = each.name_, inner = std::move(each.handler_)](engine::transport::operation_context const& context,
                                                                            std::string_view args_json) {
        return observed_call(name, args_json, [&] { return inner(context, args_json); });
      };
    }
    if (each.stream_) {
      each.stream_ = [name = each.name_, inner = std::move(each.stream_)](
                         engine::transport::operation_context const& context,
                         std::string_view args_json) -> std::expected<engine::transport::stream_poll, wire::failure> {
        auto       opened = std::optional<std::expected<engine::transport::stream_poll, wire::failure>>{};
        auto const status = observed_call(name, args_json, [&]() -> std::expected<std::string, wire::failure> {
          opened.emplace(inner(context, args_json));
          if (!*opened) {
            return std::unexpected(opened->error());
          }
          return std::string{"{}"};
        });
        static_cast<void>(status);
        return std::move(*opened);
      };
    }
  }
  return served;
}

/// Logs what an accepted write operation did, with ids only: the gate's name and decision, the steering
/// signal, the batch and its comment count, the verdict. Module-internal; `write_operation` calls it.
auto log_write(std::string_view operation, std::string_view result_json) -> void {
  auto result = json::document::parse(result_json);
  if (!result) {
    return;
  }
  auto const& root    = result->root();
  auto const  run     = current_note.run_.empty() ? text_at(root, "run_id") : current_note.run_;
  auto const  tree    = current_note.root_.empty() ? run : current_note.root_;
  auto const  context = run.empty() ? std::optional<log::trace_context>{} : std::optional{otel::run_trace(tree, run)};
  auto const  outcome = text_at(root, "outcome");
  if (operation == gate_answer_operation) {
    // How long the gate waited, from its being opened to this answer; a replay of an answer waited no more.
    if (current_note.gate_opened_ms_ > 0 && outcome == "answered" && otel::installed()) {
      auto const now =
          std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
      auto const decision = text_at(root, "decision");
      otel::emit(otel::metric_point{.name_       = "centurion.gate.wait",
                                    .unit_       = "ms",
                                    .instrument_ = otel::instrument::histogram,
                                    .value_ = static_cast<double>(std::max<std::int64_t>(0, now - current_note.gate_opened_ms_)),
                                    .attributes_ = {{.key_   = "decision",
                                                     .value_ = std::string{decision == "approve"  ? "approved"
                                                                           : decision == "reject" ? "rejected"
                                                                                                  : "cancelled"}}},
                                    .time_       = std::chrono::system_clock::now()});
    }
    gate_log.in(context).info("gate answered", {{"run_id", run},
                                                {"root_run_id", tree},
                                                {"gate", text_at(root, "gate")},
                                                {"decision", text_at(root, "decision")},
                                                {"answer_id", text_at(root, "answer_id")},
                                                {"outcome", outcome}});
  } else if (operation == steer_operation) {
    steer_log.in(context).info("steering sent", {{"run_id", run},
                                                 {"root_run_id", tree},
                                                 {"note_id", text_at(root, "note_id")},
                                                 {"signal_id", text_at(root, "signal_id")},
                                                 {"outcome", outcome}});
  } else if (operation == spec_send_operation) {
    auto const comments = root.at_key("comments").and_then([](json::value item) { return item.get<std::int64_t>(); }).value_or(0);
    spec_log.in(context).info("spec batch sent", {{"run_id", run},
                                                  {"root_run_id", tree},
                                                  {"batch_id", text_at(root, "batch_id")},
                                                  {"comments", comments},
                                                  {"outcome", outcome}});
  } else if (operation == spec_ready_operation) {
    spec_log.in(context).info(
        "ready recorded",
        {{"run_id", run}, {"root_run_id", tree}, {"verdict_id", text_at(root, "verdict_id")}, {"outcome", outcome}});
  }
}

} // namespace centurion::daemon
