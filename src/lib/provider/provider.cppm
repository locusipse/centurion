/**
 * @file
 * @brief The `provider.agent.<vendor>` activity family: its contract, and the request it accepts.
 *
 * A provider activity runs one vendor agent CLI (`claude`, `codex`, or the
 * test `fixture`) against a registered workspace and returns what it said
 * (plan 1045, tech spec D1/D7/D10). This module owns the part every vendor
 * shares: the frozen extension descriptor — effect `at_most_once`, required
 * capability `process.provider.agent`, schema digests — and the validation
 * that turns an activity's input into a request, refusing a malformed one
 * before anything is spawned.
 *
 * Building a vendor's argv, launching it, and parsing its stream belong to
 * the vendor adapters and the supervisor, not here.
 */
export module centurion.provider;

import centurion.activity;
import centurion.async;
import centurion.config;
import centurion.exec;
import centurion.extension;
import centurion.recorded_launch;
import centurion.store;
import std;

export namespace centurion::provider {

/** @brief The capability a provider activity requires (tech spec D7). */
inline constexpr std::string_view capability = "process.provider.agent";

/** @brief Whether `vendor` has an adapter: `claude`, `codex` or `fixture`. */
[[nodiscard]] auto known_vendor(std::string_view vendor) noexcept -> bool;

/** @brief How much of the workspace the agent may change. */
enum class tool_access : std::uint8_t {
  read_only, /**< Read and search only. */
  edit,      /**< Read, search, and change files in the workspace. */
};

/** @brief The input spelling of a `tool_access` value: `read-only` or `edit`. */
[[nodiscard]] auto tool_access_name(tool_access access) noexcept -> std::string_view;

/**
 * @brief What one `tool_access` value means to each vendor CLI.
 *
 * Pinned into the descriptor's input schema digest (tech spec D10): changing
 * what `edit` grants a vendor is a contract change, and a persisted contract
 * reference must notice it.
 */
struct tool_access_mapping {
  std::vector<std::string> claude_allowed_tools_; /**< Claude `--allowedTools` entries. */
  std::string              codex_sandbox_;        /**< Codex `--sandbox` mode. */
};

/** @brief The vendor meaning of one `tool_access` value. */
[[nodiscard]] auto mapping_for(tool_access access) -> tool_access_mapping;

/** @brief One validated provider request. */
struct request {
  std::string                              vendor_;       /**< Vendor, equal to the descriptor's. */
  std::optional<std::string>               model_;        /**< Requested model; absent selects the configured default. */
  std::string                              brief_;        /**< The task given to the agent, passed as data. */
  std::string                              workspace_id_; /**< Registered workspace identity, never a path. */
  std::optional<std::chrono::milliseconds> deadline_;     /**< Requested deadline; absent selects the default. */
  tool_access                              tool_access_{tool_access::read_only}; /**< What the agent may change. */
  std::optional<std::uint64_t>             token_limit_; /**< Token budget, admitted only for trusted usage. */
};

/**
 * @brief Validate an activity input into a request, before anything is spawned.
 * @param descriptor_vendor The vendor of the descriptor the input arrived through.
 * @param input_json Canonical activity input.
 * @return The request, or a diagnostic naming what was wrong.
 *
 * Closed: an unknown key is refused rather than ignored. `vendor`, `brief`,
 * `workspace` and `tool_access` are required, and `vendor` must match the
 * descriptor, so an input cannot redirect a `provider.agent.fixture` call to
 * another vendor. A brief is data: it may begin with `-`, but may not be
 * empty or contain NUL, which no argv can carry intact.
 */
[[nodiscard]] auto parse_request(std::string_view descriptor_vendor, std::string_view input_json)
    -> std::expected<request, std::string>;

/**
 * @brief The frozen extension descriptor for one vendor.
 * @param vendor A known vendor.
 * @return `provider.agent.<vendor>` at contract version 1, or why the vendor has none.
 */
[[nodiscard]] auto descriptor(std::string_view vendor) -> std::expected<extension::activity_descriptor, std::string>;

/**
 * @brief A credential value, deliberately unprintable.
 *
 * There is no formatter and no stream operator, so a secret cannot reach a
 * diagnostic, a log line or a JSON document through `std::format` or `<<`:
 * such code does not compile. `reveal()` is the one way out, and its only
 * callers are the environment handed to the child and `redact`, which
 * removes the value from what the child says back (task 6599).
 */
class secret {
  std::string _value;

public:
  /** @brief Hold `value`. */
  explicit secret(std::string value) : _value(std::move(value)) {
  }

