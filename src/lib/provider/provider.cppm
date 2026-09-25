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

import centurion.config;
import centurion.exec;
import centurion.extension;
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
 * caller is the environment handed to the child (task 6599).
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

} // namespace centurion::provider
