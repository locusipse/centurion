module centurion.capabilities.agent_contract;

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.capabilities.session_stdout;

namespace centurion::capabilities::agent_contract {
namespace {

namespace json = centurion::engine::json;

constexpr auto input_schema =
    R"({"type":"object","required":["vendor","prompt","model","effort","max_budget_usd","deadline_ms"],"additionalProperties":false,"properties":{"vendor":{"enum":["claude"]},"prompt":{"type":"string","minLength":1,"maxLength":65536},"model":{"type":"string","pattern":"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$"},"effort":{"enum":["low","medium","high","xhigh","max"]},"tools":{"type":"array","minItems":1,"maxItems":5,"uniqueItems":true,"items":{"enum":["Read","Grep","Glob","Edit","Write"]}},"schema":{"type":"object"},"system":{"type":"string","minLength":1,"maxLength":16384},"max_budget_usd":{"type":"number","exclusiveMinimum":0,"maximum":20},"deadline_ms":{"type":"integer","minimum":1000,"maximum":1500000}}})";
constexpr auto result_schema =
    R"({"type":"object","required":["outcome","vendor","implementation","permission_denials"],"additionalProperties":false,"properties":{"outcome":{"enum":["completed","blocked","vendor_failed","schema_unmet","invalid_stdout","output_limit","answer_limit","nonzero_exit","timed_out","cancelled","evidence_failure","launch_failure"]},"vendor":{"enum":["claude"]},"implementation":{"const":"agent.run/claude-headless@1"},"workspace":{"type":"object","required":["path","base_commit"],"additionalProperties":false,"properties":{"path":{"type":"string"},"base_commit":{"type":"string","pattern":"^[0-9a-f]{40}$"}}},"answer":{"type":"string"},"structured":{"type":"object"},"model":{"type":"string"},"session_id":{"type":"string"},"num_turns":{"type":"integer","minimum":0},"duration_ms":{"type":"integer","minimum":0},"usage":{"type":"object","additionalProperties":false,"properties":{"input_tokens":{"type":"integer","minimum":0},"output_tokens":{"type":"integer","minimum":0},"cache_read_tokens":{"type":"integer","minimum":0},"cache_write_tokens":{"type":"integer","minimum":0}}},"cost_usd":{"type":"number","minimum":0},"permission_denials":{"type":"array","maxItems":32,"items":{"type":"object","required":["tool_name"],"additionalProperties":false,"properties":{"tool_name":{"type":"string"}}}},"exit_code":{"type":"integer"},"reason":{"enum":["profile_unavailable","claude_not_found","claude_version","worktree_failed","worktree_mismatch"]},"recording":{"type":"string"},"recording_sha256":{"type":"string","pattern":"^[0-9a-f]{64}$"}}})";
constexpr auto limits_schema =
    R"({"type":"object","required":["repository","vendors","models","efforts","tools","max_budget_usd","max_deadline_ms"],"additionalProperties":false,"properties":{"repository":{"type":"string","maxLength":4096},"vendors":{"type":"array","minItems":1,"maxItems":1,"uniqueItems":true,"items":{"enum":["claude"]}},"models":{"type":"array","minItems":1,"maxItems":16,"uniqueItems":true,"items":{"type":"string","pattern":"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$"}},"efforts":{"type":"array","minItems":1,"maxItems":5,"uniqueItems":true,"items":{"enum":["low","medium","high","xhigh","max"]}},"tools":{"type":"array","minItems":1,"maxItems":5,"uniqueItems":true,"items":{"enum":["Read","Grep","Glob","Edit","Write"]}},"max_budget_usd":{"type":"number","exclusiveMinimum":0,"maximum":20},"max_deadline_ms":{"type":"integer","minimum":1000,"maximum":1500000}}})";

// Version 2. Version 1's three schemas above never change.
constexpr auto input_schema_v2 =
    R"({"type":"object","required":["vendor","prompt","model","effort","deadline_ms"],"additionalProperties":false,"properties":{"vendor":{"enum":["claude","codex"]},"prompt":{"type":"string","minLength":1,"maxLength":65536},"model":{"type":"string","pattern":"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$"},"effort":{"enum":["low","medium","high","xhigh","max"]},"tools":{"type":"array","minItems":1,"maxItems":5,"uniqueItems":true,"items":{"enum":["Read","Grep","Glob","Edit","Write"]}},"schema":{"type":"object"},"system":{"type":"string","minLength":1,"maxLength":16384},"max_budget_usd":{"type":"number","exclusiveMinimum":0,"maximum":20},"deadline_ms":{"type":"integer","minimum":1000,"maximum":1500000},"commands":{"type":"boolean"}}})";
constexpr auto result_schema_v2 =
    R"({"type":"object","required":["outcome","vendor","implementation","permission_denials","commands","commands_truncated"],"additionalProperties":false,"properties":{"outcome":{"enum":["completed","blocked","vendor_failed","schema_unmet","invalid_stdout","output_limit","answer_limit","nonzero_exit","timed_out","cancelled","evidence_failure","launch_failure"]},"vendor":{"enum":["claude","codex"]},"implementation":{"enum":["agent.run/claude-headless@2","agent.run/codex-exec@1"]},"workspace":{"type":"object","required":["path","base_commit"],"additionalProperties":false,"properties":{"path":{"type":"string"},"base_commit":{"type":"string","pattern":"^[0-9a-f]{40}$"}}},"answer":{"type":"string"},"structured":{"type":"object"},"model":{"type":"string"},"session_id":{"type":"string"},"num_turns":{"type":"integer","minimum":0},"duration_ms":{"type":"integer","minimum":0},"usage":{"type":"object","additionalProperties":false,"properties":{"input_tokens":{"type":"integer","minimum":0},"output_tokens":{"type":"integer","minimum":0},"cache_read_tokens":{"type":"integer","minimum":0},"cache_write_tokens":{"type":"integer","minimum":0}}},"cost_usd":{"type":"number","minimum":0},"permission_denials":{"type":"array","maxItems":32,"items":{"type":"object","required":["tool_name"],"additionalProperties":false,"properties":{"tool_name":{"type":"string"},"target":{"type":"string","maxLength":512}}}},"exit_code":{"type":"integer"},"reason":{"enum":["profile_unavailable","claude_not_found","claude_version","worktree_failed","worktree_mismatch","codex_not_found","codex_version","codex_unbounded"]},"recording":{"type":"string"},"recording_sha256":{"type":"string","pattern":"^[0-9a-f]{64}$"},"commands":{"type":"array","maxItems":64,"items":{"type":"object","required":["command","exit_code","status"],"additionalProperties":false,"properties":{"command":{"type":"string","maxLength":512},"exit_code":{"type":["integer","null"]},"status":{"enum":["ran","denied","failed"]}}}},"commands_truncated":{"type":"boolean"},"commands_sandbox_only":{"const":true},"tool_directories":{"type":"array","maxItems":16,"items":{"type":"string"}},"tools":{"type":"array","maxItems":128,"items":{"type":"object","required":["tool","status"],"additionalProperties":false,"properties":{"tool":{"type":"string"},"target":{"type":"string","maxLength":512},"status":{"enum":["ran","denied","failed"]}}}},"tools_truncated":{"type":"boolean"},"stream":{"type":"string"},"stream_sha256":{"type":"string","pattern":"^[0-9a-f]{64}$"}}})";
constexpr auto limits_schema_v2 =
    R"({"type":"object","required":["repository","vendors","models","efforts","tools","max_deadline_ms"],"additionalProperties":false,"properties":{"repository":{"type":"string","maxLength":4096},"vendors":{"type":"array","minItems":1,"maxItems":2,"uniqueItems":true,"items":{"enum":["claude","codex"]}},"models":{"type":"object","minProperties":1,"additionalProperties":false,"properties":{"claude":{"type":"array","minItems":1,"maxItems":16,"uniqueItems":true,"items":{"type":"string","pattern":"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$"}},"codex":{"type":"array","minItems":1,"maxItems":16,"uniqueItems":true,"items":{"type":"string","pattern":"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$"}}}},"efforts":{"type":"object","minProperties":1,"additionalProperties":false,"properties":{"claude":{"type":"array","minItems":1,"maxItems":5,"uniqueItems":true,"items":{"enum":["low","medium","high","xhigh","max"]}},"codex":{"type":"array","minItems":1,"maxItems":5,"uniqueItems":true,"items":{"enum":["low","medium","high","xhigh","max"]}}}},"tools":{"type":"array","minItems":1,"maxItems":5,"uniqueItems":true,"items":{"enum":["Read","Grep","Glob","Edit","Write"]}},"max_budget_usd":{"type":"number","exclusiveMinimum":0,"maximum":20},"max_deadline_ms":{"type":"integer","minimum":1000,"maximum":1500000},"commands":{"type":"object","minProperties":1,"additionalProperties":false,"properties":{"claude":{"type":"object","required":["prefixes"],"additionalProperties":false,"properties":{"prefixes":{"type":"array","minItems":1,"maxItems":32,"items":{"type":"array","minItems":1,"maxItems":8,"items":{"type":"string","pattern":"^[A-Za-z0-9._/=:@+-]{1,128}$"}}},"max_command_ms":{"type":"integer","minimum":1000,"maximum":1500000}}},"codex":{"type":"object","required":["any_in_sandbox"],"additionalProperties":false,"properties":{"any_in_sandbox":{"const":true}}}}},"max_run_tokens":{"type":"object","required":["codex"],"additionalProperties":false,"properties":{"codex":{"type":"integer","minimum":1,"maximum":1000000000}}}}})";

// Version 3: version 2 plus the input's `isolation`, the result workspace's `isolated`, `kept`, `head_commit` and `ref`,
// and the grant's `isolated_worktrees` and `read_dirs`. Versions 1 and 2 above never change.
constexpr auto input_schema_v3 =
    R"({"type":"object","required":["vendor","prompt","model","effort","deadline_ms"],"additionalProperties":false,"properties":{"vendor":{"enum":["claude","codex"]},"prompt":{"type":"string","minLength":1,"maxLength":65536},"model":{"type":"string","pattern":"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$"},"effort":{"enum":["low","medium","high","xhigh","max"]},"tools":{"type":"array","minItems":1,"maxItems":5,"uniqueItems":true,"items":{"enum":["Read","Grep","Glob","Edit","Write"]}},"schema":{"type":"object"},"system":{"type":"string","minLength":1,"maxLength":16384},"max_budget_usd":{"type":"number","exclusiveMinimum":0,"maximum":20},"deadline_ms":{"type":"integer","minimum":1000,"maximum":1500000},"commands":{"type":"boolean"},"isolation":{"enum":["worktree"]}}})";
constexpr auto result_schema_v3 =
    R"({"type":"object","required":["outcome","vendor","implementation","permission_denials","commands","commands_truncated"],"additionalProperties":false,"properties":{"outcome":{"enum":["completed","blocked","vendor_failed","schema_unmet","invalid_stdout","output_limit","answer_limit","nonzero_exit","timed_out","cancelled","evidence_failure","launch_failure"]},"vendor":{"enum":["claude","codex"]},"implementation":{"enum":["agent.run/claude-headless@2","agent.run/codex-exec@1"]},"workspace":{"type":"object","required":["path","base_commit"],"additionalProperties":false,"properties":{"path":{"type":"string"},"base_commit":{"type":"string","pattern":"^[0-9a-f]{40}$"},"isolated":{"const":true},"kept":{"type":"boolean"},"head_commit":{"type":"string","pattern":"^[0-9a-f]{40}$"},"ref":{"type":"string","maxLength":256},"store":{"type":"string"}}},"answer":{"type":"string"},"structured":{"type":"object"},"model":{"type":"string"},"session_id":{"type":"string"},"num_turns":{"type":"integer","minimum":0},"duration_ms":{"type":"integer","minimum":0},"usage":{"type":"object","additionalProperties":false,"properties":{"input_tokens":{"type":"integer","minimum":0},"output_tokens":{"type":"integer","minimum":0},"cache_read_tokens":{"type":"integer","minimum":0},"cache_write_tokens":{"type":"integer","minimum":0}}},"cost_usd":{"type":"number","minimum":0},"permission_denials":{"type":"array","maxItems":32,"items":{"type":"object","required":["tool_name"],"additionalProperties":false,"properties":{"tool_name":{"type":"string"},"target":{"type":"string","maxLength":512}}}},"exit_code":{"type":"integer"},"reason":{"enum":["profile_unavailable","claude_not_found","claude_version","worktree_failed","worktree_mismatch","codex_not_found","codex_version","codex_unbounded"]},"recording":{"type":"string"},"recording_sha256":{"type":"string","pattern":"^[0-9a-f]{64}$"},"commands":{"type":"array","maxItems":64,"items":{"type":"object","required":["command","exit_code","status"],"additionalProperties":false,"properties":{"command":{"type":"string","maxLength":512},"exit_code":{"type":["integer","null"]},"status":{"enum":["ran","denied","failed"]}}}},"commands_truncated":{"type":"boolean"},"commands_sandbox_only":{"const":true},"tool_directories":{"type":"array","maxItems":16,"items":{"type":"string"}},"tools":{"type":"array","maxItems":128,"items":{"type":"object","required":["tool","status"],"additionalProperties":false,"properties":{"tool":{"type":"string"},"target":{"type":"string","maxLength":512},"status":{"enum":["ran","denied","failed"]}}}},"tools_truncated":{"type":"boolean"},"stream":{"type":"string"},"stream_sha256":{"type":"string","pattern":"^[0-9a-f]{64}$"}}})";
constexpr auto limits_schema_v3 =
    R"({"type":"object","required":["repository","vendors","models","efforts","tools","max_deadline_ms"],"additionalProperties":false,"properties":{"repository":{"type":"string","maxLength":4096},"vendors":{"type":"array","minItems":1,"maxItems":2,"uniqueItems":true,"items":{"enum":["claude","codex"]}},"models":{"type":"object","minProperties":1,"additionalProperties":false,"properties":{"claude":{"type":"array","minItems":1,"maxItems":16,"uniqueItems":true,"items":{"type":"string","pattern":"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$"}},"codex":{"type":"array","minItems":1,"maxItems":16,"uniqueItems":true,"items":{"type":"string","pattern":"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$"}}}},"efforts":{"type":"object","minProperties":1,"additionalProperties":false,"properties":{"claude":{"type":"array","minItems":1,"maxItems":5,"uniqueItems":true,"items":{"enum":["low","medium","high","xhigh","max"]}},"codex":{"type":"array","minItems":1,"maxItems":5,"uniqueItems":true,"items":{"enum":["low","medium","high","xhigh","max"]}}}},"tools":{"type":"array","minItems":1,"maxItems":5,"uniqueItems":true,"items":{"enum":["Read","Grep","Glob","Edit","Write"]}},"max_budget_usd":{"type":"number","exclusiveMinimum":0,"maximum":20},"max_deadline_ms":{"type":"integer","minimum":1000,"maximum":1500000},"commands":{"type":"object","minProperties":1,"additionalProperties":false,"properties":{"claude":{"type":"object","required":["prefixes"],"additionalProperties":false,"properties":{"prefixes":{"type":"array","minItems":1,"maxItems":32,"items":{"type":"array","minItems":1,"maxItems":8,"items":{"type":"string","pattern":"^[A-Za-z0-9._/=:@+-]{1,128}$"}}},"max_command_ms":{"type":"integer","minimum":1000,"maximum":1500000}}},"codex":{"type":"object","required":["any_in_sandbox"],"additionalProperties":false,"properties":{"any_in_sandbox":{"const":true}}}}},"max_run_tokens":{"type":"object","required":["codex"],"additionalProperties":false,"properties":{"codex":{"type":"integer","minimum":1,"maximum":1000000000}}},"isolated_worktrees":{"type":"integer","minimum":0,"maximum":64},"read_dirs":{"type":"array","minItems":1,"maxItems":8,"uniqueItems":true,"items":{"type":"string","maxLength":4096}}}})";

constexpr std::array<std::string_view, 2>  known_vendors{"claude", "codex"};
constexpr std::array<std::string_view, 11> strict_keywords{
    "type", "properties", "required", "additionalProperties", "items", "enum", "const", "anyOf", "description", "$defs", "$ref"};

constexpr std::array<std::string_view, 5> efforts{"low", "medium", "high", "xhigh", "max"};
constexpr std::array<std::string_view, 5> known_tools{"Read", "Grep", "Glob", "Edit", "Write"};
constexpr std::array<std::string_view, 3> default_tools{"Read", "Grep", "Glob"};

template <typename T, std::size_t N> [[nodiscard]] auto among(std::array<T, N> const& set, std::string_view text) -> bool {
  return std::ranges::find(set, text) != set.end();
}

[[nodiscard]] auto contains(std::vector<std::string> const& set, std::string_view text) -> bool {
  return std::ranges::find(set, text) != set.end();
}

[[nodiscard]] auto utf8_valid(std::string_view text) -> bool {
  std::size_t i = 0;
  while (i < text.size()) {
    auto const    lead   = static_cast<unsigned char>(text[i]);
    std::size_t   length = 0;
    std::uint32_t point  = 0;
    if (lead < 0x80) {
      length = 1;
      point  = lead;
    } else if (lead >= 0xC2 && lead <= 0xDF) {
      length = 2;
      point  = lead & 0x1FU;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
      length = 3;
      point  = lead & 0x0FU;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
      length = 4;
      point  = lead & 0x07U;
    } else {
      return false;
    }
    if (i + length > text.size()) {
      return false;
    }
    for (std::size_t k = 1; k < length; ++k) {
      auto const next = static_cast<unsigned char>(text[i + k]);
      if ((next & 0xC0U) != 0x80U) {
        return false;
      }
      point = (point << 6U) | (next & 0x3FU);
    }
    if ((length == 3 && point < 0x800) || (length == 4 && (point < 0x10000 || point > 0x10FFFF)) ||
        (point >= 0xD800 && point <= 0xDFFF)) {
      return false;
    }
    i += length;
  }
  return true;
}

[[nodiscard]] auto text_valid(std::string_view text, std::size_t most) -> bool {
  return !text.empty() && text.size() <= most && text.find('\0') == std::string_view::npos && utf8_valid(text);
}

[[nodiscard]] auto model_valid(std::string_view model) -> bool {
  auto const alnum = [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'); };
  return !model.empty() && model.size() <= max_model_chars && alnum(model.front()) &&
         std::ranges::all_of(model, [&](char ch) { return alnum(ch) || ch == '.' || ch == '_' || ch == '-'; });
}

[[nodiscard]] auto integer(json::value value) -> std::optional<std::uint64_t> {
  if (value.type() != json::value_type::signed_integer && value.type() != json::value_type::unsigned_integer) {
    return std::nullopt;
  }
  auto const number = value.get<std::uint64_t>();
  return number ? std::optional{*number} : std::nullopt;
}

[[nodiscard]] auto number(json::value value) -> std::optional<double> {
  auto const parsed = value.get<double>();
  return parsed && std::isfinite(*parsed) ? std::optional{*parsed} : std::nullopt;
}

template <typename T> [[nodiscard]] auto member(json::value object, std::string_view key) -> std::optional<T> {
  auto const found = object.at_key(key).and_then([](json::value value) { return value.get<T>(); });
  return found ? std::optional{*found} : std::nullopt;
}

// An object holds each key once, so a closed check compares its keys to the allowed set.
[[nodiscard]] auto closed(json::value root, std::span<std::string_view const> allowed) -> bool {
  auto const object = root.get_object();
  if (!object) {
    return false;
  }
  for (auto const entry : *object) {
    if (std::ranges::find(allowed, entry.key_) == allowed.end()) {
      return false;
    }
  }
  return true;
}

// A non-empty array of unique strings, each accepted by @p accept and at most @p most long.
template <typename Accept>
[[nodiscard]] auto string_set(json::value value, std::size_t most, Accept accept) -> std::optional<std::vector<std::string>> {
  auto const array = value.get_array();
  if (!array || array->size() == 0 || array->size() > most) {
    return std::nullopt;
  }
  auto out = std::vector<std::string>{};
  for (auto const element : *array) {
    auto const text = element.template get<std::string_view>();
    if (!text || !accept(*text) || contains(out, *text)) {
      return std::nullopt;
    }
    out.emplace_back(*text);
  }
  return out;
}

[[nodiscard]] auto fixed(std::string_view text) -> std::unexpected<std::string> {
  return std::unexpected{std::string{text}};
}

[[nodiscard]] auto digest(std::string_view text) -> std::string {
  return engine::crypto::sha256_hex(text);
}

[[nodiscard]] auto fixed_decimal(double value) -> std::string {
  auto       buffer = std::array<char, 512>{};
  auto const end    = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value, std::chars_format::fixed);
  return std::string{buffer.data(), end.ptr};
}

} // namespace

/// @cond implementation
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
  return digest(input_schema);
}
auto result_schema_sha256() -> std::string {
  return digest(result_schema);
}
auto limits_schema_sha256() -> std::string {
  return digest(limits_schema);
}
auto input_schema_v2_json() -> std::string_view {
  return input_schema_v2;
}
auto result_schema_v2_json() -> std::string_view {
  return result_schema_v2;
}
auto limits_schema_v2_json() -> std::string_view {
  return limits_schema_v2;
}
auto input_schema_v2_sha256() -> std::string {
  return digest(input_schema_v2);
}
auto result_schema_v2_sha256() -> std::string {
  return digest(result_schema_v2);
}
auto limits_schema_v2_sha256() -> std::string {
  return digest(limits_schema_v2);
}

