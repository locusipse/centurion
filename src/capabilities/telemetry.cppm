/// @file
/// @brief Centurion's telemetry: how `centuriond` and `centurion` install the engine's OTLP exporter and its
/// log sink, and the capability wrapper that gives each capability call its `centurion.capability` span, the model-usage
/// metrics and the session, agent and snapshot logs.
///
/// Nothing here reads or copies a prompt, a response, a tool's input or output, a file path or file content: spans,
/// metric points and log records carry ids, names, counts, sizes, durations, outcomes and codes.
export module centurion.capabilities.telemetry;

import std;
import centurion.capability;
import centurion.engine.capability;
import centurion.engine.log;
import centurion.engine.telemetry;

export namespace centurion::capabilities::telemetry {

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

/// Installs telemetry the engine's way: the OTLP/HTTP JSON exporter when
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

/// Sends what the installed pipeline has queued and waits until the exporter has returned, or @p timeout passes. For a host
/// that is about to exit without running destructors, which would otherwise lose the queue.
/// @param timeout The longest wait.
/// @return Whether everything was sent in time; true when nothing is installed.
auto flush(std::chrono::milliseconds timeout) -> bool;

/// The stderr sink a host uses for @p logs.
/// @param logs Which records go to stderr.
/// @param base The sink that writes them; the engine's stderr sink by default.
/// @return The sink.
[[nodiscard]] auto stderr_sink(stderr_logs logs, engine::log::sink base = engine::log::stderr_sink()) -> engine::log::sink;

/// Wraps @p inner so that each call emits a `centurion.capability` span with the capability, its
/// outcome and, for `agent.run`, the vendor and the model; records `centurion.agent.tokens`, `centurion.agent.cost` and
/// `centurion.agent.duration` from an agent call's receipt, `centurion.session.duration` for `session.run` and
/// `centurion.snapshot.duration` for `workspace.changes`, `centurion.workspace.takes` for `workspace.take`; and logs an agent or
/// session run's start, exit or failure and a snapshot recorded or failed. The call itself, its input and its result are
/// unchanged.
/// @param inner The capability.
/// @return The wrapped capability, with @p inner's descriptor and admission.
[[nodiscard]] auto observe(std::shared_ptr<capability::declared_capability> inner)
    -> std::shared_ptr<capability::declared_capability>;

/// Returns the capability @p wrapped wraps, or @p wrapped itself when it is not wrapped: what a host that looks a
/// capability up by its type, such as `serve` binding `spec.review`, casts.
/// @param wrapped A capability, wrapped by `observe` or not.
/// @return The capability underneath.
[[nodiscard]] auto unwrap(std::shared_ptr<engine::capability::capability> wrapped)
    -> std::shared_ptr<engine::capability::capability>;

/// Wraps each capability of @p capabilities with `observe`, once: one already wrapped is left as it is.
/// @param capabilities The capabilities a runtime will serve.
/// @return Nothing, or the refusal that names a capability which declares no admission; the list is then unchanged.
auto observe_all(std::vector<std::shared_ptr<engine::capability::capability>>& capabilities) -> std::expected<void, std::string>;

/// The trace and span ids of the `centurion.capability` span of the call @p context describes: the ids `observe` gives its
/// span, so a record written from inside a capability lands in the call's span.
/// @param context The call.
/// @return The ids.
[[nodiscard]] auto trace_of(engine::capability::capability_context const& context) -> engine::log::trace_context;

/// Tells `observe`, from inside the capability it wraps, that the call's process is about to launch: only then is
/// `agent run started` logged, so a call that ends before launching never logs it. Without a wrapper around the call this does
/// nothing.
/// @param context The call.
void launching(engine::capability::capability_context const& context);

/// Tells `observe`, from inside the capability it wraps, that the call is answered from the earlier run @p source_run and
/// launches nothing: its span says `reused`, `agent call reused` is logged in place of the start and exit records, and its
/// usage and cost are not added again. Without a wrapper around the call this does nothing.
/// @param context The call.
/// @param source_run The earlier run that answered it.
void reused(engine::capability::capability_context const& context, std::string_view source_run);

/// Tells `observe`, from inside the capability it wraps, that the call runs live in a resumed run and why: its span says
/// `reused` is false with the reason, and its exit record names it. Only the reason's name is kept, never its detail.
/// Without a wrapper around the call this does nothing.
/// @param context The call.
/// @param reason The reason's name, such as `input_changed`.
void missed(engine::capability::capability_context const& context, std::string_view reason);

/// Tells `observe`, from inside the capability it wraps, how the host billed the call: Codex's receipt carries no cost, so
/// the host's estimate and its billing reach the call's span, logs and metrics here. Without a wrapper around the call
/// this does nothing.
/// @param context The call.
/// @param billing The billing's name, such as `codex_list_price_estimate`.
/// @param cost_usd The cost, or nothing when none is known.
void billed(engine::capability::capability_context const& context, std::string_view billing, std::optional<double> cost_usd);

/// The sandbox an agent call's process ran under: counts and names only, never a path.
struct sandbox_note {
  std::string sandbox_;        ///< `claude_sandbox`, `codex_profile` or `none`.
  bool        network_{false}; ///< Whether the call's commands could reach the network.
  std::size_t read_dirs_{};    ///< How many directories the grant let the call read besides its worktree.
  std::size_t deny_read_{};    ///< How many directories its commands were denied to read.
};

/// The note of a finished agent call. A call's commands never get the network: the Claude sandbox allows no domain and the
/// Codex profile names none, so `network_` is false for every call, and a Claude call that was granted no commands (it ran
/// under no sandbox, for it has no command to confine) has no command that could reach it either.
/// @param vendor `claude` or `codex`.
/// @param commands_granted Whether the call's input granted commands.
/// @param read_dirs How many directories the grant let the call read.
/// @param deny_read How many directories its commands were denied to read.
/// @return The note.
[[nodiscard]] auto agent_sandbox(std::string_view vendor, bool commands_granted, std::size_t read_dirs, std::size_t deny_read)
    -> sandbox_note;

/// Tells `observe`, from inside the capability it wraps, which sandbox the call ran under: it becomes attributes of the
/// call's span and `centurion.sandbox.calls`. Without a wrapper around the call this does nothing.
/// @param context The call.
/// @param note The sandbox.
void sandboxed(engine::capability::capability_context const& context, sandbox_note note);

/// What a take of an isolated call's kept work came to: ids and counts only, never a path.
struct take_note {
  std::string kept_activity_id_; ///< The isolated call whose work was taken.
  std::string kept_commit_;      ///< The state it kept, or empty when the take did not merge.
  std::string state_commit_;     ///< The state the root's worktree is in after the take, or empty when it did not merge.
  std::size_t conflicts_{};      ///< How many paths conflicted.
  std::size_t files_{};          ///< How many paths the take changed in the worktree.
  bool        conflicted_{};     ///< The merge conflicted and changed nothing.
};

/// Tells `observe`, from inside the capability it wraps, what a take came to: it becomes attributes of the call's span (ids and
/// counts), the log records `kept work taken` and `kept work conflict`, and `centurion.workspace.takes`. Without a wrapper
/// around the call this does nothing.
/// @param context The call.
/// @param note The take.
void took(engine::capability::capability_context const& context, take_note note);

/// An agent call refused before it launched.
struct admission_refusal {
  std::string                  vendor_;             ///< The call's vendor, or empty when its input did not name one.
  std::string                  refusal_;            ///< What was refused, from `agent_contract::refusal_of`.
  std::string                  error_code_;         ///< The refusal's code, such as `agent_input_refused`.
  std::optional<std::uint64_t> run_tokens_used_{};  ///< For `run_tokens`: the tokens the run used.
  std::optional<std::uint64_t> run_tokens_limit_{}; ///< For `run_tokens`: the grant's ceiling.
};

/// Logs `agent admission refused` in the call's span with the refusal's name (never its reason's text) and counts it in
/// `centurion.agent.admission_refusals` by vendor and refusal.
/// @param context The call.
/// @param refused What was refused.
void admission_refused(engine::capability::capability_context const& context, admission_refusal const& refused);

/// Counts one worktree made, removed or kept in `centurion.worktrees`.
/// @param action `created`, `removed` or `kept`.
void worktree(std::string_view action);

/// One process of a call the host ended: ids, closed words and a time.
struct process_entry {
  int          pid_{};      ///< The process id.
  std::string  found_by_;   ///< How it was named: `group`, `session`, `responsible` or `descendant`.
  std::int64_t start_ms_{}; ///< When it began, in milliseconds since the epoch.
  std::string  end_;        ///< How it ended: `signalled`, `gone_before_signal` or `left`.
};

/// A process the host saw during a call and found gone when it looked for the call's processes.
struct gone_entry {
  int          pid_{};      ///< The process id it had.
  std::string  seen_by_;    ///< How the host saw it: `tracked` or `polled`.
  std::int64_t start_ms_{}; ///< When it began, in milliseconds since the epoch.
};

/// What ending an agent call's processes found.
struct processes_end {
  std::string              vendor_;                 ///< The call's vendor.
  std::size_t              found_{};                ///< The processes of the call that were found, once each.
  std::vector<int>         left_{};                 ///< The ids of those still there after they were signalled.
  bool                     leftover_marked_{false}; ///< The root's `.leftover` file was written.
  bool                     unread_marked_{false};   ///< The worktree's `.unread` marker was written.
  std::vector<std::string> found_by_{};   ///< How each found process was named: `group`, `session`, `responsible`, `descendant`.
  std::string              mark_{"none"}; ///< How the call's processes were named: `responsibility`, `descendant` or `none`.
  std::string anchor_{"not_used"};        ///< What became of the call's anchor: `kept`, `lost`, `unread`, `failed`, `not_used`.
  std::string fallback_{};                ///< Why the call has no anchor when it could have had one; empty when it has.
  std::vector<process_entry> entries_{};  ///< Each found process, in the order they were found.
  std::vector<gone_entry>    gone_{};     ///< The processes seen during the call that were gone at the sweep.
  std::string                observed_{"none"}; ///< How the processes were watched: `tracked`, `polled` or `none`.
  std::int64_t               poll_ms_{};        ///< How long the host spent listing the anchor's processes, in milliseconds.
};

/// Logs `agent call processes ended` in the call's span, with how many processes were found, ended and left over, how each was
/// named (`found_by`, as `group:N,session:N,responsible:N,descendant:N`), the call's `mark` and `anchor`, the ids of those left
/// over and the markers written, and counts them in `centurion.agent.call_processes` by vendor and state, the found ones also by
/// how they were named. Each found process is named in `processes` as `pid:found_by:start_ms:end`, the first 32 with the rest
/// counted in `processes_omitted`; those seen during the call and gone at the sweep are in `gone` as `pid:seen_by:start_ms`,
/// counted in `gone_omitted`, with the way the call was watched in `observed` and the time that took in `poll_ms`, and counted in
/// the state `gone`. Every word is from a closed set. It is a warning when any is left over, the leader or the anchor could not
/// be read, or on macOS the call was not started through an anchor.
/// @param context The call.
/// @param end What ending found.
void call_processes_ended(engine::capability::capability_context const& context, processes_end const& end);

/// Returns the SHA-256 of @p path as 64 lowercase hexadecimal digits: what a span or a log record carries in place of a
/// path.
/// @param path The path.
/// @return The digest.
[[nodiscard]] auto path_digest(std::string_view path) -> std::string;

} // namespace centurion::capabilities::telemetry
