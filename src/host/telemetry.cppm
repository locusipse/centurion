/// @file
/// @brief Centurion's telemetry (ADR-0105): how `centuriond` and `centurion` install the engine's OTLP exporter and its
/// log sink, and the capability wrapper that gives each capability call its `centurion.capability` span, the model-usage
/// metrics and the session, agent and snapshot logs.
///
/// Nothing here reads or copies a prompt, a response, a tool's input or output, a file path or file content (ADR-0105
/// section 4): spans, metric points and log records carry ids, names, counts, sizes, durations, outcomes and codes.
export module centurion.host.telemetry;

import std;
import centurion.engine.capability;
import centurion.engine.log;
import centurion.engine.telemetry;

export namespace centurion::host::telemetry {

/// The span each capability call gets, a child of its run's span.
inline constexpr std::string_view capability_span = "centurion.capability";

/// The service name `centuriond` reports, unless `OTEL_SERVICE_NAME` overrides it.
inline constexpr std::string_view daemon_service = "centuriond";

/// The service name the `centurion` command reports, unless `OTEL_SERVICE_NAME` overrides it.
inline constexpr std::string_view command_service = "centurion";

/// Where a host's log records go on stderr.
enum class stderr_logs : std::uint8_t {
  all,            ///< Every record, as the engine's stderr sink writes them: a daemon's stderr is its log.
  centurion_warn, ///< Centurion's own records (`centurion.*`) from warn up, and every other record: a command's stderr
                  ///< is for its user, so the info lines Centurion adds go only to the exporter.
};

/// The telemetry a host installed, for its life: the engine's pipeline when an endpoint is set, and the log sink. Ending
/// it restores the engine's stderr sink, uninstalls the pipeline and flushes it.
class host_telemetry {
  std::shared_ptr<engine::telemetry::pipeline> _pipeline;
  bool                                         _sink{};

public:
  /// Installs nothing.
  host_telemetry() = default;

  /// Takes over an installed pipeline and the sink.
  /// @param pipeline The pipeline, or empty when telemetry is off.
  /// @param sink Whether a log sink was installed that must be restored.
  host_telemetry(std::shared_ptr<engine::telemetry::pipeline> pipeline, bool sink) noexcept;

  /// Restores the stderr sink, uninstalls the pipeline and shuts it down.
  ~host_telemetry();

  host_telemetry(host_telemetry const&)                    = delete;
  auto operator=(host_telemetry const&) -> host_telemetry& = delete;

  /// Moves the installation.
  /// @param other The installation to move from; it then installs nothing.
  host_telemetry(host_telemetry&& other) noexcept;

  /// Moves the installation.
  /// @param other The installation to move from; it then installs nothing.
  /// @return This installation.
  auto operator=(host_telemetry&& other) noexcept -> host_telemetry&;

  /// Returns whether a pipeline is exporting.
  /// @return Whether telemetry is on.
  [[nodiscard]] auto exporting() const noexcept -> bool;
};

/// Installs telemetry by ADR-0105 section 1 (engine ADR-0104 section 3): the OTLP/HTTP JSON exporter when
/// `OTEL_EXPORTER_OTLP_ENDPOINT` is set and `OTEL_SDK_DISABLED` is not `true`, loopback only unless
/// `CENTURION_OTLP_ALLOW_REMOTE=1`; a refused endpoint is reported once through @p report and nothing is sent. The log
/// sink bridges records to OTLP logs beside stderr, filtered by @p logs.
/// @param lookup How to read a setting, usually the process environment.
/// @param service The service name when `OTEL_SERVICE_NAME` is unset.
/// @param logs Which records go to stderr.
/// @param report Where a refused endpoint and the exporter's failures go; empty means stderr.
/// @return The installation; keep it until exit.
[[nodiscard]] auto install(engine::telemetry::environment const& lookup, std::string_view service, stderr_logs logs,
                           engine::telemetry::diagnostic report = {}) -> host_telemetry;

/// The stderr sink a host uses for @p logs.
/// @param logs Which records go to stderr.
/// @param base The sink that writes them; the engine's stderr sink by default.
/// @return The sink.
[[nodiscard]] auto stderr_sink(stderr_logs logs, engine::log::sink base = engine::log::stderr_sink()) -> engine::log::sink;

/// Wraps @p inner so that each call emits a `centurion.capability` span (ADR-0105 section 2) with the capability, its
/// outcome and, for `agent.run`, the vendor and the model; records `centurion.agent.tokens`, `centurion.agent.cost` and
/// `centurion.agent.duration` from an agent call's receipt, `centurion.session.duration` for `session.run` and
/// `centurion.snapshot.duration` for `workspace.changes` (section 3); and logs an agent or session run's start, exit or
/// failure and a snapshot recorded or failed (section 5). The call itself, its input and its result are unchanged.
/// @param inner The capability.
/// @return The wrapped capability, with @p inner's descriptor.
[[nodiscard]] auto observe(std::shared_ptr<engine::capability::capability> inner)
    -> std::shared_ptr<engine::capability::capability>;

/// Returns the capability @p wrapped wraps, or @p wrapped itself when it is not wrapped: what a host that looks a
/// capability up by its type, such as `serve` binding `spec.review`, casts.
/// @param wrapped A capability, wrapped by `observe` or not.
/// @return The capability underneath.
[[nodiscard]] auto unwrap(std::shared_ptr<engine::capability::capability> wrapped)
    -> std::shared_ptr<engine::capability::capability>;

/// Wraps each capability of @p capabilities with `observe`, once: one already wrapped is left as it is.
/// @param capabilities The capabilities a runtime will serve.
auto observe_all(std::vector<std::shared_ptr<engine::capability::capability>>& capabilities) -> void;

/// Returns the SHA-256 of @p path as 64 lowercase hexadecimal digits: what a span or a log record carries in place of a
/// path (ADR-0020, ADR-0103).
/// @param path The path.
/// @return The digest.
[[nodiscard]] auto path_digest(std::string_view path) -> std::string;

} // namespace centurion::host::telemetry