auto input_schema_v3_json() -> std::string_view {
  return input_schema_v3;
}
auto result_schema_v3_json() -> std::string_view {
  return result_schema_v3;
}
auto limits_schema_v3_json() -> std::string_view {
  return limits_schema_v3;
}
auto input_schema_v3_sha256() -> std::string {
  return digest(input_schema_v3);
}
auto result_schema_v3_sha256() -> std::string {
  return digest(result_schema_v3);
}
auto limits_schema_v3_sha256() -> std::string {
  return digest(limits_schema_v3);
}

auto capability_input_schema_json() -> std::string {
  // Version 2's and version 3's input as the capability sees them: the activity's code has added `contract`.
  auto const with_contract = [](std::string_view schema, int contract) {
    auto text = std::string{schema};
    text.replace(text.find(R"("required":[)") + 12, 0, R"("contract",)");
    text.replace(text.find(R"("properties":{)") + 14, 0, std::format(R"("contract":{{"const":{}}},)", contract));
    return text;
  };
  return std::format(R"({{"anyOf":[{},{},{}]}})", input_schema, with_contract(input_schema_v2, 2),
                     with_contract(input_schema_v3, 3));
}
auto capability_result_schema_json() -> std::string {
  return std::format(R"({{"anyOf":[{},{},{}]}})", result_schema, result_schema_v2, result_schema_v3);
}
auto capability_limits_schema_json() -> std::string {
  return std::format(R"({{"anyOf":[{},{},{}]}})", limits_schema, limits_schema_v2, limits_schema_v3);
}

