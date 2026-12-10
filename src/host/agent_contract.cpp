module centurion.host.agent_contract;

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.host.session_stdout;

namespace centurion::host::agent_contract {
namespace {

namespace json = centurion::engine::json;

constexpr auto input_schema =
    R"({"type":"object","required":["vendor","prompt","model","effort","max_budget_usd","deadline_ms"],"additionalProperties":false,"properties":{"vendor":{"enum":["claude"]},"prompt":{"type":"string","minLength":1,"maxLength":65536},"model":{"type":"string","pattern":"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$"},"effort":{"enum":["low","medium","high","xhigh","max"]},"tools":{"type":"array","minItems":1,"maxItems":5,"uniqueItems":true,"items":{"enum":["Read","Grep","Glob","Edit","Write"]}},"schema":{"type":"object"},"system":{"type":"string","minLength":1,"maxLength":16384},"max_budget_usd":{"type":"number","exclusiveMinimum":0,"maximum":20},"deadline_ms":{"type":"integer","minimum":1000,"maximum":1500000}}})";
constexpr auto result_schema =
    R"({"type":"object","required":["outcome","vendor","implementation","permission_denials"],"additionalProperties":false,"properties":{"outcome":{"enum":["completed","blocked","vendor_failed","schema_unmet","invalid_stdout","output_limit","answer_limit","nonzero_exit","timed_out","cancelled","evidence_failure","launch_failure"]},"vendor":{"enum":["claude"]},"implementation":{"const":"agent.run/claude-headless@1"},"workspace":{"type":"object","required":["path","base_commit"],"additionalProperties":false,"properties":{"path":{"type":"string"},"base_commit":{"type":"string","pattern":"^[0-9a-f]{40}$"}}},"answer":{"type":"string"},"structured":{"type":"object"},"model":{"type":"string"},"session_id":{"type":"string"},"num_turns":{"type":"integer","minimum":0},"duration_ms":{"type":"integer","minimum":0},"usage":{"type":"object","additionalProperties":false,"properties":{"input_tokens":{"type":"integer","minimum":0},"output_tokens":{"type":"integer","minimum":0},"cache_read_tokens":{"type":"integer","minimum":0},"cache_write_tokens":{"type":"integer","minimum":0}}},"cost_usd":{"type":"number","minimum":0},"permission_denials":{"type":"array","maxItems":32,"items":{"type":"object","required":["tool_name"],"additionalProperties":false,"properties":{"tool_name":{"type":"string"}}}},"exit_code":{"type":"integer"},"reason":{"enum":["profile_unavailable","claude_not_found","claude_version","worktree_failed","worktree_mismatch"]},"recording":{"type":"string"},"recording_sha256":{"type":"string","pattern":"^[0-9a-f]{64}$"}}})";
constexpr auto limits_schema =
    R"({"type":"object","required":["repository","vendors","models","efforts","tools","max_budget_usd","max_deadline_ms"],"additionalProperties":false,"properties":{"repository":{"type":"string","maxLength":4096},"vendors":{"type":"array","minItems":1,"maxItems":1,"uniqueItems":true,"items":{"enum":["claude"]}},"models":{"type":"array","minItems":1,"maxItems":16,"uniqueItems":true,"items":{"type":"string","pattern":"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$"}},"efforts":{"type":"array","minItems":1,"maxItems":5,"uniqueItems":true,"items":{"enum":["low","medium","high","xhigh","max"]}},"tools":{"type":"array","minItems":1,"maxItems":5,"uniqueItems":true,"items":{"enum":["Read","Grep","Glob","Edit","Write"]}},"max_budget_usd":{"type":"number","exclusiveMinimum":0,"maximum":20},"max_deadline_ms":{"type":"integer","minimum":1000,"maximum":1500000}}})";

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

auto validate_limits(std::string_view limits_json) -> std::expected<limits, std::string> {
  constexpr auto keys =
      std::array<std::string_view, 7>{"repository", "vendors", "models", "efforts", "tools", "max_budget_usd", "max_deadline_ms"};
  if (limits_json.empty() || limits_json.size() > max_input_bytes) {
    return fixed("limits are empty or too large");
  }
  auto const document = session_stdout::strict_object(limits_json);
  if (!document) {
    return fixed("limits are not one JSON object with unique keys");
  }
  auto const root = document->root();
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
  granted.models_ = std::move(*models);
  auto levels = string_set(*root.at_key("efforts"), efforts.size(), [](std::string_view text) { return among(efforts, text); });
  if (!levels) {
    return fixed("efforts must be unique levels from low, medium, high, xhigh and max");
  }
  granted.efforts_ = std::move(*levels);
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
  return granted;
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

auto validate_input(std::string_view input_json, limits const& granted) -> std::expected<input, std::string> {
  constexpr auto keys = std::array<std::string_view, 9>{"vendor", "prompt", "model",          "effort",     "tools",
                                                        "schema", "system", "max_budget_usd", "deadline_ms"};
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
  if (!contains(granted.models_, *model)) {
    return fixed("model is not granted");
  }
  call.model_ = *model;

  auto const effort = member<std::string_view>(root, "effort");
  if (!effort || !among(efforts, *effort)) {
    return fixed("effort must be low, medium, high, xhigh or max");
  }
  if (!contains(granted.efforts_, *effort)) {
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
  if (!budget || !(*budget > 0.0) || *budget > granted.max_budget_usd_) {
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

auto argv(std::string_view executable, input const& call) -> std::vector<std::string> {
  auto join = [&](std::string_view suffix) {
    auto text = std::string{};
    for (auto const& tool : call.tools_) {
      text += text.empty() ? "" : ",";
      text += tool;
      text += suffix;
    }
    return text;
  };
  auto args = std::vector<std::string>{std::string{executable},
                                       "-p",
                                       "--input-format",
                                       "text",
                                       "--output-format",
                                       "json",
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
                                       join(""),
                                       "--allowedTools",
                                       join("(./**)")};
  if (call.system_) {
    args.push_back("--append-system-prompt=" + *call.system_);
  }
  if (call.schema_) {
    args.push_back("--json-schema=" + *call.schema_);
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

} // namespace

/// @cond implementation
auto parse(std::string_view stdout_bytes, bool had_schema, std::optional<int> exit_code) -> result {
  auto out       = result{};
  out.exit_code_ = exit_code;
  if (stdout_bytes.size() > max_stdout_bytes) {
    out.outcome_ = outcome::output_limit;
    return out;
  }
  out.outcome_        = outcome::invalid_stdout;
  auto const document = session_stdout::strict_object(stdout_bytes);
  if (!document) {
    return out;
  }
  auto const     root     = document->root();
  auto const     type     = member<std::string_view>(root, "type");
  auto const     subtype  = member<std::string_view>(root, "subtype");
  auto const     is_error = member<bool>(root, "is_error");
  auto const     denials  = root.at_key("permission_denials").and_then([](json::value v) { return v.get_array(); });
  constexpr auto failures = std::array<std::string_view, 3>{"error_during_execution", "error_max_turns", "error_max_budget_usd"};
  constexpr auto retries  = std::string_view{"error_max_structured_output_retries"};
  if (type != "result" || !subtype || !is_error || !denials ||
      !(*subtype == "success" || *subtype == retries || among(failures, *subtype))) {
    return out;
  }

  read_metadata(root, out);
  for (auto const entry : *denials) {
    if (out.permission_denials_.size() == max_denials) {
      break;
    }
    auto const tool = entry.type() == json::value_type::object ? member<std::string_view>(entry, "tool_name") : std::nullopt;
    out.permission_denials_.emplace_back(tool && tool_name_valid(*tool) ? std::string{*tool} : "unknown");
  }
  if (denials->size() != 0) {
    out.outcome_ = outcome::blocked;
    return out;
  }

  auto const succeeded  = *subtype == "success" && !*is_error;
  auto       structured = std::optional<std::string>{};
  if (auto const found = root.at_key("structured_output"); found && found->type() == json::value_type::object) {
    if (auto text = json::minify(*found)) {
      structured = std::move(*text);
    }
  }
  if (*subtype == retries || (had_schema && succeeded && !structured)) {
    out.outcome_ = outcome::schema_unmet;
    return out;
  }
  if (*is_error || *subtype != "success") {
    out.outcome_ = outcome::vendor_failed;
    return out;
  }
  if (exit_code && *exit_code != 0) {
    out.outcome_ = outcome::nonzero_exit;
    return out;
  }

  auto answer = std::optional<std::string>{};
  if (had_schema) {
    answer = std::move(structured);
  } else if (auto const text = member<std::string_view>(root, "result")) {
    answer = std::string{*text};
  } else {
    return out;
  }
  if (answer->size() > max_answer_bytes) {
    out.outcome_ = outcome::answer_limit;
    return out;
  }
  out.outcome_                                 = outcome::completed;
  (had_schema ? out.structured_ : out.answer_) = std::move(answer);
  return out;
}

auto to_json(result value) -> std::expected<std::string, std::string> {
  for (auto attempt = 0; attempt < 2; ++attempt) {
    auto w = json::writer{};
    w.begin_object().key("outcome").value(name(value.outcome_));
    w.key("vendor").value("claude").key("implementation").value(implementation);
    if (value.workspace_) {
      w.key("workspace").begin_object().key("path").value(value.workspace_->path_);
      w.key("base_commit").value(value.workspace_->base_commit_).end_object();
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
    for (auto const& tool : value.permission_denials_) {
      w.begin_object().key("tool_name").value(tool).end_object();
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

} // namespace centurion::host::agent_contract
