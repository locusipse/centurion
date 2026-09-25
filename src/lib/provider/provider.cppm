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

} // namespace centurion::provider