auto for_vendor(vendor_lists const& lists, std::string_view vendor) -> std::vector<std::string> const& {
  static auto const none = std::vector<std::string>{};
  auto const        it   = std::ranges::find(lists, vendor, &vendor_lists::value_type::first);
  return it == lists.end() ? none : it->second;
}

auto repository_path(std::string_view text) -> std::expected<std::string, std::string> {
  if (text.empty() || text.size() > max_repository_len ||
      std::ranges::any_of(text, [](char ch) { return static_cast<unsigned char>(ch) < 0x20 || ch == 0x7F; }) ||
      !utf8_valid(text)) {
    return fixed("repository must be a path string");
  }
  auto const path = std::filesystem::path{text};
  if (!path.is_absolute() || !path.has_filename() || path.lexically_normal().native() != path.native() ||
      std::ranges::any_of(path, [](std::filesystem::path const& part) { return part == ".." || part == "."; })) {
    return fixed("repository must be an absolute, normalized path");
  }
  return std::string{text};
}

/// @endcond

namespace {

// Version 1's limits, exactly as version 1 checks them, normalized to version 2's shape.
auto limits_v1(json::value root) -> std::expected<limits, std::string> {
  constexpr auto keys =
      std::array<std::string_view, 7>{"repository", "vendors", "models", "efforts", "tools", "max_budget_usd", "max_deadline_ms"};
  if (!closed(root, keys) || std::ranges::any_of(keys, [&](std::string_view key) { return !root.at_key(key); })) {
    return fixed("limits must have exactly repository, vendors, models, efforts, tools, max_budget_usd and max_deadline_ms");
  }

  auto       granted    = limits{};
  auto const repository = member<std::string_view>(root, "repository");
  if (!repository) {
    return fixed("repository must be a path string");
  }
  auto path = repository_path(*repository);
  if (!path) {
    return std::unexpected{std::move(path.error())};
  }
  granted.repository_ = std::move(*path);

  auto vendors = string_set(*root.at_key("vendors"), 1, [](std::string_view text) { return text == "claude"; });
  if (!vendors) {
    return fixed("vendors must be [\"claude\"]");
  }
  granted.vendors_ = std::move(*vendors);
  auto models      = string_set(*root.at_key("models"), max_models, model_valid);
  if (!models) {
    return fixed("models must be 1 to 16 unique model names");
  }
  granted.models_.emplace_back("claude", std::move(*models));
  auto levels = string_set(*root.at_key("efforts"), efforts.size(), [](std::string_view text) { return among(efforts, text); });
  if (!levels) {
    return fixed("efforts must be unique levels from low, medium, high, xhigh and max");
  }
  granted.efforts_.emplace_back("claude", std::move(*levels));
  auto tools =
      string_set(*root.at_key("tools"), known_tools.size(), [](std::string_view text) { return among(known_tools, text); });
  if (!tools) {
    return fixed("tools must be unique tools from Read, Grep, Glob, Edit and Write");
  }
  granted.tools_ = std::move(*tools);

  auto const budget = number(*root.at_key("max_budget_usd"));
  if (!budget || !(*budget > 0.0) || *budget > max_budget_usd) {
    return fixed("max_budget_usd must be above 0 and at most 20");
  }
  granted.max_budget_usd_ = *budget;
  auto const deadline     = integer(*root.at_key("max_deadline_ms"));
  if (!deadline || *deadline < min_deadline_ms || *deadline > max_deadline_ms) {
    return fixed("max_deadline_ms must be from 1000 to 1500000");
  }
  granted.max_deadline_ms_ = *deadline;
  granted.shape_           = 1;
  return granted;
}

[[nodiscard]] auto prefix_token_valid(std::string_view token) -> bool {
  return !token.empty() && token.size() <= max_prefix_token_chars && std::ranges::all_of(token, [](char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' ||
           ch == '/' || ch == '=' || ch == ':' || ch == '@' || ch == '+' || ch == '-';
  });
}

// An object keyed by exactly the granted vendors, each value a list that `read` accepts.
template <typename Read>
[[nodiscard]] auto keyed_by_vendor(json::value value, std::vector<std::string> const& vendors, Read read)
    -> std::optional<vendor_lists> {
  auto const object = value.get_object();
  if (!object || object->size() != vendors.size()) {
    return std::nullopt;
  }
  auto out = vendor_lists{};
  for (auto const& vendor : vendors) {
    auto list = value.at_key(vendor).transform(read);
    if (!list || !*list) {
      return std::nullopt;
    }
    out.emplace_back(vendor, std::move(**list));
  }
  return out;
}

[[nodiscard]] auto claude_commands_of(json::value value) -> std::expected<claude_commands, std::string> {
  constexpr auto keys     = std::array<std::string_view, 2>{"prefixes", "max_command_ms"};
  auto const     bad      = "commands.claude must be {prefixes, max_command_ms}: 1 to 32 prefixes of 1 to 8 tokens of "
                            "[A-Za-z0-9._/=:@+-], and a timeout from 1000 to 1500000";
  auto const     prefixes = value.at_key("prefixes").and_then([](json::value v) { return v.get_array(); });
  if (!closed(value, keys) || !prefixes || prefixes->size() == 0 || prefixes->size() > max_command_prefixes) {
    return fixed(bad);
  }
  auto out = claude_commands{};
  for (auto const prefix : *prefixes) {
    auto const tokens = prefix.get_array();
    if (!tokens || tokens->size() == 0 || tokens->size() > max_prefix_tokens) {
      return fixed(bad);
    }
    auto& argv = out.prefixes_.emplace_back();
    for (auto const token : *tokens) {
      auto const text = token.get<std::string_view>();
      if (!text || !prefix_token_valid(*text)) {
        return fixed(bad);
      }
      argv.emplace_back(*text);
    }
  }
  if (auto const timeout = value.at_key("max_command_ms")) {
    auto const ms = integer(*timeout);
    if (!ms || *ms < min_command_ms || *ms > max_command_ms) {
      return fixed(bad);
    }
    out.max_command_ms_ = *ms;
  }
  return out;
}

// True when @p inner is @p outer or a path below it, compared by whole components.
auto within(std::filesystem::path const& inner, std::filesystem::path const& outer) -> bool {
  auto [stop, at] = std::ranges::mismatch(outer, inner);
  return stop == outer.end();
}

// A grant's `read_dirs`: 1 to 8 unique absolute, normalized paths, none inside the repository and none holding it.
auto read_dirs_of(json::value value, std::string const& repository) -> std::expected<std::vector<std::string>, std::string> {
  constexpr auto bad   = std::string_view{"read_dirs must be 1 to 8 unique absolute, normalized directory paths, none inside "
                                          "the repository and none holding it"};
  auto const     items = value.get_array();
  if (!items || items->size() == 0 || items->size() > max_read_dirs) {
    return fixed(bad);
  }
  auto dirs = std::vector<std::string>{};
  for (auto const item : *items) {
    auto const text = item.get<std::string_view>();
    if (!text || !repository_path(*text) || std::ranges::contains(dirs, *text)) {
      return fixed(bad);
    }
    auto const path = std::filesystem::path{*text};
    auto const repo = std::filesystem::path{repository};
    if (within(path, repo) || within(repo, path)) {
      return fixed(bad);
    }
    dirs.emplace_back(*text);
  }
  return dirs;
}

// Version 2's limits.
auto limits_v2(json::value root) -> std::expected<limits, std::string> {
  constexpr auto keys =
      std::array<std::string_view, 11>{"repository",     "vendors",         "models",   "efforts",        "tools",
                                       "max_budget_usd", "max_deadline_ms", "commands", "max_run_tokens", "isolated_worktrees",
                                       "read_dirs"};
  constexpr auto required =
      std::array<std::string_view, 6>{"repository", "vendors", "models", "efforts", "tools", "max_deadline_ms"};
  if (!closed(root, keys) || std::ranges::any_of(required, [&](std::string_view key) { return !root.at_key(key); })) {
    return fixed("limits must have repository, vendors, models, efforts, tools and max_deadline_ms, and may have "
                 "max_budget_usd, commands, max_run_tokens, isolated_worktrees and read_dirs");
  }
  auto       granted    = limits{};
  auto const repository = member<std::string_view>(root, "repository");
  if (!repository) {
    return fixed("repository must be a path string");
  }
  auto path = repository_path(*repository);
  if (!path) {
    return std::unexpected{std::move(path.error())};
  }
  granted.repository_ = std::move(*path);

  auto vendors =
      string_set(*root.at_key("vendors"), known_vendors.size(), [](std::string_view text) { return among(known_vendors, text); });
  if (!vendors) {
    return fixed("vendors must be 1 or 2 unique vendors from claude and codex");
  }
  granted.vendors_  = std::move(*vendors);
  auto const claude = contains(granted.vendors_, "claude");
  auto const codex  = contains(granted.vendors_, "codex");

  auto models = keyed_by_vendor(*root.at_key("models"), granted.vendors_,
                                [](json::value v) { return string_set(v, max_models, model_valid); });
  if (!models) {
    return fixed("models must be an object keyed by exactly the granted vendors, each 1 to 16 unique model names");
  }
  granted.models_ = std::move(*models);
  auto levels     = keyed_by_vendor(*root.at_key("efforts"), granted.vendors_, [](json::value v) {
    return string_set(v, efforts.size(), [](std::string_view text) { return among(efforts, text); });
  });
  if (!levels) {
    return fixed("efforts must be an object keyed by exactly the granted vendors, each unique levels from low, medium, "
                 "high, xhigh and max");
  }
  granted.efforts_ = std::move(*levels);
  auto tools =
      string_set(*root.at_key("tools"), known_tools.size(), [](std::string_view text) { return among(known_tools, text); });
  if (!tools) {
    return fixed("tools must be unique tools from Read, Grep, Glob, Edit and Write");
  }
  granted.tools_ = std::move(*tools);

  auto const budget_value = root.at_key("max_budget_usd");
  if (claude != budget_value.has_value()) {
    return fixed("max_budget_usd is required when claude is granted and refused when it is not");
  }
  if (budget_value) {
    auto const budget = number(*budget_value);
    if (!budget || !(*budget > 0.0) || *budget > max_budget_usd) {
      return fixed("max_budget_usd must be above 0 and at most 20");
    }
    granted.max_budget_usd_ = *budget;
  }
  auto const deadline = integer(*root.at_key("max_deadline_ms"));
  if (!deadline || *deadline < min_deadline_ms || *deadline > max_deadline_ms) {
    return fixed("max_deadline_ms must be from 1000 to 1500000");
  }
  granted.max_deadline_ms_ = *deadline;

  if (auto const commands = root.at_key("commands")) {
    constexpr auto vendor_keys = std::array<std::string_view, 2>{"claude", "codex"};
    auto const     object      = commands->get_object();
    if (!object || object->size() == 0 || !closed(*commands, vendor_keys)) {
      return fixed("commands must be an object keyed by claude or codex");
    }
    for (auto const entry : *object) {
      if (!contains(granted.vendors_, entry.key_)) {
        return fixed("commands names a vendor that is not granted");
      }
    }
    if (auto const entry = commands->at_key("claude")) {
      auto read = claude_commands_of(*entry);
      if (!read) {
        return std::unexpected{std::move(read.error())};
      }
      granted.claude_commands_ = std::move(*read);
    }
    if (auto const entry = commands->at_key("codex")) {
      constexpr auto codex_keys = std::array<std::string_view, 1>{"any_in_sandbox"};
      if (!closed(*entry, codex_keys) || member<bool>(*entry, "any_in_sandbox") != true) {
        return fixed("commands.codex must be {\"any_in_sandbox\":true}");
      }
      granted.codex_commands_ = true;
    }
  }
  if (auto const ceiling = root.at_key("max_run_tokens")) {
    constexpr auto ceiling_keys = std::array<std::string_view, 1>{"codex"};
    auto const     tokens       = ceiling->at_key("codex").transform([](json::value v) { return integer(v); });
    if (!codex || !closed(*ceiling, ceiling_keys) || !tokens || !*tokens || **tokens == 0 || **tokens > max_run_tokens) {
      return fixed("max_run_tokens must be {\"codex\": 1 to 1000000000}, with codex granted");
    }
    granted.codex_max_run_tokens_ = **tokens;
  }
  granted.shape_ = 2;
  // Version 3's grant: how many isolated worktrees one root run may make.
  if (auto const isolated = root.at_key("isolated_worktrees")) {
    auto const count = integer(*isolated);
    if (!count || *count > max_isolated_worktrees) {
      return fixed("isolated_worktrees must be an integer from 0 to 64");
    }
    granted.isolated_worktrees_ = static_cast<std::uint32_t>(*count);
    granted.shape_              = 3;
  }
  // Version 3's grant: directories the calls may read and never write.
  if (auto const dirs = root.at_key("read_dirs")) {
    auto read = read_dirs_of(*dirs, granted.repository_);
    if (!read) {
      return std::unexpected{std::move(read.error())};
    }
    granted.read_dirs_ = std::move(*read);
    granted.shape_     = 3;
  }
  return granted;
}

} // namespace