  /** @brief The value, for the one place it may go: the child's environment. */
  [[nodiscard]] auto reveal() const noexcept -> std::string_view {
    return _value;
  }
};

/**
 * @brief `text` with every form of `credential` a vendor is known to echo replaced by `[redacted]`.
 *
 * Vendor output is not under Centurion's control, so a credential is kept out
 * of what is persisted by scrubbing what the vendor said, not by trusting it:
 *
 * - the whole value;
 * - the masked form codex 0.157.0 echoes for a rejected key: the first 8
 *   characters, a run of `*`, and the last 4 (tests/provider/captures);
 * - the first 8 characters on their own, since a masked form in any other
 *   shape still starts with them.
 *
 * The masked forms apply only to a value of at least 12 characters: for a
 * shorter one, 8 characters would reveal most of it and are removed with it.
 */
[[nodiscard]] auto redact(std::string_view text, const secret& credential) -> std::string;

/**
 * @brief Redacts a credential from a stream that arrives in pieces (task 6591, decision 1152).
 *
 * The supervisor reads stdout in chunks, and a credential can straddle two of
 * them. `feed` returns what is safe to keep now and holds back only a tail
 * that could still become a match: a proper prefix of the value, or the
 * masked form's first 8 characters and `*` run whose last 4 have not
 * arrived. Fed any split of a stream, the concatenated output equals
 * `redact` of the whole stream.
 */
class output_redactor {
  secret      _credential;
  std::string _pending;

public:
  /** @brief Redact `credential` from what is fed. */
  explicit output_redactor(secret credential);

