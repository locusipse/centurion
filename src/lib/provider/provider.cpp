/**
 * @file
 * @brief Implements the provider activity contract and request validation.
 * @see centurion.provider
 */
module centurion.provider;

import centurion.config;
import centurion.crypto;
import centurion.extension;
import centurion.store;
import etc.json;
import std;

namespace centurion::provider {
namespace {

constexpr std::array vendors{std::string_view{"claude"}, std::string_view{"codex"}, std::string_view{"fixture"}};

constexpr std::array request_keys{std::string_view{"vendor"},    std::string_view{"model"},    std::string_view{"brief"},
                                  std::string_view{"workspace"}, std::string_view{"deadline"}, std::string_view{"tool_access"},
                                  std::string_view{"limits"}};

constexpr std::array limit_keys{std::string_view{"token_limit"}};

/// The accepted input, as frozen text. Its digest, together with the
/// tool-access mapping, is the input schema digest.
constexpr std::string_view input_schema =
    R"json({"vendor":"string","model":"string?","brief":"string","workspace":"string","deadline":"duration?",)json"
    R"json("tool_access":"read-only|edit","limits":{"token_limit":"integer?"}?})json";

/// The produced result, as frozen text.
constexpr std::string_view result_schema =
    R"json({"final_text":"string","session_id":"string?","transcript_artifact":"string",)json"
    R"json("usage":{"input_tokens":"integer?","output_tokens":"integer?","cost_usd":"number?"}?})json";

auto member_of(const etc::json::object& object, std::string_view key) -> std::optional<etc::json::value> {
  for (const auto& member : object) {
    if (member.key_ == key) {
      return member.value_;
    }
  }
  return std::nullopt;
}

auto closed(const etc::json::object& object, std::span<const std::string_view> allowed, std::string_view context)
    -> std::expected<void, std::string> {
  std::vector<std::string_view> seen;
  for (const auto& member : object) {
    if (!std::ranges::contains(allowed, member.key_)) {
      return std::unexpected(std::format("unknown key '{}' in {}", member.key_, context));
    }
    if (std::ranges::contains(seen, member.key_)) {
      return std::unexpected(std::format("duplicate key '{}' in {}", member.key_, context));
    }
    seen.push_back(member.key_);
  }
  return {};
}

/// A string field: absent is `std::nullopt`, present but not a string is an error.
auto optional_string(const etc::json::object& object, std::string_view key)
    -> std::expected<std::optional<std::string>, std::string> {
  const auto value = member_of(object, key);
  if (!value) {
    return std::optional<std::string>{};
  }
  auto text = value->get<std::string>();
  if (!text) {
    return std::unexpected(std::format("'{}' must be a string", key));
  }
  return std::optional<std::string>{std::move(*text)};
}

auto required_string(const etc::json::object& object, std::string_view key) -> std::expected<std::string, std::string> {
  auto text = optional_string(object, key);
  if (!text) {
    return std::unexpected(text.error());
  }
  if (!*text) {
    return std::unexpected(std::format("'{}' is required", key));
  }
  if ((*text)->empty()) {
    return std::unexpected(std::format("'{}' must not be empty", key));
  }
  return std::move(**text);
}

/// The runtime-policy duration grammar: a positive integer with `ms` or `s`.
auto parse_deadline(std::string_view text) -> std::expected<std::chrono::milliseconds, std::string> {
  const bool milliseconds = text.ends_with("ms");
  if (!milliseconds && !text.ends_with("s")) {
    return std::unexpected(std::string{"'deadline' needs a unit suffix, e.g. \"900s\" or \"1500ms\""});
  }
  const auto    digits = text.substr(0, text.size() - (milliseconds ? 2U : 1U));
  std::uint64_t amount{};
  const auto [end, parse_error] = std::from_chars(digits.data(), digits.data() + digits.size(), amount);
  if (digits.empty() || parse_error != std::errc{} || end != digits.data() + digits.size() || amount == 0U ||
      amount > (milliseconds ? 86'400'000ULL : 86'400ULL)) {
    return std::unexpected(std::string{"'deadline' must be a positive duration of at most one day"});
  }
  return milliseconds ? std::chrono::milliseconds{amount} : std::chrono::milliseconds{amount * 1000U};
}

auto parse_limits(const etc::json::value& value) -> std::expected<std::optional<std::uint64_t>, std::string> {
  auto object = value.get_object();
  if (!object) {
    return std::unexpected(std::string{"'limits' must be an object"});
  }
  if (auto keys = closed(*object, limit_keys, "limits"); !keys) {
    return std::unexpected(keys.error());
  }
  const auto token_limit = member_of(*object, "token_limit");
  if (!token_limit) {
    return std::optional<std::uint64_t>{};
  }
  const auto number = token_limit->get<std::int64_t>();
  if (!number || *number <= 0) {
    return std::unexpected(std::string{"'limits.token_limit' must be a positive integer"});
  }
  return std::optional<std::uint64_t>{static_cast<std::uint64_t>(*number)};
}

/// Both mappings rendered canonically, for the input schema digest.
auto mapping_text() -> std::string {
  std::string text;
  for (const auto access : {tool_access::read_only, tool_access::edit}) {
    const auto mapping = mapping_for(access);
    text += std::format("{}:claude=", tool_access_name(access));
    for (const auto& tool : mapping.claude_allowed_tools_) {
      text += std::format("{},", tool);
    }
    text += std::format(";codex={}\n", mapping.codex_sandbox_);
  }
  return text;
}

} // namespace

auto known_vendor(std::string_view vendor) noexcept -> bool {
  return std::ranges::contains(vendors, vendor);
}

auto tool_access_name(tool_access access) noexcept -> std::string_view {
  return access == tool_access::edit ? "edit" : "read-only";
}

auto mapping_for(tool_access access) -> tool_access_mapping {
  // The read subset is shared, so `edit` can only ever ADD to what
  // `read-only` grants (task 6598 owns refining these lists).
  std::vector<std::string> tools{"Read", "Grep", "Glob"};
  if (access == tool_access::edit) {
    tools.insert(tools.end(), {"Edit", "Write"});
    return tool_access_mapping{.claude_allowed_tools_ = std::move(tools), .codex_sandbox_ = "workspace-write"};
  }
  return tool_access_mapping{.claude_allowed_tools_ = std::move(tools), .codex_sandbox_ = "read-only"};
}

auto parse_request(std::string_view descriptor_vendor, std::string_view input_json) -> std::expected<request, std::string> {
  auto document = etc::json::document::parse(input_json);
  if (!document) {
    return std::unexpected(std::string{"provider input is not valid JSON"});
  }
  auto object = document->root().get_object();
  if (!object) {
    return std::unexpected(std::string{"provider input must be a JSON object"});
  }
  if (auto keys = closed(*object, request_keys, "provider input"); !keys) {
    return std::unexpected(keys.error());
  }

  request parsed;
  auto    vendor = required_string(*object, "vendor");
  if (!vendor) {
    return std::unexpected(vendor.error());
  }
  if (*vendor != descriptor_vendor) {
    // The descriptor chose the vendor; the input restates it so a request is
    // self-describing, and must agree rather than silently redirect.
    return std::unexpected(std::format("'vendor' is '{}' but this is provider.agent.{}", *vendor, descriptor_vendor));
  }
  parsed.vendor_ = std::move(*vendor);

  auto brief = required_string(*object, "brief");
  if (!brief) {
    return std::unexpected(brief.error());
  }
  if (brief->contains('\0')) {
    return std::unexpected(std::string{"'brief' must not contain NUL"});
  }
  parsed.brief_ = std::move(*brief);

  auto workspace = required_string(*object, "workspace");
  if (!workspace) {
    return std::unexpected(workspace.error());
  }
  parsed.workspace_id_ = std::move(*workspace);

  auto access = required_string(*object, "tool_access");
  if (!access) {
    return std::unexpected(access.error());
  }
  if (*access == "edit") {
    parsed.tool_access_ = tool_access::edit;
  } else if (*access == "read-only") {
    parsed.tool_access_ = tool_access::read_only;
  } else {
    return std::unexpected(std::format("'tool_access' must be \"read-only\" or \"edit\", not \"{}\"", *access));
  }

  auto model = optional_string(*object, "model");
  if (!model) {
    return std::unexpected(model.error());
  }
  if (*model) {
    if ((*model)->empty() || (*model)->contains('\0')) {
      return std::unexpected(std::string{"'model' must be a non-empty string without NUL"});
    }
    parsed.model_ = std::move(**model);
  }

  auto deadline = optional_string(*object, "deadline");
  if (!deadline) {
    return std::unexpected(deadline.error());
  }
  if (*deadline) {
    auto parsed_deadline = parse_deadline(**deadline);
    if (!parsed_deadline) {
      return std::unexpected(parsed_deadline.error());
    }
    parsed.deadline_ = *parsed_deadline;
  }

  if (const auto limits = member_of(*object, "limits")) {
    auto token_limit = parse_limits(*limits);
    if (!token_limit) {
      return std::unexpected(token_limit.error());
    }
    parsed.token_limit_ = *token_limit;
  }
  return parsed;
}

auto descriptor(std::string_view vendor) -> std::expected<extension::activity_descriptor, std::string> {
  if (!known_vendor(vendor)) {
    return std::unexpected(std::format("no provider adapter exists for vendor '{}'", vendor));
  }
  return extension::activity_descriptor{
      .namespace_ = "provider",
      .name_      = std::format("agent.{}", vendor),
      // Freezes the adapter's parser behaviour for replay (tech spec D4):
      // there is no separate adapter version.
      .contract_version_     = 1,
      .input_schema_digest_  = crypto::sha256_hex(std::format("{}\n{}", input_schema, mapping_text())),
      .result_schema_digest_ = crypto::sha256_hex(result_schema),
      .result_nullable_      = false,
      // Launching an agent that may edit a workspace cannot be repeated
      // safely, and cannot be proven not to have started once spawned; its
      // recovery is the type-specific reconciler's (tech spec D7).
      .effect_                = store::activity_effect::at_most_once,
      .required_capabilities_ = {std::string(capability)},
      // The per-workspace lease serialises attempts on one workspace; this
      // bounds concurrent vendor processes across the host.
      .max_concurrent_attempts_ = 2,
  };
}

} // namespace centurion::provider