/// @cond implementation
auto validate_limits(std::string_view limits_json) -> std::expected<limits, std::string> {
  if (limits_json.empty() || limits_json.size() > max_input_bytes) {
    return fixed("limits are empty or too large");
  }
  auto const document = session_stdout::strict_object(limits_json);
  if (!document) {
    return fixed("limits are not one JSON object with unique keys");
  }
  // Version 2 keys models (and efforts) by vendor; any other `models` is version 1's, checked by version 1's rules, so a
  // flat list with codex, or with a version 2 key, is refused.
  auto const root   = document->root();
  auto const models = root.at_key("models");
  return models && models->type() == json::value_type::object ? limits_v2(root) : limits_v1(root);
}

auto verify_repository(std::filesystem::path const& repository) -> std::expected<void, std::string> {
  auto       error = std::error_code{};
  auto const real  = std::filesystem::canonical(repository, error);
  if (error || real.native() != repository.native()) {
    return fixed("repository does not exist or is not its own real path");
  }
  if (!std::filesystem::is_directory(real, error) || error || !std::filesystem::exists(real / ".git", error) || error) {
    return fixed("repository is not a non-bare git work tree");
  }
  return {};
}

/// @endcond

namespace {

// Version 1's input rules, unchanged, against the normalized limits: only Claude's models and efforts count.
auto input_v1(json::value root, limits const& granted) -> std::expected<input, std::string> {
  constexpr auto keys = std::array<std::string_view, 9>{"vendor", "prompt", "model",          "effort",     "tools",
                                                        "schema", "system", "max_budget_usd", "deadline_ms"};
  if (!closed(root, keys)) {
    return fixed("input has an unknown field");
  }

  auto       call   = input{};
  auto const vendor = member<std::string_view>(root, "vendor");
  if (!vendor || *vendor != "claude" || !contains(granted.vendors_, *vendor)) {
    return fixed("vendor must be claude and granted");
  }
  call.vendor_ = *vendor;

  auto const prompt = member<std::string_view>(root, "prompt");
  if (!prompt || !text_valid(*prompt, max_prompt_bytes)) {
    return fixed("prompt must be 1 to 65536 bytes of UTF-8 without NUL");
  }
  call.prompt_ = *prompt;

  auto const model = member<std::string_view>(root, "model");
  if (!model || !model_valid(*model)) {
    return fixed("model must be a model name of at most 64 characters");
  }
  if (!contains(for_vendor(granted.models_, "claude"), *model)) {
    return fixed("model is not granted");
  }
  call.model_ = *model;

  auto const effort = member<std::string_view>(root, "effort");
  if (!effort || !among(efforts, *effort)) {
    return fixed("effort must be low, medium, high, xhigh or max");
  }
  if (!contains(for_vendor(granted.efforts_, "claude"), *effort)) {
    return fixed("effort is not granted");
  }
  call.effort_ = *effort;

  if (auto const tools = root.at_key("tools")) {
    auto selected = string_set(*tools, known_tools.size(), [](std::string_view text) { return among(known_tools, text); });
    if (!selected) {
      return fixed("tools must be 1 to 5 unique tools from Read, Grep, Glob, Edit and Write");
    }
    call.tools_ = std::move(*selected);
  } else {
    call.tools_.assign(default_tools.begin(), default_tools.end());
  }
  if (!std::ranges::all_of(call.tools_, [&](std::string const& tool) { return contains(granted.tools_, tool); })) {
    return fixed("a tool is not granted");
  }

  if (auto const schema = root.at_key("schema")) {
    if (schema->type() != json::value_type::object) {
      return fixed("schema must be a JSON object");
    }
    auto text = json::minify(*schema);
    if (!text || text->size() > max_schema_bytes) {
      return fixed("schema is over 16384 bytes");
    }
    call.schema_ = std::move(*text);
  }
  if (auto const system = root.at_key("system")) {
    auto const text = system->get<std::string_view>();
    if (!text || !text_valid(*text, max_system_bytes)) {
      return fixed("system must be 1 to 16384 bytes of UTF-8 without NUL");
    }
    call.system_ = std::string{*text};
  }

  auto const budget_value = root.at_key("max_budget_usd");
  auto const budget       = budget_value ? number(*budget_value) : std::nullopt;
  if (!budget || !(*budget > 0.0) || !granted.max_budget_usd_ || *budget > *granted.max_budget_usd_) {
    return fixed("max_budget_usd must be above 0 and within the grant");
  }
  call.max_budget_usd_ = *budget;

  auto const deadline_value = root.at_key("deadline_ms");
  auto const deadline       = deadline_value ? integer(*deadline_value) : std::nullopt;
  if (!deadline || *deadline < min_deadline_ms || *deadline > granted.max_deadline_ms_) {
    return fixed("deadline_ms must be an integer from 1000 to the grant's max_deadline_ms");
  }
  call.deadline_ms_ = *deadline;
  return call;
}

// RFC 6901: `~` is `~0` and `/` is `~1`.
[[nodiscard]] auto pointer_step(std::string_view base, std::string_view token) -> std::string {
  auto out = std::string{base};
  out += '/';
  for (auto const ch : token) {
    if (ch == '~') {
      out += "~0";
    } else if (ch == '/') {
      out += "~1";
    } else {
      out += ch;
    }
  }
  return out;
}

[[nodiscard]] auto names_object(json::value node) -> bool {
  auto const type = node.at_key("type");
  if (!type) {
    return node.at_key("properties").has_value();
  }
  if (type->get<std::string_view>() == std::string_view{"object"}) {
    return true;
  }
  auto const many = type->get_array();
  if (!many) {
    return false;
  }
  for (auto const each : *many) {
    if (each.get<std::string_view>() == std::string_view{"object"}) {
      return true;
    }
  }
  return false;
}

// The first violation of the strict subset under @p node, whose pointer is @p at.
auto strict_violation(json::value node, std::string const& at, bool root) -> std::optional<std::string> {
  auto const object = node.get_object();
  if (!object) {
    return at;
  }
  for (auto const entry : *object) {
    if (!among(strict_keywords, entry.key_)) {
      return pointer_step(at, entry.key_);
    }
  }
  // OpenAI's strict mode wants a `type` beside every `const`.
  if (node.at_key("const") && !node.at_key("type")) {
    return pointer_step(at, "type");
  }
  auto const is_object = names_object(node);
  if (root && (!is_object || node.at_key("type").and_then([](json::value v) { return v.get<std::string_view>(); }) !=
                                 std::string_view{"object"})) {
    return pointer_step(at, "type");
  }
  if (is_object) {
    auto const properties = node.at_key("properties");
    auto const fields     = properties.and_then([](json::value v) { return v.get_object(); });
    if (properties && !fields) {
      return pointer_step(at, "properties");
    }
    if (node.at_key("additionalProperties").and_then([](json::value v) { return v.get<bool>(); }) != false) {
      return pointer_step(at, "additionalProperties");
    }
    auto const required = node.at_key("required").and_then([](json::value v) { return v.get_array(); });
    auto       listed   = std::vector<std::string_view>{};
    if (required) {
      for (auto const name : *required) {
        auto const text = name.get<std::string_view>();
        if (!text) {
          return pointer_step(at, "required");
        }
        listed.push_back(*text);
      }
    } else if (node.at_key("required")) {
      return pointer_step(at, "required");
    }
    if (fields) {
      for (auto const field : *fields) {
        if (std::ranges::find(listed, field.key_) == listed.end()) {
          return pointer_step(at, "required");
        }
      }
      auto const base = pointer_step(at, "properties");
      for (auto const field : *fields) {
        if (auto found = strict_violation(field.value_, pointer_step(base, field.key_), false)) {
          return found;
        }
      }
    }
  }
  if (auto const items = node.at_key("items")) {
    if (auto found = strict_violation(*items, pointer_step(at, "items"), false)) {
      return found;
    }
  }
  if (auto const any = node.at_key("anyOf")) {
    auto const branches = any->get_array();
    if (!branches || branches->size() == 0) {
      return pointer_step(at, "anyOf");
    }
    auto const base  = pointer_step(at, "anyOf");
    auto       index = std::size_t{0};
    for (auto const branch : *branches) {
      if (auto found = strict_violation(branch, pointer_step(base, std::to_string(index++)), false)) {
        return found;
      }
    }
  }
  if (auto const defs = node.at_key("$defs")) {
    auto const entries = defs->get_object();
    if (!entries) {
      return pointer_step(at, "$defs");
    }
    auto const base = pointer_step(at, "$defs");
    for (auto const entry : *entries) {
      if (auto found = strict_violation(entry.value_, pointer_step(base, entry.key_), false)) {
        return found;
      }
    }
  }
  return std::nullopt;
}

// Version 2's input rules.
auto input_v2(json::value root, limits const& granted, std::uint32_t contract) -> std::expected<input, std::string> {
  constexpr auto keys =
      std::array<std::string_view, 11>{"contract", "vendor", "prompt",         "model",       "effort",  "tools",
                                       "schema",   "system", "max_budget_usd", "deadline_ms", "commands"};
  constexpr auto keys_v3 =
      std::array<std::string_view, 12>{"contract", "vendor",         "prompt",      "model",    "effort",    "tools",
                                       "schema",   "max_budget_usd", "deadline_ms", "commands", "isolation", "system"};
  if (contract == 3 ? !closed(root, keys_v3) : !closed(root, keys)) {
    return fixed("input has an unknown field");
  }
  auto call      = input{};
  call.contract_ = contract;
  if (root.at_key("isolation")) {
    if (member<std::string_view>(root, "isolation") != std::optional<std::string_view>{"worktree"}) {
      return fixed("isolation must be \"worktree\"");
    }
    if (granted.shape_ < 3 || granted.isolated_worktrees_ == 0) {
      return fixed("isolation needs a version 3 grant whose isolated_worktrees is above 0");
    }
    call.isolation_ = true;
  }

  auto const vendor = member<std::string_view>(root, "vendor");
  if (!vendor || !among(known_vendors, *vendor) || !contains(granted.vendors_, *vendor)) {
    return fixed("vendor must be claude or codex and granted");
  }
  call.vendor_      = *vendor;
  auto const codex  = call.vendor_ == "codex";
  call.read_dirs_   = granted.read_dirs_;
  auto const prompt = member<std::string_view>(root, "prompt");
  if (!prompt || !text_valid(*prompt, max_prompt_bytes)) {
    return fixed("prompt must be 1 to 65536 bytes of UTF-8 without NUL");
  }
  call.prompt_ = *prompt;

  auto const model = member<std::string_view>(root, "model");
  if (!model || !model_valid(*model)) {
    return fixed("model must be a model name of at most 64 characters");
  }
  if (!contains(for_vendor(granted.models_, call.vendor_), *model)) {
    return fixed("model is not granted for the vendor");
  }
  call.model_ = *model;

  auto const effort = member<std::string_view>(root, "effort");
  if (!effort || !among(efforts, *effort)) {
    return fixed("effort must be low, medium, high, xhigh or max");
  }
  if (!contains(for_vendor(granted.efforts_, call.vendor_), *effort)) {
    return fixed("effort is not granted for the vendor");
  }
  call.effort_ = *effort;

  if (auto const tools = root.at_key("tools")) {
    auto selected = string_set(*tools, known_tools.size(), [](std::string_view text) { return among(known_tools, text); });
    if (!selected) {
      return fixed("tools must be 1 to 5 unique tools from Read, Grep, Glob, Edit and Write");
    }
    call.tools_ = std::move(*selected);
  } else {
    call.tools_.assign(default_tools.begin(), default_tools.end());
  }
  if (!std::ranges::all_of(call.tools_, [&](std::string const& tool) { return contains(granted.tools_, tool); })) {
    return fixed("a tool is not granted");
  }

  if (auto const commands = root.at_key("commands")) {
    auto const flag = commands->get<bool>();
    if (!flag) {
      return fixed("commands must be a boolean");
    }
    call.commands_ = *flag;
  }
  auto const vendor_commands = codex ? granted.codex_commands_ : granted.claude_commands_.has_value();
  if (call.commands_ && !vendor_commands) {
    return fixed("commands are not granted for the vendor");
  }
  // Codex writes only in its workspace-write sandbox, where it can run any command.
  if (codex && !granted.codex_commands_ &&
      std::ranges::any_of(call.tools_, [](std::string const& tool) { return tool == "Edit" || tool == "Write"; })) {
    return fixed("Edit or Write on codex needs the grant's commands.codex");
  }

  if (auto const schema = root.at_key("schema")) {
    if (schema->type() != json::value_type::object) {
      return fixed("schema must be a JSON object");
    }
    auto text = json::minify(*schema);
    if (!text || text->size() > max_schema_bytes) {
      return fixed("schema is over 16384 bytes");
    }
    if (codex) {
      if (auto const pointer = strict_violation(*schema, std::string{}, true)) {
        return fixed("schema_not_strict:" + *pointer);
      }
    }
    call.schema_ = std::move(*text);
  }
  if (auto const system = root.at_key("system")) {
    auto const text = system->get<std::string_view>();
    if (!text || !text_valid(*text, max_system_bytes)) {
      return fixed("system must be 1 to 16384 bytes of UTF-8 without NUL");
    }
    call.system_ = std::string{*text};
  }

  auto const budget_value = root.at_key("max_budget_usd");
  if (codex) {
    if (budget_value) {
      return fixed("max_budget_usd is refused for codex, which has no budget");
    }
  } else {
    auto const budget = budget_value ? number(*budget_value) : std::nullopt;
    if (!budget || !(*budget > 0.0) || !granted.max_budget_usd_ || *budget > *granted.max_budget_usd_) {
      return fixed("max_budget_usd must be above 0 and within the grant");
    }
    call.max_budget_usd_ = *budget;
  }

  auto const deadline_value = root.at_key("deadline_ms");
  auto const deadline       = deadline_value ? integer(*deadline_value) : std::nullopt;
  if (!deadline || *deadline < min_deadline_ms || *deadline > granted.max_deadline_ms_) {
    return fixed("deadline_ms must be an integer from 1000 to the grant's max_deadline_ms");
  }
  call.deadline_ms_ = *deadline;
  if (call.commands_ && !codex) {
    call.command_prefixes_ = granted.claude_commands_->prefixes_;
    call.command_ms_       = granted.claude_commands_->max_command_ms_.value_or(call.deadline_ms_);
  }
  return call;
}

} // namespace