  /**
   * @brief Feed one chunk.
   * @param chunk The next bytes of the stream.
   * @param final End of stream: everything held back is released.
   * @return The bytes safe to keep, already redacted.
   */
  auto feed(std::string_view chunk, bool final) -> std::string;
};

/**
 * @brief The variable a vendor CLI reads its credential from.
 *
 * The credential reaches the child ONLY under this name, whatever variable
 * the host itself read it from (task 6599). `claude` reads
 * `ANTHROPIC_API_KEY`. `codex` is given `CODEX_API_KEY`, the variable
 * `codex exec` documents for non-interactive use; the Codex adapter (task
 * 6597) confirms it against a real CLI. `fixture` uses its own name.
 */
[[nodiscard]] auto credential_variable(std::string_view vendor) noexcept -> std::string_view;

/** @brief The variable that points a vendor CLI at its state directory (tech spec D5). */
[[nodiscard]] auto state_variable(std::string_view vendor) noexcept -> std::string_view;

/**
 * @brief Read a configured credential, at launch and never earlier.
 * @param credential The configured reference.
 * @return No secret for `none`; the secret; or a diagnostic naming the
 *   source, never containing the value.
 *
 * A `file:` source is inspected again here, owner and mode included,
 * because it may have changed since the configuration was loaded. A missing
 * or empty credential is an error: the caller classifies it `blocked`
 * (tech spec D8), and the vendor is never started without it.
 */
[[nodiscard]] auto read_credential(const config::provider_credential& credential)
    -> std::expected<std::optional<secret>, std::string>;

/**
 * @brief The child's environment, apart from `HOME` and `TMPDIR`.
 * @param settings The vendor's configuration.
 * @param credential The credential read by `read_credential`, if any.
 * @return `PATH`, the vendor's state-directory variable, the credential under
 *   the vendor's variable, and the daemon's locale variables, sorted by name.
 *
 * Nothing else is inherited (tech spec D5). `HOME` and `TMPDIR` are left to
 * the request's `scratch_` (`attempt_scratch_for`), because the supervisor
 * creates those directories and removes them on every terminal path.
 */
[[nodiscard]] auto provider_environment(const config::provider_settings& settings, const std::optional<secret>& credential)
    -> std::vector<exec::environment_entry>;

/** @brief The per-attempt `HOME` and `TMPDIR` under `attempt_root`, for `command_request::scratch_`. */
[[nodiscard]] auto attempt_scratch_for(const std::filesystem::path& attempt_root) -> exec::attempt_scratch;

/** @brief Why a vendor refused to work (tech spec D8). */
enum class blocked_reason : std::uint8_t {
  authentication, /**< Credentials missing, invalid or not permitted (401/403). */
  rate_limit,     /**< Rate or usage limit reached (429, or a rejected rate-limit status). */
};

/** @brief Token and cost figures a vendor reported. Absent means unknown, never zero. */
struct stream_usage {
  std::optional<std::uint64_t> input_tokens_;          /**< Uncached input tokens. */
  std::optional<std::uint64_t> output_tokens_;         /**< Output tokens. */
  std::optional<std::uint64_t> cache_read_tokens_;     /**< Input tokens served from cache. */
  std::optional<std::uint64_t> cache_creation_tokens_; /**< Input tokens written to cache. */
  std::optional<double>        cost_usd_;              /**< Vendor-reported cost; Claude only. */
};

/**
 * @brief What a vendor stream established, as far as it has been read.
 *
 * Built incrementally, one line at a time, so blocked detection can act on
 * the first retry announcement instead of waiting out a vendor's backoff
 * (recorded: about three minutes for Claude 2.1.282).
 */
struct stream_verdict {
  bool                          terminal_{false};       /**< The vendor's terminal object has been parsed. */
  bool                          terminal_error_{false}; /**< That object reported an error. */
  std::optional<std::string>    final_text_;            /**< The terminal answer, when it succeeded. */
  std::optional<std::string>    session_id_;            /**< Vendor session or thread identity. */
  std::optional<stream_usage>   usage_;                 /**< Usage from the terminal object, when reported. */
  std::optional<blocked_reason> blocked_;               /**< Set as soon as the stream shows a refusal. */
  std::optional<int>            error_status_;          /**< The HTTP status behind a refusal, when stated. */
};

/** @brief Feeds a vendor's stream, line by line, into a verdict. */
class stream_parser {
public:
  /** @brief Parsers are polymorphic. */
  virtual ~stream_parser() = default;
  /** @brief Consume one complete line. A line that is not JSON is ignored, never fatal. */
  virtual auto consume(std::string_view line) -> void = 0;
  /** @brief What has been established so far. */
  [[nodiscard]] virtual auto verdict() const -> const stream_verdict& = 0;
};

/** @brief Feed a whole transcript through `parser`, splitting it into lines. */
auto consume_transcript(stream_parser& parser, std::string_view transcript) -> void;

/**
 * @brief Classify refusal text by tech spec D8's textual fallback.
 * @return The reason, when the text names one. Matches "session limit",
 *   "api_error_status ... 429" and "rate limit exceeded|reached", and never
 *   the bare token "rate_limit", which appears in routine telemetry.
 */
[[nodiscard]] auto blocked_by_text(std::string_view text) -> std::optional<blocked_reason>;

/**
 * @brief The Claude CLI argv for one request, executable excluded.
 * @param request The validated request.
 * @param model The model to name: the request's, else the configured default.
 * @return `[--model M] -p --output-format stream-json --verbose
 *   --permission-mode dontAsk --allowedTools=<list> -- <brief>`.
 *
 * The allowed tools are ONE token (`--allowedTools=A,B`), so the list cannot
 * swallow the next argument, and the brief follows `--`, so a brief that
 * begins with `-` is data rather than an option (tech spec D10).
 */
[[nodiscard]] auto claude_argv(const request& request, const std::optional<std::string>& model) -> std::vector<std::string>;

/** @brief A parser for Claude's `stream-json`, as recorded from Claude Code 2.1.282. */
[[nodiscard]] auto claude_parser() -> std::unique_ptr<stream_parser>;

/**
 * @brief The Codex CLI argv for one request, executable excluded.
 * @param request The validated request.
 * @param model The model to name: the request's, else the configured default.
 * @return `exec [--model M] --json --sandbox <mode> -- <brief>`.
 *
 * The sandbox mode comes from the request's `tool_access` mapping, and the
 * brief follows `--` (tech spec D10). `codex exec` reads a non-terminal
 * stdin to EOF before starting, which the supervisor's `/dev/null` stdin
 * satisfies, and refuses to run outside a git repository.
 */
[[nodiscard]] auto codex_argv(const request& request, const std::optional<std::string>& model) -> std::vector<std::string>;

/** @brief A parser for Codex's `exec --json`, as recorded from codex-cli 0.157.0. */
[[nodiscard]] auto codex_parser() -> std::unique_ptr<stream_parser>;

/** @brief How one provider attempt ended (tech spec § Error classes). */
enum class provider_class : std::uint8_t {
  succeeded,               /**< A terminal object reporting success was parsed. */
  blocked,                 /**< The vendor refused: credentials, authentication, or rate limit (D8). */
  unproven,                /**< The process ended without a parsed terminal object (D9). */
  vendor_error,            /**< The vendor's terminal object reported an error that is not a refusal. */
  timeout,                 /**< The deadline passed before a terminal object was parsed. */
  output_limit,            /**< The transcript ceiling was reached before a terminal object. */
  termination_unconfirmed, /**< Force termination could not be confirmed; the survivor check decides. */
  spawn_failed,            /**< The CLI could not be started. Safe to retry. */
  cancelled,               /**< The caller stopped the attempt before a terminal object. */
};

/** @brief The stored spelling of a class, e.g. `"output_limit"`. */
[[nodiscard]] auto provider_class_name(provider_class which) noexcept -> std::string_view;

/** @brief What one provider attempt produced. */
struct provider_outcome {
  provider_class                       class_{provider_class::unproven}; /**< The verdict. */
  stream_verdict                       stream_;                          /**< What the stream established. */
  std::optional<exec::command_outcome> process_;                         /**< What the supervisor saw; absent when nothing ran. */
  std::string                          diagnostic_; /**< Why, for a class other than succeeded. Never a secret. */
};

/** @brief Where and how one attempt runs. */
struct launch_setting {
  std::filesystem::path     workspace_root_; /**< The child's working directory: the workspace's frozen root. */
  std::filesystem::path     attempt_root_;   /**< Holds the per-attempt HOME and TMPDIR; must not exist yet. */
  std::chrono::milliseconds default_deadline_{std::chrono::minutes{30}}; /**< When neither request nor configuration sets one. */
  std::chrono::milliseconds termination_grace_{std::chrono::seconds{5}}; /**< SIGTERM to SIGKILL. */
  std::size_t               output_limit_{16U << 20U};                   /**< Transcript bytes retained. */
  std::optional<exec::transcript_staging> transcript_;                   /**< Where to stream the transcript, if anywhere. */
  std::stop_token                         stop_;                         /**< The caller's cancellation. */
};

/**
 * @brief One attempt, prepared but not yet run.
 *
 * Holds the supervised request and the observer that feeds the vendor's
 * stream to its parser and stops the run on the first refusal. The observer
 * refers into this object, so it is handed out by `unique_ptr` and never
 * moved. Run `request_` under `observer_` by whatever means the caller needs
 * (directly, or through the recorded launch), then pass the result to
 * `finish` for the classified outcome.
 */
class prepared_launch {
  struct state;
  std::unique_ptr<state> _state;

public:
  exec::command_request request_;  /**< What to supervise. */
  exec::launch_observer observer_; /**< Stream parsing, early stop, and the caller's cancellation. */