/// @cond implementation
auto strict_schema_violation(std::string_view schema_json) -> std::optional<std::string> {
  auto const document = session_stdout::strict_object(schema_json);
  if (!document) {
    return std::string{};
  }
  return strict_violation(document->root(), std::string{}, true);
}

auto refusal_of(std::string_view reason) -> std::string_view {
  constexpr auto names = std::array<std::pair<std::string_view, std::string_view>, 14>{{
      {"vendor ", "vendor"},
      {"model ", "model"},
      {"effort ", "effort"},
      {"tools ", "tools"},
      {"a tool ", "tools"},
      {"Edit or Write", "tools"},
      {"max_budget_usd", "budget"},
      {"deadline_ms", "deadline"},
      {"commands ", "commands"},
      {"isolation ", "isolated_worktrees"},
      {"the run's isolated worktrees", "isolated_worktrees"},
      {"the run's Codex token ceiling", "run_tokens"},
      {"a read directory", "read_dirs"},
      {"the Codex token ceiling", "run_tokens"},
  }};
  for (auto const& [prefix, name] : names) {
    if (reason.starts_with(prefix)) {
      return name;
    }
  }
  return "other";
}

auto validate_input(std::string_view input_json, limits const& granted) -> std::expected<input, std::string> {
  if (input_json.empty() || input_json.size() > 8 * max_input_bytes) {
    return fixed("input is empty or too large");
  }
  auto const document = session_stdout::strict_object(input_json);
  if (!document) {
    return fixed("input is not one JSON object with unique keys");
  }
  auto const root     = document->root();
  auto const minified = json::minify(root);
  if (!minified || minified->size() > max_input_bytes) {
    return fixed("input is over 131072 bytes");
  }
  // Only the version 2 and 3 activities' code adds `contract`; version 1's closed input never has it.
  if (auto const contract = root.at_key("contract")) {
    auto const version = integer(*contract);
    if (version != std::uint64_t{2} && version != std::uint64_t{3}) {
      return fixed("contract must be 2 or 3");
    }
    return input_v2(root, granted, static_cast<std::uint32_t>(*version));
  }
  return input_v1(root, granted);
}

auto missing_claude_flags(std::string_view help) -> std::vector<std::string_view> {
  auto missing = std::vector<std::string_view>{};
  for (auto const flag : claude_runner_flags) {
    // A flag is listed when it is followed by a space, a comma, `=` or the end of a line, so `--tools` does not match
    // `--toolsets`.
    auto listed = false;
    for (auto at = help.find(flag); at != std::string_view::npos && !listed; at = help.find(flag, at + 1)) {
      auto const end = at + flag.size();
      listed         = end == help.size() || help[end] == ' ' || help[end] == ',' || help[end] == '=' || help[end] == '\n';
    }
    if (!listed) {
      missing.push_back(flag);
    }
  }
  return missing;
}

auto claude_version_live_checked(std::string_view version) -> bool {
  while (!version.empty() && (version.back() == '\n' || version.back() == ' ')) {
    version.remove_suffix(1);
  }
  auto const end = version.find(' ');
  return version.substr(0, end) == claude_live_checked_version;
}

auto claude_commands_note(std::vector<std::vector<std::string>> const& prefixes) -> std::string {
  auto names = std::string{};
  for (auto const& prefix : prefixes) {
    names += names.empty() ? "`" : ", `";
    for (auto index = std::size_t{}; index < prefix.size(); ++index) {
      names += index == 0 ? "" : " ";
      names += prefix[index];
    }
    names += "`";
  }
  return "Bash runs only commands that start with one of these prefixes: " + names +
         ". Simple read-only commands such as `ls` and `cat` on files in the working directory also run. Run each "
         "command on its own: a command chained with `;`, `&&`, `||` or `|`, or run in a subshell, is refused as a "
         "whole when any part of it is refused. A refused command does not stop you; other commands still run. "
         "Commands have no network and write only in the working directory and their temporary directory.";
}

auto codex_read_only_note() -> std::string_view {
  return "Commands run in a read-only sandbox with no network. A command that writes, such as a build or a test run, "
         "fails because of the sandbox; such a failure is not a defect in the code under review.";
}

auto claude_sandbox_settings(claude_sandbox_paths const& paths) -> std::string {
  auto w = json::writer{};
  w.begin_object().key("sandbox").begin_object();
  w.key("enabled").value(true).key("autoAllowBashIfSandboxed").value(false).key("allowUnsandboxedCommands").value(false);
  w.key("network").begin_object();
  w.key("allowedDomains").begin_array().end_array();
  w.key("allowUnixSockets").begin_array().end_array();
  w.key("allowAllUnixSockets").value(false).key("allowLocalBinding").value(false);
  w.end_object();
  w.key("filesystem").begin_object().key("allowWrite").begin_array();
  if (!paths.write_.empty()) {
    w.value(paths.write_.string());
  }
  w.end_array().key("denyWrite").begin_array();
  for (auto const& path : paths.deny_write_) {
    w.value(path.string());
  }
  w.end_array();
  if (!paths.deny_read_.empty()) {
    w.key("denyRead").begin_array();
    for (auto const& path : paths.deny_read_) {
      w.value(path.string());
    }
    w.end_array();
  }
  w.end_object();
  w.end_object().end_object();
  // Only strings, booleans and containers in a fixed shape: the writer cannot fail here.
  return w.finish().value_or(std::string{});
}

auto argv(std::string_view executable, input const& call, claude_sandbox_paths const& paths) -> std::vector<std::string> {
  auto const has   = [&](std::string_view tool) { return std::ranges::find(call.tools_, tool) != call.tools_.end(); };
  auto       tools = std::string{};
  for (auto const& tool : call.tools_) {
    tools += tools.empty() ? "" : ",";
    tools += tool;
  }
  // Claude Code matches only Read and Edit path rules: Edit covers every tool that writes a file, and Grep and Glob
  // read.
  auto allowed = std::string{};
  if (has("Read") || has("Grep") || has("Glob")) {
    allowed += "Read(./**)";
  }
  if (has("Edit") || has("Write")) {
    allowed += allowed.empty() ? "Edit(./**)" : ",Edit(./**)";
  }
  // Every version 2 Claude call reads the event stream; one with commands may also run Bash under
  // the grant's prefixes, in the sandbox.
  auto const stream   = call.contract_ >= 2 && call.vendor_ == "claude";
  auto const commands = stream && call.commands_;
  // A read directory is a working directory of the session that Read, Grep and Glob may read; every tool that writes a
  // file is denied there, as a deny rule wins over any allow. Claude Code writes an absolute path rule with `//`.
  auto denied = std::string{};
  // The sandbox of a call's commands binds only them: the tools that write a file run in Claude Code's own process. The
  // worktree's `.git` file names the repository that the owner's own git finds from the worktree, so no tool may write it.
  if (has("Edit") || has("Write")) {
    denied = "Edit(./.git),Edit(./.git/**)";
  }
  for (auto const& dir : call.read_dirs_) {
    allowed += (allowed.empty() ? "Read(/" : ",Read(/") + dir + "/**)";
    denied += (denied.empty() ? "Edit(/" : ",Edit(/") + dir + "/**)";
  }
  if (commands) {
    tools += ",Bash";
    for (auto const& prefix : call.command_prefixes_) {
      auto rule = std::string{"Bash("};
      for (auto index = std::size_t{}; index < prefix.size(); ++index) {
        rule += index == 0 ? "" : " ";
        rule += prefix[index];
      }
      allowed += "," + rule + ":*)";
    }
  }
  auto args = std::vector<std::string>{std::string{executable},
                                       "-p",
                                       "--input-format",
                                       "text",
                                       "--output-format",
                                       stream ? "stream-json" : "json",
                                       "--model",
                                       call.model_,
                                       "--effort",
                                       call.effort_,
                                       "--permission-mode",
                                       "dontAsk",
                                       "--permission-prompts",
                                       "none",
                                       "--restricted",
                                       "--strict-mcp-config",
                                       "--mcp-config",
                                       R"({"mcpServers":{}})",
                                       "--setting-sources=",
                                       "--disable-slash-commands",
                                       "--no-session-persistence",
                                       "--max-budget-usd",
                                       fixed_decimal(call.max_budget_usd_),
                                       "--tools",
                                       tools,
                                       "--allowedTools",
                                       allowed};
  if (stream) {
    args.insert(args.begin() + 6, "--verbose");
  }
  if (!denied.empty()) {
    args.emplace_back("--disallowedTools");
    args.push_back(denied);
    for (auto const& dir : call.read_dirs_) {
      args.emplace_back("--add-dir");
      args.push_back(dir);
    }
  }
  if (commands) {
    // The sandbox denies the commands' writes in the read directories too.
    auto sandbox = paths;
    for (auto const& dir : call.read_dirs_) {
      sandbox.deny_write_.emplace_back(dir);
    }
    args.emplace_back("--settings");
    args.push_back(claude_sandbox_settings(sandbox));
  }
  // The author's system text, then the commands note for a call with commands.
  auto system = call.system_.value_or(std::string{});
  if (commands) {
    system += system.empty() ? "" : "\n\n";
    system += claude_commands_note(call.command_prefixes_);
  }
  if (!system.empty()) {
    args.push_back("--append-system-prompt=" + system);
  }
  if (call.schema_) {
    args.push_back("--json-schema=" + *call.schema_);
  }
  args.emplace_back("--");
  args.push_back(call.prompt_);
  return args;
}

auto codex_sandbox(input const& call) -> std::string_view {
  auto const reads_only = std::ranges::all_of(
      call.tools_, [](std::string const& tool) { return tool == "Read" || tool == "Grep" || tool == "Glob"; });
  return reads_only && !call.commands_ ? "read-only" : "workspace-write";
}

auto toml_string(std::string_view text) -> std::string {
  auto out = std::string{"\""};
  for (auto const ch : text) {
    auto const byte = static_cast<unsigned char>(ch);
    switch (ch) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\t':
      out += "\\t";
      break;
    case '\r':
      out += "\\r";
      break;
    default:
      if (byte < 0x20 || byte == 0x7f) {
        out += std::format("\\u{:04X}", static_cast<unsigned>(byte));
      } else {
        out += ch;
      }
    }
  }
  out += '"';
  return out;
}

auto codex_filesystem_profile(bool writes, std::filesystem::path const& worktree, std::vector<std::string> const& read_dirs,
                              codex_paths const& paths) -> std::string {
  enum class access { none, read, write };
  auto       entries = std::vector<std::pair<std::string, access>>{{":minimal", access::read}};
  auto const add     = [&entries](std::string_view path, access mode) {
    if (path.empty()) {
      return;
    }
    // A key named twice is a TOML error: keep the first entry, widened where the second is wider.
    auto const found = std::ranges::find(entries, path, &std::pair<std::string, access>::first);
    if (found == entries.end()) {
      entries.emplace_back(std::string{path}, mode);
    } else if (mode != access::none && static_cast<int>(mode) > static_cast<int>(found->second)) {
      found->second = mode;
    }
  };
  add(worktree.string(), writes ? access::write : access::read);
  for (auto const& dir : read_dirs) {
    add(dir, access::read);
  }
  add(paths.tmpdir_.string(), access::write);
  // Never writable: a command that planted a hook or a config filter there would have the host's and the owner's git run it.
  add(paths.git_dir_.string(), access::read);
  add(paths.install_dir_.string(), access::read);
  add(paths.pool_leases_.string(), access::read);
  for (auto const directory : codex_tool_directories) {
    add(directory, access::read);
  }
  // Homebrew keeps the data of the databases it runs (postgres, mysql, redis) in `var`: the programs are open, the data is not.
  add("/opt/homebrew/var", access::none);
  // `:minimal` leaves the temporary directories open, `/var/tmp` (shared by every process of the user, so two runs' calls
  // could pass data through it) included; the call's own TMPDIR, named above, stays writable. `/var/tmp` is a link to
  // `/private/var/tmp`: both are named.
  add("/tmp", access::none);
  add("/private/tmp", access::none);
  add("/var/tmp", access::none);
  add("/private/var/tmp", access::none);
  auto out = std::string{"{"};
  for (auto const& [path, mode] : entries) {
    out += out.size() > 1 ? ", " : "";
    out += toml_string(path);
    out += mode == access::write ? "=\"write\"" : mode == access::read ? "=\"read\"" : "=\"none\"";
  }
  out += '}';
  return out;
}

auto codex_profile_config(bool writes, std::filesystem::path const& worktree, std::vector<std::string> const& read_dirs,
                          codex_paths const& paths) -> std::vector<std::string> {
  return {"-c",
          std::format("permissions.{}.filesystem={}", codex_profile_name,
                      codex_filesystem_profile(writes, worktree, read_dirs, paths)),
          "-c", std::format("default_permissions={}", toml_string(codex_profile_name))};
}