  /**
   * @brief Build around one vendor's parser; use `prepare_provider`.
   * @param credential The secret handed to the child, if any: `finish` scrubs
   *   it from everything the vendor said before the outcome leaves.
   */
  prepared_launch(std::string vendor, std::unique_ptr<stream_parser> parser, std::optional<secret> credential = std::nullopt);
  ~prepared_launch();
  prepared_launch(const prepared_launch&)                    = delete;
  auto operator=(const prepared_launch&) -> prepared_launch& = delete;

  /** @brief What the stream has established so far. */
  [[nodiscard]] auto verdict() const -> const stream_verdict&;

  /**
   * @brief Feed one chunk of stdout to the parser: the body of `observer_.on_output`.
   * @return Whether the run should continue: false once the stream shows a refusal.
   */
  auto offer(std::string_view chunk) -> bool;

  /**
   * @brief Classify the finished run.
   * @param process What the supervisor returned, or why it could not start.
   * @return The attempt's outcome; `process` is moved into it. Its final
   *   text, session id, diagnostic, and captured stdout and stderr have the
   *   credential redacted.
   */
  [[nodiscard]] auto finish(std::expected<exec::command_outcome, exec::error> process) -> provider_outcome;
};

/** @brief What a trusted attempt's token reservation is charged (ADR-0070, tech spec D12). */
struct token_charge {
  std::uint64_t tokens_{};   /**< Tokens charged. */
  bool          reported_{}; /**< The vendor's own usage (or zero, nothing having run); else the reserved maximum. */
};

/**
 * @brief Decide the charge for a reservation of `reserved` tokens, from how the attempt ended.
 * @return The vendor's reported total when it reported usage; zero when nothing
 *   was ever spawned; the reserved maximum when there is no usage and the
 *   process group is known gone; nothing when termination is unconfirmed, so
 *   the reservation stays held for the survivor check.
 */
[[nodiscard]] auto charge_for(const provider_outcome& outcome, std::uint64_t reserved) -> std::optional<token_charge>;

/**
 * @brief Prepare one attempt: read the credential, build argv, environment and parser.
 * @return The prepared launch, or the outcome when nothing may start (a missing
 *   credential is `blocked`, tech spec D8).
 */
[[nodiscard]] auto prepare_provider(const config::provider_settings& settings, const request& request,
                                    const launch_setting& launch)
    -> std::expected<std::unique_ptr<prepared_launch>, provider_outcome>;

/**
 * @brief Run one provider attempt end to end and classify it.
 * @param settings The vendor's configuration.
 * @param request The validated request.
 * @param launch Where and how it runs.
 * @return The classified outcome. Never an exception, never an unclassified result.
 *
 * Reads the credential at launch (a missing one is `blocked`, and nothing is
 * spawned), builds the vendor's argv, runs it under the supervisor with the
 * closed environment and `provider_agent` ceilings, and parses the stream as
 * it arrives. The first refusal the parser sees stops the run: vendors retry
 * a bad credential for minutes, and the verdict does not change.
 *
 * A terminal object reporting success wins over whatever happened after it,
 * so a vendor that answers and then hangs is `succeeded`, not `timeout`.
 */
[[nodiscard]] auto run_provider(const config::provider_settings& settings, const request& request, const launch_setting& launch)
    -> provider_outcome;

/**
 * @brief The first dotted numeric version in a CLI's `--version` output.
 * @return e.g. `2.1.282` from "2.1.282 (Claude Code)", `0.157.0` from
 *   "codex-cli 0.157.0", or nothing when the text names none.
 */
[[nodiscard]] auto extract_version(std::string_view text) -> std::optional<std::string>;

/** @brief Whether a vendor may be admitted on this host (tech spec D3/D15). */
struct vendor_readiness {
  bool                       available_{false}; /**< The CLI ran and its version is inside the range. */
  std::optional<std::string> version_;          /**< What `--version` reported, when it reported one. */
  std::string                diagnostic_;       /**< Why it is unavailable, naming the executable. */
};

/**
 * @brief Run a vendor's `--version` once and compare it with its range.
 * @param settings The vendor's configuration.
 * @return Available with the version, or unavailable with a diagnostic.
 *
 * The probe runs under the same supervisor and closed environment as a real
 * launch, with a short deadline and no credential: a version probe needs
 * none, and must not be the one launch that holds a secret it does not use.
 * A missing executable, a failure to report a version, and a version outside
 * `version_range` are all `unavailable`, never a configuration error.
 */
[[nodiscard]] auto probe_vendor(const config::provider_settings& settings) -> vendor_readiness;

/**
 * @brief The canonical, secret-free JSON of one vendor's configuration.
 *
 * This is the policy a provider launch is admitted under, projected at
 * startup like the command policy, so every ledger row names the exact
 * configuration it ran with (ADR-0065). A credential appears as its source
 * and variable name or file path, never its value (ADR-0067).
 */
[[nodiscard]] auto provider_policy_json(const config::provider_settings& settings) -> std::string;

/** @brief The ledger's entry name for one vendor: `provider.agent.<vendor>`. */
[[nodiscard]] auto provider_policy_entry(std::string_view vendor) -> std::string;

/** @brief Everything a vendor's handler needs beyond the activity itself. */
struct host_settings {
  config::provider_settings settings_;      /**< The vendor's configuration. */
  store::options            database_;      /**< Opened per attempt for ownership, workspace and ledger. */
  std::filesystem::path     attempts_root_; /**< Daemon-owned; each attempt gets a directory under it. */
  /**
   * @brief Daemon-owned directory each attempt's stdout transcript is staged in, as `<attempt id>.jsonl`.
   *
   * Scrubbed while streaming (decision 1152), so the file and its digest
   * never hold the credential. Empty stages none, and the result's
   * `transcript_artifact` is null.
   */
  std::filesystem::path     transcripts_root_{};
  std::string               policy_digest_;                              /**< Digest of the projected `provider_policy_json`. */
  std::chrono::milliseconds default_deadline_{std::chrono::minutes{30}}; /**< When neither request nor configuration sets one. */
  std::chrono::milliseconds termination_grace_{std::chrono::seconds{5}}; /**< SIGTERM to SIGKILL. */
  std::size_t               output_limit_{16U << 20U};                   /**< Transcript bytes retained. */
  /**
   * @brief The startup probe's verdict (tech spec D15). An unavailable vendor
   *   is still registered, so a workflow naming it gets a classified refusal
   *   rather than an unknown contract: `version_unsupported` when the CLI
   *   reported a version outside the range, `spawn_failed` when it reported
   *   none. Either way nothing is launched and no ledger row is written.
   */
  vendor_readiness readiness_{.available_ = true, .version_ = std::nullopt, .diagnostic_ = {}};
  /**
   * @brief Whether this vendor's reported usage may settle a token budget (ADR-0070).
   *
   * `providers.<vendor>.usage_trusted` when configured, otherwise whether the
   * version probe admitted the vendor. An untrusted vendor is refused
   * (`provider.usage_untrusted`) under a run token ceiling or a
   * `limits.token_limit` request, since nothing it reports could be settled.
   */
  bool usage_trusted_{false};
  /** @brief What runs the vendor; empty means the supervisor. A test seam (ADR-0072). */
  recorded_launch::runner run_{};
};

/**
 * @brief The per-attempt handler factory for one vendor's descriptor.
 *
 * Each attempt validates the request; resolves the run's owner from its
 * bundle admission and the workspace as that owner, so a workflow can reach
 * only its owner's workspaces; launches through the recorded launch (the
 * workspace lease, a `provider_agent` ledger row, the activity's cancellation
 * as the supervisor's stop); and returns the answer, session and usage, or
 * the attempt's class as the error.
 */
[[nodiscard]] auto extension_factory(host_settings settings) -> extension::activity_factory;

} // namespace centurion::provider

namespace centurion::provider {

/// Not exported: the refusal an HTTP status states, shared by the adapters.
auto blocked_by_status(std::int64_t status) -> std::optional<blocked_reason>;

} // namespace centurion::provider