auto codex_argv(std::string_view executable, input const& call, std::filesystem::path const& worktree,
                std::filesystem::path const& schema_file, codex_paths const& paths) -> std::vector<std::string> {
  auto const writes  = codex_sandbox(call) == "workspace-write";
  auto const profile = codex_profile_config(writes, worktree, call.read_dirs_, paths);
  auto       args    = std::vector<std::string>{
      std::string{executable}, "exec", "--json", "--color", "never", "--ephemeral", "--ignore-user-config", "--ignore-rules",
      "--cd", worktree.string(), "--model", call.model_,
      // The permission profile in place of `--sandbox`: all a call reads is its worktree and the
      // grant's read-only directories.
      profile[0], profile[1], profile[2], profile[3], "-c", R"(approval_policy="never")", "-c",
      "model_reasoning_effort=" + toml_string(call.effort_), "-c", "project_doc_max_bytes=0", "-c", R"(web_search="disabled")",
      "-c", "skills.include_instructions=false", "-c", "skills.bundled.enabled=false"};
  for (auto const feature : codex_disabled_features) {
    args.emplace_back("--disable");
    args.emplace_back(feature);
  }
  // The author's system text, then the read-only note for a call whose worktree is read-only.
  auto system = call.system_.value_or(std::string{});
  if (!writes) {
    system += system.empty() ? "" : "\n\n";
    system += codex_read_only_note();
  }
  if (!system.empty()) {
    args.emplace_back("-c");
    args.push_back("developer_instructions=" + toml_string(system));
  }
  if (!schema_file.empty()) {
    args.emplace_back("--output-schema");
    args.push_back(schema_file.string());
  }
  args.emplace_back("--");
  args.push_back(call.prompt_);
  return args;
}

auto name(outcome value) -> std::string_view {
  switch (value) {
  case outcome::completed:
    return "completed";
  case outcome::blocked:
    return "blocked";
  case outcome::vendor_failed:
    return "vendor_failed";
  case outcome::schema_unmet:
    return "schema_unmet";
  case outcome::invalid_stdout:
    return "invalid_stdout";
  case outcome::output_limit:
    return "output_limit";
  case outcome::answer_limit:
    return "answer_limit";
  case outcome::nonzero_exit:
    return "nonzero_exit";
  case outcome::timed_out:
    return "timed_out";
  case outcome::cancelled:
    return "cancelled";
  case outcome::evidence_failure:
    return "evidence_failure";
  case outcome::launch_failure:
    return "launch_failure";
  }
  return "invalid_stdout";
}

auto name(launch_reason value) -> std::string_view {
  switch (value) {
  case launch_reason::profile_unavailable:
    return "profile_unavailable";
  case launch_reason::claude_not_found:
    return "claude_not_found";
  case launch_reason::claude_version:
    return "claude_version";
  case launch_reason::worktree_failed:
    return "worktree_failed";
  case launch_reason::worktree_mismatch:
    return "worktree_mismatch";
  case launch_reason::codex_not_found:
    return "codex_not_found";
  case launch_reason::codex_version:
    return "codex_version";
  case launch_reason::codex_unbounded:
    return "codex_unbounded";
  }
  return "worktree_failed";
}
/// @endcond

namespace {

[[nodiscard]] auto session_valid(std::string_view text) -> bool {
  return !text.empty() && text.size() <= 128 && std::ranges::all_of(text, [](char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
  });
}

[[nodiscard]] auto tool_name_valid(std::string_view text) -> bool {
  return !text.empty() && text.size() <= 64 && std::ranges::all_of(text, [](char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' ||
           ch == '.' || ch == ':';
  });
}

// @p text cut to at most max_target_bytes on a character boundary.
[[nodiscard]] auto bounded_target(std::string text) -> std::string {
  if (text.size() > max_target_bytes) {
    auto cut = max_target_bytes;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0U) == 0x80U) {
      --cut;
    }
    text.resize(cut);
  }
  return text;
}

// What a refused tool use was aimed at: a file tool's path, or Grep's and Glob's pattern and the path it searched.
// Only those fields are read: a file's content, an edit's text and every other input stay out.
[[nodiscard]] auto tool_target(std::string_view tool, session_stdout::claude_tool_fields const& fields)
    -> std::optional<std::string> {
  auto const text = [](std::optional<std::string> const& value) -> std::optional<std::string_view> {
    return value && !value->empty() && value->find('\0') == std::string::npos && utf8_valid(*value)
               ? std::optional<std::string_view>{*value}
               : std::nullopt;
  };
  auto target = std::optional<std::string_view>{};
  if (tool == "Read" || tool == "Write" || tool == "Edit" || tool == "MultiEdit") {
    target = text(fields.file_path_);
  } else if (tool == "NotebookEdit") {
    target = text(fields.notebook_path_);
  } else if (tool == "Grep" || tool == "Glob") {
    if (auto const pattern = text(fields.pattern_)) {
      auto const path = text(fields.path_);
      return bounded_target(path ? std::string{*pattern} + " in " + std::string{*path} : std::string{*pattern});
    }
  }
  return target ? std::optional<std::string>{bounded_target(std::string{*target})} : std::nullopt;
}

[[nodiscard]] auto denial_target(std::string_view tool, json::value entry) -> std::optional<std::string> {
  auto const input = entry.at_key("tool_input");
  return input ? tool_target(tool, session_stdout::tool_fields_of(*input)) : std::nullopt;
}

// Copies only bounded, validated numbers and identifiers. Nothing else of the vendor's envelope is kept.
auto read_metadata(json::value root, result& out) -> void {
  if (auto const session = member<std::string_view>(root, "session_id"); session && session_valid(*session)) {
    out.session_id_ = std::string{*session};
  }
  if (auto const usage = root.at_key("modelUsage").and_then([](json::value v) { return v.get_object(); });
      usage && usage->size() == 1) {
    auto const key = (*usage->begin()).key_;
    if (model_valid(key)) {
      out.model_ = std::string{key};
    }
  }
  if (auto const turns = root.at_key("num_turns").transform([](json::value v) { return integer(v); }); turns && *turns) {
    out.num_turns_ = **turns;
  }
  if (auto const duration = root.at_key("duration_ms").transform([](json::value v) { return integer(v); });
      duration && *duration) {
    out.duration_ms_ = **duration;
  }
  if (auto const cost = root.at_key("total_cost_usd").transform([](json::value v) { return number(v); });
      cost && *cost && **cost >= 0.0) {
    out.cost_usd_ = **cost;
  }
  if (auto const values = root.at_key("usage"); values && values->type() == json::value_type::object) {
    auto tokens = [&](std::string_view key) -> std::optional<std::uint64_t> {
      auto const found = values->at_key(key).transform([](json::value v) { return integer(v); });
      return found ? *found : std::nullopt;
    };
    auto counts                = usage_counts{};
    counts.input_tokens_       = tokens("input_tokens");
    counts.output_tokens_      = tokens("output_tokens");
    counts.cache_read_tokens_  = tokens("cache_read_input_tokens");
    counts.cache_write_tokens_ = tokens("cache_creation_input_tokens");
    if (counts.input_tokens_ || counts.output_tokens_ || counts.cache_read_tokens_ || counts.cache_write_tokens_) {
      out.usage_ = counts;
    }
  }
}

// Reads the outcome and the answer of a Claude result whose denials are already read: schema_unmet, vendor_failed,
// nonzero_exit, answer_limit or completed with its answer, in that order.
auto read_answer(json::value root, bool had_schema, std::string_view subtype, bool is_error, std::optional<int> exit_code,
                 result& out) -> void {
  constexpr auto retries    = std::string_view{"error_max_structured_output_retries"};
  auto const     succeeded  = subtype == "success" && !is_error;
  auto           structured = std::optional<std::string>{};
  if (auto const found = root.at_key("structured_output"); found && found->type() == json::value_type::object) {
    if (auto text = json::minify(*found)) {
      structured = std::move(*text);
    }
  }
  if (subtype == retries || (had_schema && succeeded && !structured)) {
    out.outcome_ = outcome::schema_unmet;
    return;
  }
  if (is_error || subtype != "success") {
    out.outcome_ = outcome::vendor_failed;
    return;
  }
  if (exit_code && *exit_code != 0) {
    out.outcome_ = outcome::nonzero_exit;
    return;
  }

  auto answer = std::optional<std::string>{};
  if (had_schema) {
    answer = std::move(structured);
  } else if (auto const text = member<std::string_view>(root, "result")) {
    answer = std::string{*text};
  } else {
    return;
  }
  if (answer->size() > max_answer_bytes) {
    out.outcome_ = outcome::answer_limit;
    return;
  }
  out.outcome_                                 = outcome::completed;
  (had_schema ? out.structured_ : out.answer_) = std::move(answer);
}

// Reads one Claude result object into @p out, in the order `parse` states. With @p bash_commands (a version 2 call with
// commands) a denied Bash call is a recorded command, not a denial.
auto read_result(json::value root, bool had_schema, bool bash_commands, result& out) -> void {
  out.outcome_             = outcome::invalid_stdout;
  auto const     exit_code = out.exit_code_;
  auto const     type      = member<std::string_view>(root, "type");
  auto const     subtype   = member<std::string_view>(root, "subtype");
  auto const     is_error  = member<bool>(root, "is_error");
  auto const     denials   = root.at_key("permission_denials").and_then([](json::value v) { return v.get_array(); });
  constexpr auto failures  = std::array<std::string_view, 3>{"error_during_execution", "error_max_turns", "error_max_budget_usd"};
  constexpr auto retries   = std::string_view{"error_max_structured_output_retries"};
  if (type != "result" || !subtype || !is_error || !denials ||
      !(*subtype == "success" || *subtype == retries || among(failures, *subtype))) {
    return;
  }

  read_metadata(root, out);
  for (auto const entry : *denials) {
    if (out.permission_denials_.size() == max_denials) {
      break;
    }
    auto const tool = entry.type() == json::value_type::object ? member<std::string_view>(entry, "tool_name") : std::nullopt;
    if (bash_commands && tool == "Bash") {
      continue;
    }
    auto const name = tool && tool_name_valid(*tool) ? std::string{*tool} : std::string{"unknown"};
    out.permission_denials_.push_back(
        permission_denial{.tool_ = name, .target_ = name == "unknown" ? std::nullopt : denial_target(name, entry)});
  }
  auto blocking = false;
  for (auto const entry : *denials) {
    blocking = blocking || !(bash_commands && entry.type() == json::value_type::object &&
                             member<std::string_view>(entry, "tool_name") == "Bash");
  }
  read_answer(root, had_schema, *subtype, *is_error, exit_code, out);
  // A refused tool use makes the call blocked whatever came after it. The answer the vendor still gave is kept, so a
  // workflow that goes on after a refusal, as Claude Code does, can use it; any other end keeps no answer.
  if (blocking) {
    out.outcome_ = outcome::blocked;
  }
}

} // namespace

/// @cond implementation
auto live_target(std::string_view tool, session_stdout::claude_tool_fields const& fields,
                 std::optional<std::string> const& program) -> std::optional<std::string> {
  auto const usable = [](std::optional<std::string> const& value) {
    return value && !value->empty() && value->find('\0') == std::string::npos && utf8_valid(*value);
  };
  if (program) {
    return usable(program) ? std::optional<std::string>{bounded_target(*program)} : std::nullopt;
  }
  if (tool == "read_file") {
    return usable(fields.path_) ? std::optional<std::string>{bounded_target(*fields.path_)} : std::nullopt;
  }
  return tool_target(tool, fields);
}

auto parse(std::string_view stdout_bytes, bool had_schema, std::optional<int> exit_code) -> result {
  auto out       = result{};
  out.exit_code_ = exit_code;
  if (stdout_bytes.size() > max_stdout_bytes) {
    out.outcome_ = outcome::output_limit;
    return out;
  }
  out.outcome_        = outcome::invalid_stdout;
  auto const document = session_stdout::strict_object(stdout_bytes);
  if (document) {
    read_result(document->root(), had_schema, false, out);
  }
  return out;
}

auto parse_claude_stream(std::string_view stdout_bytes, bool had_schema, std::optional<int> exit_code, bool commands) -> result {
  auto out       = result{};
  out.contract_  = 2;
  out.vendor_    = "claude";
  out.exit_code_ = exit_code;
  if (stdout_bytes.size() > max_stream_bytes) {
    out.outcome_ = outcome::output_limit;
    return out;
  }
  out.outcome_      = outcome::invalid_stdout;
  auto       stream = session_stdout::read_claude_stream(stdout_bytes, max_stream_bytes);
  auto const line   = stream.valid_ ? session_stdout::strict_object(stream.result_) : std::nullopt;
  if (!line) {
    return out;
  }
  for (auto& entry : stream.commands_) {
    if (out.commands_.size() == max_commands) {
      out.commands_truncated_ = true;
      break;
    }
    out.commands_.push_back(command_record{
        .command_ = std::move(entry.command_), .exit_code_ = entry.exit_code_, .status_ = std::move(entry.status_)});
  }
  out.tools_.emplace();
  for (auto const& entry : stream.tools_) {
    if (out.tools_->size() == max_tools) {
      out.tools_truncated_ = true;
      break;
    }
    out.tools_->push_back(
        tool_record{.tool_ = entry.tool_, .target_ = tool_target(entry.tool_, entry.fields_), .status_ = entry.status_});
  }
  read_result(line->root(), had_schema, commands, out);
  return out;
}

auto parse_codex(std::string_view stdout_bytes, bool had_schema, std::optional<int> exit_code) -> result {
  auto out       = result{};
  out.contract_  = 2;
  out.vendor_    = "codex";
  out.exit_code_ = exit_code;
  if (stdout_bytes.size() > max_stream_bytes) {
    out.outcome_ = outcome::output_limit;
    return out;
  }
  auto turn    = session_stdout::read_codex(stdout_bytes, max_stream_bytes);
  out.outcome_ = outcome::invalid_stdout;
  if (turn.outcome_ == session_stdout::outcome::invalid) {
    return out;
  }
  if (!turn.thread_.empty()) {
    out.session_id_ = turn.thread_;
  }
  for (auto& entry : turn.commands_) {
    auto status = std::string{entry.status_ == "declined" ? "denied" : entry.exit_code_ ? "ran" : "failed"};
    if (out.commands_.size() == max_commands) {
      out.commands_truncated_ = true;
      break;
    }
    out.commands_.push_back(
        command_record{.command_ = std::move(entry.command_), .exit_code_ = entry.exit_code_, .status_ = std::move(status)});
  }

  if (turn.outcome_ == session_stdout::outcome::completed) {
    out.usage_ = usage_counts{.input_tokens_       = turn.usage_.input_tokens_,
                              .output_tokens_      = turn.usage_.output_tokens_,
                              .cache_read_tokens_  = turn.usage_.cache_read_tokens_,
                              .cache_write_tokens_ = turn.usage_.cache_write_tokens_};
    if (had_schema) {
      auto const object = turn.message_ ? session_stdout::strict_object(*turn.message_) : std::nullopt;
      auto       text   = std::optional<std::string>{};
      if (object) {
        if (auto minified = json::minify(object->root())) {
          text = std::move(*minified);
        }
      }
      if (!text) {
        out.outcome_ = outcome::schema_unmet;
        return out;
      }
      turn.message_ = std::move(*text);
    } else if (!turn.message_) {
      return out;
    }
  } else {
    out.outcome_ = outcome::vendor_failed;
    return out;
  }
  if (exit_code && *exit_code != 0) {
    out.outcome_ = outcome::nonzero_exit;
    return out;
  }
  if (turn.message_->size() > max_answer_bytes) {
    out.outcome_ = outcome::answer_limit;
    return out;
  }
  out.outcome_                                 = outcome::completed;
  (had_schema ? out.structured_ : out.answer_) = std::move(turn.message_);
  return out;
}

auto to_json(result value) -> std::expected<std::string, std::string> {
  auto const v2 = value.contract_ >= 2;
  if (v2) {
    // Bound what a runner reported: 64 commands, each at most 512 bytes cut on a character boundary.
    if (value.commands_.size() > max_commands) {
      value.commands_.resize(max_commands);
      value.commands_truncated_ = true;
    }
    for (auto& entry : value.commands_) {
      if (entry.command_.size() > max_command_bytes) {
        auto cut = max_command_bytes;
        while (cut > 0 && (static_cast<unsigned char>(entry.command_[cut]) & 0xC0U) == 0x80U) {
          --cut;
        }
        entry.command_.resize(cut);
      }
    }
    // The list stays within 24,576 encoded bytes: brackets, commas and each entry as the writer below encodes it.
    auto bytes = std::size_t{2};
    for (auto index = std::size_t{}; index < value.commands_.size(); ++index) {
      auto const& entry = value.commands_[index];
      auto        w     = json::writer{};
      w.begin_object().key("command").value(entry.command_).key("exit_code");
      if (entry.exit_code_) {
        w.value(*entry.exit_code_);
      } else {
        w.null();
      }
      auto const encoded = w.key("status").value(entry.status_).end_object().finish();
      bytes += (encoded ? encoded->size() : max_commands_bytes) + (index == 0 ? 0 : 1);
      if (bytes > max_commands_bytes) {
        value.commands_.resize(index);
        value.commands_truncated_ = true;
        break;
      }
    }
  }
  auto const vendor = v2 ? std::string_view{value.vendor_} : std::string_view{"claude"};
  auto const label  = implementation_label(v2 ? value.contract_ : 1, vendor);
  for (auto attempt = 0; attempt < 2; ++attempt) {
    auto w = json::writer{};
    w.begin_object().key("outcome").value(name(value.outcome_));
    w.key("vendor").value(vendor).key("implementation").value(label);
    if (value.workspace_) {
      w.key("workspace").begin_object().key("path").value(value.workspace_->path_);
      w.key("base_commit").value(value.workspace_->base_commit_);
      // Version 3: an isolated call's worktree, and the commit and ref it was kept under.
      if (value.contract_ == 3 && value.workspace_->isolated_) {
        w.key("isolated").value(true).key("kept").value(value.workspace_->kept_);
        if (value.workspace_->kept_ && !value.workspace_->head_commit_.empty()) {
          w.key("head_commit").value(value.workspace_->head_commit_).key("ref").value(value.workspace_->ref_);
          if (!value.workspace_->store_.empty()) {
            w.key("store").value(value.workspace_->store_);
          }
        }
      }
      w.end_object();
    }
    if (value.answer_) {
      w.key("answer").value(*value.answer_);
    }
    auto structured = std::optional<json::document>{};
    if (value.structured_) {
      structured = json::document::parse(*value.structured_).value_or(json::document::parse("{}").value());
      w.key("structured").value(structured->root());
    }
    if (value.model_) {
      w.key("model").value(*value.model_);
    }
    if (value.session_id_) {
      w.key("session_id").value(*value.session_id_);
    }
    if (value.num_turns_) {
      w.key("num_turns").value(*value.num_turns_);
    }
    if (value.duration_ms_) {
      w.key("duration_ms").value(*value.duration_ms_);
    }
    if (value.usage_) {
      w.key("usage").begin_object();
      if (value.usage_->input_tokens_) {
        w.key("input_tokens").value(*value.usage_->input_tokens_);
      }
      if (value.usage_->output_tokens_) {
        w.key("output_tokens").value(*value.usage_->output_tokens_);
      }
      if (value.usage_->cache_read_tokens_) {
        w.key("cache_read_tokens").value(*value.usage_->cache_read_tokens_);
      }
      if (value.usage_->cache_write_tokens_) {
        w.key("cache_write_tokens").value(*value.usage_->cache_write_tokens_);
      }
      w.end_object();
    }
    if (value.cost_usd_) {
      w.key("cost_usd").value(*value.cost_usd_);
    }
    w.key("permission_denials").begin_array();
    for (auto const& denial : value.permission_denials_) {
      w.begin_object().key("tool_name").value(denial.tool_);
      if (denial.target_ && v2) { // version 1's result has no target
        w.key("target").value(*denial.target_);
      }
      w.end_object();
    }
    w.end_array();
    if (value.exit_code_) {
      w.key("exit_code").value(*value.exit_code_);
    }
    if (value.reason_) {
      w.key("reason").value(name(*value.reason_));
    }
    if (value.recording_) {
      w.key("recording").value(value.recording_->path_).key("recording_sha256").value(value.recording_->sha256_);
    }
    if (v2) {
      w.key("commands").begin_array();
      for (auto const& entry : value.commands_) {
        w.begin_object().key("command").value(entry.command_).key("exit_code");
        if (entry.exit_code_) {
          w.value(*entry.exit_code_);
        } else {
          w.null();
        }
        w.key("status").value(entry.status_).end_object();
      }
      w.end_array().key("commands_truncated").value(value.commands_truncated_);
      if (value.commands_sandbox_only_) {
        w.key("commands_sandbox_only").value(true);
      }
      if (!value.tool_directories_.empty()) {
        w.key("tool_directories").begin_array();
        for (auto const& directory : value.tool_directories_) {
          w.value(directory);
        }
        w.end_array();
      }
      if (value.tools_) {
        w.key("tools").begin_array();
        for (auto const& entry : *value.tools_) {
          w.begin_object().key("tool").value(entry.tool_);
          if (entry.target_) {
            w.key("target").value(*entry.target_);
          }
          w.key("status").value(entry.status_).end_object();
        }
        w.end_array().key("tools_truncated").value(value.tools_truncated_);
      }
      if (value.stream_) {
        w.key("stream").value(value.stream_->path_).key("stream_sha256").value(value.stream_->sha256_);
      }
    }
    auto text = w.end_object().finish();
    if (!text) {
      return fixed("result could not be encoded");
    }
    if (text->size() <= max_result_bytes) {
      return std::move(*text);
    }
    if (attempt == 1 || (!value.answer_ && !value.structured_)) {
      break;
    }
    // Escaping can grow an answer past the bound: report it as over the limit, without the answer.
    value.outcome_ = outcome::answer_limit;
    value.answer_.reset();
    value.structured_.reset();
  }
  return fixed("result is over 98304 bytes");
}
/// @endcond

} // namespace centurion::capabilities::agent_contract
