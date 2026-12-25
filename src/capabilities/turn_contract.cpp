/// @file
/// @brief The contract of `centurion.turn@1`.
module centurion.capabilities.turn_contract;

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.capabilities.agent_contract;
import centurion.capabilities.session_stdout;

namespace centurion::capabilities::turn_contract {
namespace {

namespace json = engine::json;

constexpr auto input_schema = std::string_view{
    R"({"type":"object","required":["vendor","model","effort","messages","deadline_ms"],"additionalProperties":false,"properties":{"vendor":{"enum":["claude","codex","anthropic"]},"model":{"type":"string","pattern":"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$"},"effort":{"enum":["low","medium","high","xhigh","max"]},"system":{"type":"string","minLength":1,"maxLength":16384},"messages":{"type":"array","minItems":1,"maxItems":256,"items":{"type":"object","required":["role","content"],"additionalProperties":false,"properties":{"role":{"enum":["user","assistant"]},"content":{"type":"array","minItems":1,"items":{"type":"object","required":["type"],"properties":{"type":{"enum":["text","json","tool_use","tool_result","opaque"]}}}}}}},"tools":{"type":"array","maxItems":32,"items":{"type":"object","required":["name","description","input_schema"],"additionalProperties":false,"properties":{"name":{"type":"string","pattern":"^[a-z][a-z0-9_]{0,63}$"},"description":{"type":"string","minLength":1,"maxLength":4096},"input_schema":{"type":"object"}}}},"response_schema":{"type":"object"},"max_budget_usd":{"type":"number","exclusiveMinimum":0,"maximum":20},"deadline_ms":{"type":"integer","minimum":1000,"maximum":1500000}}})"};
constexpr auto result_schema = std::string_view{
    R"({"type":"object","required":["outcome","content","model_calls"],"additionalProperties":false,"properties":{"outcome":{"enum":["completed","refused","backend_unavailable","rate_limited","budget_exceeded","invalid_output","vendor_action_used","vendor_failed","deadline_exceeded","cancelled","evidence_failure"]},"reason":{"type":"string"},"retry_after_ms":{"type":"integer","minimum":0},"content":{"type":"array"},"stop_reason":{"enum":["end_turn","tool_use"]},"structured":{},"model_calls":{"type":"array","maxItems":1,"items":{"type":"object","required":["kind","vendor","model","latency_ms"],"properties":{"kind":{"const":"model"},"vendor":{"enum":["claude","codex","anthropic"]},"model":{"type":"string"},"usage":{"type":"object"},"cost_usd":{"type":["number","null"]},"billing":{"enum":["cli_reported","tokens_only","api_list_price","api_unpriced","codex_list_price_estimate","codex_unpriced","subscription"]},"latency_ms":{"type":"integer","minimum":0},"backend_version":{"type":["string","null"]}}}},"extras":{"type":"object"}}})"};
constexpr auto limits_schema = std::string_view{
    R"({"type":"object","required":["vendors","models","efforts","max_deadline_ms"],"additionalProperties":false,"properties":{"vendors":{"type":"array","minItems":1,"maxItems":3,"uniqueItems":true,"items":{"enum":["claude","codex","anthropic"]}},"models":{"type":"object"},"efforts":{"type":"object"},"max_budget_usd":{"type":"number","exclusiveMinimum":0,"maximum":20},"max_deadline_ms":{"type":"integer","minimum":1000,"maximum":1500000},"max_run_tokens":{"type":"object","required":["codex"],"additionalProperties":false,"properties":{"codex":{"type":"integer","minimum":1}}}}})"};

constexpr auto known_vendors = std::array<std::string_view, 3>{"claude", "codex", "anthropic"};
constexpr auto effort_levels = std::array<std::string_view, 5>{"low", "medium", "high", "xhigh", "max"};

constexpr auto limit_keys =
    std::array<std::string_view, 6>{"vendors", "models", "efforts", "max_budget_usd", "max_deadline_ms", "max_run_tokens"};
constexpr auto input_keys = std::array<std::string_view, 9>{
    "vendor", "model", "effort", "system", "messages", "tools", "response_schema", "max_budget_usd", "deadline_ms"};

auto fixed(std::string_view reason) -> std::unexpected<std::string> {
  return std::unexpected{std::string{reason}};
}

auto among(std::span<std::string_view const> keys, std::string_view key) -> bool {
  return std::ranges::find(keys, key) != keys.end();
}

auto string_of(json::value v) -> std::optional<std::string> {
  auto const text = v.get<std::string_view>();
  return text ? std::optional<std::string>{std::string{*text}} : std::nullopt;
}

auto minified(json::value v) -> std::optional<std::string> {
  auto text = json::minify(v);
  return text ? std::optional<std::string>{std::move(*text)} : std::nullopt;
}

auto model_name_valid(std::string_view name) -> bool {
  auto const word = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
  return !name.empty() && name.size() <= 64 && word(name.front()) &&
         std::ranges::all_of(name, [&](char c) { return word(c) || c == '.' || c == '_' || c == '-'; });
}

auto tool_name_valid(std::string_view name) -> bool {
  return !name.empty() && name.size() <= 64 && name.front() >= 'a' && name.front() <= 'z' &&
         std::ranges::all_of(name, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; });
}

// One block of a message: its type, and its checks. The ids of a `tool_use` and the ids a
// `tool_result` answers are collected for the pairing rule.
auto check_block(json::value block, std::string_view role, std::vector<std::string>& uses, std::vector<std::string>& results)
    -> std::expected<void, std::string> {
  auto const object = block.get_object();
  auto const type   = block.at_key("type").and_then([](json::value v) { return v.get<std::string_view>(); });
  if (!object || !type) {
    return fixed("every block must be an object with a type");
  }
  auto const keys = [&](std::initializer_list<std::string_view> allowed) {
    for (auto const entry : *object) {
      if (std::ranges::find(allowed, entry.key_) == allowed.end()) {
        return false;
      }
    }
    return true;
  };
  if (*type == "text") {
    if (!keys({"type", "text"}) || !block.at_key("text").and_then([](json::value v) { return v.get<std::string_view>(); })) {
      return fixed("a text block has exactly type and text");
    }
    return {};
  }
  if (*type == "json") {
    if (role != "assistant" || !keys({"type", "value"}) || !block.at_key("value")) {
      return fixed("a json block has exactly type and value, in an assistant message");
    }
    return {};
  }
  if (*type == "tool_use") {
    auto const id   = block.at_key("id").and_then([](json::value v) { return v.get<std::string_view>(); });
    auto const name = block.at_key("name").and_then([](json::value v) { return v.get<std::string_view>(); });
    auto const args = block.at_key("input").and_then([](json::value v) { return v.get_object(); });
    if (role != "assistant" || !keys({"type", "id", "name", "input"}) || !id || id->empty() || id->size() > 64 || !name ||
        !tool_name_valid(*name) || !args) {
      return fixed("a tool_use block has type, id, a tool name and an input object, in an assistant message");
    }
    uses.emplace_back(*id);
    return {};
  }
  if (*type == "tool_result") {
    auto const id      = block.at_key("tool_use_id").and_then([](json::value v) { return v.get<std::string_view>(); });
    auto const content = block.at_key("content").and_then([](json::value v) { return v.get_array(); });
    auto const error   = block.at_key("is_error").and_then([](json::value v) { return v.get<bool>(); });
    if (role != "user" || !keys({"type", "tool_use_id", "content", "is_error"}) || !id || !content || !error) {
      return fixed("a tool_result block has type, tool_use_id, content and is_error, in a user message");
    }
    for (auto const inner : *content) {
      auto const inner_type = inner.at_key("type").and_then([](json::value v) { return v.get<std::string_view>(); });
      auto       ignored    = std::vector<std::string>{};
      if (!inner_type || (*inner_type != "text" && *inner_type != "json")) {
        return fixed("a tool_result's content holds only text and json blocks");
      }
      if (auto checked = check_block(inner, *inner_type == "json" ? "assistant" : role, ignored, ignored); !checked) {
        return checked;
      }
    }
    results.emplace_back(*id);
    return {};
  }
  if (*type == "opaque") {
    // A block the anthropic vendor keeps as it came, such as a thinking block.
    auto const vendor = block.at_key("vendor").and_then([](json::value v) { return v.get<std::string_view>(); });
    auto const inner  = block.at_key("block");
    auto const kind   = inner.and_then([](json::value v) { return v.at_key("type"); }).and_then([](json::value v) {
      return v.get<std::string_view>();
    });
    if (role != "assistant" || !keys({"type", "vendor", "block"}) || vendor != "anthropic" || !inner || !inner->get_object() ||
        !kind || (*kind != "thinking" && *kind != "redacted_thinking")) {
      return fixed("an opaque block has type, vendor anthropic and a thinking or redacted_thinking block, in an assistant "
                   "message");
    }
    return {};
  }
  return fixed("a block's type is text, json, tool_use, tool_result or opaque");
}

// The messages, and the pairing rule: the tool results of a user message answer exactly the tool uses of the assistant
// message just before it, each once.
auto check_messages(json::value messages) -> std::expected<void, std::string> {
  auto const list = messages.get_array();
  if (!list || list->size() == 0 || list->size() > max_messages) {
    return fixed("messages must be 1 to 256 messages");
  }
  auto pending = std::vector<std::string>{};
  for (auto const message : *list) {
    auto const object  = message.get_object();
    auto const role    = message.at_key("role").and_then([](json::value v) { return v.get<std::string_view>(); });
    auto const content = message.at_key("content").and_then([](json::value v) { return v.get_array(); });
    if (!object || !role || (*role != "user" && *role != "assistant") || !content || content->size() == 0) {
      return fixed("a message has a role, user or assistant, and a non-empty content array");
    }
    for (auto const entry : *object) {
      if (entry.key_ != "role" && entry.key_ != "content") {
        return fixed("a message has exactly role and content");
      }
    }
    auto uses    = std::vector<std::string>{};
    auto results = std::vector<std::string>{};
    for (auto const block : *content) {
      if (auto checked = check_block(block, *role, uses, results); !checked) {
        return checked;
      }
    }
    auto sorted_pending = pending;
    auto sorted_results = results;
    std::ranges::sort(sorted_pending);
    std::ranges::sort(sorted_results);
    if (sorted_pending != sorted_results) {
      return fixed("every tool_use of an assistant message needs exactly one tool_result in the next message, and every "
                   "tool_result answers one of them");
    }
    auto unique = uses;
    std::ranges::sort(unique);
    if (std::ranges::adjacent_find(unique) != unique.end()) {
      return fixed("tool_use ids are unique within a message");
    }
    pending = std::move(uses);
  }
  if (!pending.empty()) {
    return fixed("the conversation ends with tool uses that have no results");
  }
  auto last_role = std::string_view{};
  for (auto const message : *list) {
    last_role = message.at_key("role").and_then([](json::value v) { return v.get<std::string_view>(); }).value_or("");
  }
  if (last_role != "user") {
    return fixed("the conversation ends with a user message");
  }
  return {};
}

auto empty_object() -> json::document {
  return *json::document::parse("{}");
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
  return engine::crypto::sha256_hex(input_schema);
}

auto result_schema_sha256() -> std::string {
  return engine::crypto::sha256_hex(result_schema);
}

auto validate_limits(std::string_view text) -> std::expected<limits, std::string> {
  if (text.empty() || text.size() > 8'192) {
    return fixed("limits are empty or too large");
  }
  auto const document = session_stdout::strict_object(text);
  if (!document) {
    return fixed("limits are not one JSON object with unique keys");
  }
  auto const root   = document->root();
  auto const object = root.get_object();
  if (!object) {
    return fixed("limits are not one JSON object with unique keys");
  }
  for (auto const entry : *object) {
    if (!among(limit_keys, entry.key_)) {
      return fixed("limits may have only vendors, models, efforts, max_budget_usd, max_deadline_ms and max_run_tokens");
    }
  }
  auto const vendor_list = root.at_key("vendors").and_then([](json::value v) { return v.get_array(); });
  if (!vendor_list) {
    return fixed("vendors must be 1 to 3 unique vendors from claude, codex and anthropic");
  }
  auto named = std::vector<std::string>{};
  for (auto const each : *vendor_list) {
    auto const vendor = each.get<std::string_view>();
    if (!vendor || !among(known_vendors, *vendor) || std::ranges::find(named, *vendor) != named.end()) {
      return fixed("vendors must be 1 to 3 unique vendors from claude, codex and anthropic");
    }
    named.emplace_back(*vendor);
  }
  auto const anthropic = std::ranges::find(named, "anthropic") != named.end();
  auto const claude    = std::ranges::find(named, "claude") != named.end();
  auto       granted   = limits{};

  // The agent grant's version 2 rules decide the CLI vendors, their models and efforts, the budget a Claude grant
  // requires, the deadline and the token ceiling: those members, with a placeholder repository and
  // tool, go through its validator. The anthropic vendor is checked here, so the agent activity's
  // grant never names it.
  auto cli = named;
  std::erase(cli, "anthropic");
  if (!cli.empty()) {
    auto w = json::writer{};
    w.begin_object();
    for (auto const entry : *object) {
      if (entry.key_ == "vendors") {
        w.key("vendors").begin_array();
        for (auto const& vendor : cli) {
          w.value(std::string_view{vendor});
        }
        w.end_array();
      } else if ((entry.key_ == "models" || entry.key_ == "efforts") && anthropic && entry.value_.get_object()) {
        w.key(entry.key_).begin_object();
        for (auto const inner : *entry.value_.get_object()) {
          if (inner.key_ != "anthropic") {
            w.key(inner.key_).value(inner.value_);
          }
        }
        w.end_object();
      } else if (entry.key_ == "max_budget_usd" && anthropic && !claude) {
        continue;
      } else {
        w.key(entry.key_).value(entry.value_);
      }
    }
    w.key("repository").value("/turn").key("tools").begin_array().value("Read").end_array().end_object();
    auto const agent_text = w.finish();
    if (!agent_text) {
      return fixed("limits could not be read");
    }
    auto const agent = agent_contract::validate_limits(*agent_text);
    if (!agent) {
      return std::unexpected{agent.error()};
    }
    granted = limits{.vendors_              = agent->vendors_,
                     .models_               = agent->models_,
                     .efforts_              = agent->efforts_,
                     .max_budget_usd_       = agent->max_budget_usd_,
                     .max_deadline_ms_      = agent->max_deadline_ms_,
                     .codex_max_run_tokens_ = agent->codex_max_run_tokens_};
  } else {
    auto const deadline = root.at_key("max_deadline_ms").and_then([](json::value v) { return v.get<std::uint64_t>(); });
    if (!deadline || *deadline < 1'000 || *deadline > 1'500'000) {
      return fixed("max_deadline_ms must be from 1000 to 1500000");
    }
    for (auto const key : {std::string_view{"models"}, std::string_view{"efforts"}}) {
      auto const keyed = root.at_key(key).and_then([](json::value v) { return v.get_object(); });
      if (!keyed || keyed->size() != 1) {
        return fixed("models and efforts must be objects keyed by exactly the granted vendors");
      }
    }
    if (root.at_key("max_run_tokens")) {
      return fixed("max_run_tokens must be {\"codex\": 1 to 1000000000}, with codex granted");
    }
    granted.max_deadline_ms_ = *deadline;
  }
  if (!anthropic) {
    return granted;
  }

  // The anthropic vendor's models (exact API model IDs), efforts and optional budget.
  auto const listed = [&](std::string_view key) {
    return root.at_key(key).and_then([](json::value v) { return v.at_key("anthropic"); });
  };
  auto       models     = std::vector<std::string>{};
  auto const model_list = listed("models").and_then([](json::value v) { return v.get_array(); });
  if (!model_list || model_list->size() == 0 || model_list->size() > agent_contract::max_models) {
    return fixed("models.anthropic must be 1 to 16 unique model IDs");
  }
  for (auto const each : *model_list) {
    auto const model = each.get<std::string_view>();
    if (!model || !model_name_valid(*model) || std::ranges::find(models, *model) != models.end()) {
      return fixed("models.anthropic must be 1 to 16 unique model IDs");
    }
    models.emplace_back(*model);
  }
  auto       levels      = std::vector<std::string>{};
  auto const effort_list = listed("efforts").and_then([](json::value v) { return v.get_array(); });
  if (!effort_list || effort_list->size() == 0) {
    return fixed("efforts.anthropic must be unique levels from low, medium, high, xhigh and max");
  }
  for (auto const each : *effort_list) {
    auto const level = each.get<std::string_view>();
    if (!level || !among(effort_levels, *level) || std::ranges::find(levels, *level) != levels.end()) {
      return fixed("efforts.anthropic must be unique levels from low, medium, high, xhigh and max");
    }
    levels.emplace_back(*level);
  }
  if (!claude) {
    if (auto const budget = root.at_key("max_budget_usd")) {
      auto const amount = budget->get<double>();
      if (!amount || !(*amount > 0.0) || *amount > 20.0) {
        return fixed("max_budget_usd must be above 0 and at most 20");
      }
      granted.max_budget_usd_ = *amount;
    }
  }
  // The vendors keep the grant's order.
  granted.vendors_ = named;
  granted.models_.emplace_back("anthropic", std::move(models));
  granted.efforts_.emplace_back("anthropic", std::move(levels));
  return granted;
}

auto validate_input(std::string_view text, limits const& granted) -> std::expected<input, std::string> {
  if (text.empty() || text.size() > max_input_bytes) {
    return fixed("the input is empty or larger than 256 KiB");
  }
  auto const document = session_stdout::strict_object(text);
  if (!document) {
    return fixed("the input is not one JSON object with unique keys");
  }
  auto const root   = document->root();
  auto const object = root.get_object();
  if (!object) {
    return fixed("the input is not one JSON object with unique keys");
  }
  for (auto const entry : *object) {
    if (!among(input_keys, entry.key_)) {
      return fixed("the input may have only vendor, model, effort, system, messages, tools, response_schema, "
                   "max_budget_usd and deadline_ms");
    }
  }
  auto call   = input{};
  auto vendor = root.at_key("vendor").transform(string_of).value_or(std::nullopt);
  auto model  = root.at_key("model").transform(string_of).value_or(std::nullopt);
  auto effort = root.at_key("effort").transform(string_of).value_or(std::nullopt);
  if (!vendor || std::ranges::find(granted.vendors_, *vendor) == granted.vendors_.end()) {
    return fixed("vendor must be one the grant names");
  }
  auto const& models  = agent_contract::for_vendor(granted.models_, *vendor);
  auto const& efforts = agent_contract::for_vendor(granted.efforts_, *vendor);
  if (!model || std::ranges::find(models, *model) == models.end()) {
    return fixed("model must be one the grant names for the vendor");
  }
  if (!effort || std::ranges::find(efforts, *effort) == efforts.end()) {
    return fixed("effort must be one the grant names for the vendor");
  }
  call.vendor_ = std::move(*vendor);
  call.model_  = std::move(*model);
  call.effort_ = std::move(*effort);

  if (auto const system = root.at_key("system")) {
    auto text_value = string_of(*system);
    if (!text_value || text_value->empty() || text_value->size() > 16'384 || text_value->contains('\0')) {
      return fixed("system must be 1 to 16384 bytes of text");
    }
    call.system_ = std::move(*text_value);
  }

  auto const deadline = root.at_key("deadline_ms").and_then([](json::value v) { return v.get<std::uint64_t>(); });
  if (!deadline || *deadline < 1'000 || *deadline > granted.max_deadline_ms_) {
    return fixed("deadline_ms must be from 1000 to the grant's max_deadline_ms");
  }
  call.deadline_ms_ = *deadline;
  auto const budget = root.at_key("max_budget_usd").and_then([](json::value v) { return v.get<double>(); });
  if (call.vendor_ == "claude") {
    if (!budget || !(*budget > 0.0) || !granted.max_budget_usd_ || *budget > *granted.max_budget_usd_) {
      return fixed("a Claude turn needs max_budget_usd above 0 and at most the grant's");
    }
    call.max_budget_usd_ = *budget;
  } else if (call.vendor_ == "anthropic") {
    // Optional: with it the vendor stops the stream when the running cost passes it.
    if (root.at_key("max_budget_usd")) {
      if (!budget || !(*budget > 0.0) || !granted.max_budget_usd_ || *budget > *granted.max_budget_usd_) {
        return fixed("an anthropic turn's max_budget_usd must be above 0 and at most the grant's");
      }
      call.max_budget_usd_ = *budget;
    }
  } else if (root.at_key("max_budget_usd")) {
    return fixed("a Codex turn takes no max_budget_usd: Codex reports no dollars");
  }

  auto const messages = root.at_key("messages");
  if (!messages) {
    return fixed("messages are required");
  }
  if (auto checked = check_messages(*messages); !checked) {
    return std::unexpected{checked.error()};
  }
  auto messages_text = minified(*messages);
  if (!messages_text) {
    return fixed("messages could not be read");
  }
  call.messages_ = std::move(*messages_text);

  if (auto const tools = root.at_key("tools")) {
    auto const list = tools->get_array();
    if (!list || list->size() > max_tools) {
      return fixed("tools must be at most 32 definitions");
    }
    for (auto const each : *list) {
      auto name        = each.at_key("name").transform(string_of).value_or(std::nullopt);
      auto description = each.at_key("description").transform(string_of).value_or(std::nullopt);
      auto schema      = each.at_key("input_schema").and_then([](json::value v) { return v.get_object(); });
      auto object_keys = each.get_object();
      if (!name || !tool_name_valid(*name) || !description || description->empty() || description->size() > 4'096 || !schema ||
          !object_keys || object_keys->size() != 3) {
        return fixed("a tool has exactly a name, a description and an input_schema object");
      }
      if (std::ranges::find(call.tools_, *name, &tool::name_) != call.tools_.end()) {
        return fixed("tool names are unique");
      }
      auto schema_text = minified(*each.at_key("input_schema"));
      if (!schema_text) {
        return fixed("a tool's input_schema could not be read");
      }
      call.tools_.push_back(tool{std::move(*name), std::move(*description), std::move(*schema_text)});
    }
  }
  if (auto const schema = root.at_key("response_schema")) {
    if (!schema->get_object()) {
      return fixed("response_schema must be an object");
    }
    call.response_schema_ = minified(*schema);
  }

  // Codex takes only the strict subset, so a Codex turn's reply schema is checked whole.
  if (call.vendor_ == "codex") {
    if (auto const reply = reply_schema(call)) {
      if (auto const where = agent_contract::strict_schema_violation(*reply)) {
        return fixed("a Codex turn's response_schema and tool input schemas must be in the strict subset: every object "
                     "lists all its properties in required and sets additionalProperties to false, and every const has a type");
      }
    }
  }

  auto transcript = render_transcript(call.messages_);
  if (!transcript) {
    return fixed("messages could not be rendered");
  }
  if (transcript->size() > max_transcript_bytes) {
    return fixed("the conversation is longer than 384 KiB once rendered");
  }
  call.transcript_ = std::move(*transcript);
  return call;
}

auto render_transcript(std::string_view messages_json) -> std::optional<std::string> {
  auto const document = json::document::parse(messages_json);
  if (!document) {
    return std::nullopt;
  }
  auto const list = document->root().get_array();
  if (!list) {
    return std::nullopt;
  }
  auto out = std::string{};
  for (auto const message : *list) {
    auto const role    = message.at_key("role").and_then([](json::value v) { return v.get<std::string_view>(); });
    auto const content = message.at_key("content").and_then([](json::value v) { return v.get_array(); });
    if (!role || !content) {
      return std::nullopt;
    }
    out += std::format("<message role=\"{}\">\n", *role);
    for (auto const block : *content) {
      auto const type = block.at_key("type").and_then([](json::value v) { return v.get<std::string_view>(); });
      if (!type) {
        return std::nullopt;
      }
      if (*type == "opaque") {
        // Another vendor's own data: the CLI vendors never see it.
        continue;
      }
      if (*type == "text") {
        auto const text = block.at_key("text").and_then([](json::value v) { return v.get<std::string_view>(); });
        if (!text) {
          return std::nullopt;
        }
        out += *text;
        out += '\n';
        continue;
      }
      auto const line = json::minify(block);
      if (!line) {
        return std::nullopt;
      }
      out += std::format("<block type=\"{}\">{}</block>\n", *type, *line);
    }
    out += "</message>\n";
  }
  return out;
}

auto reply_schema(input const& call) -> std::optional<std::string> {
  if (call.tools_.empty() && !call.response_schema_) {
    return std::nullopt;
  }
  auto const answer = call.response_schema_.value_or(R"({"type":"string"})");
  auto       schema = std::format(
      R"({{"type":"object","required":["answer"{}],"additionalProperties":false,"properties":{{"answer":{{"anyOf":[{},{{"type":"null"}}]}})",
      call.tools_.empty() ? "" : R"(,"tool_calls")", answer);
  if (!call.tools_.empty()) {
    auto branches = std::string{};
    for (auto const& each : call.tools_) {
      branches += branches.empty() ? "" : ",";
      branches += std::format(
          R"({{"type":"object","required":["name","input"],"additionalProperties":false,"properties":{{"name":{{"type":"string","const":"{}"}},"input":{}}}}})",
          each.name_, each.input_schema_);
    }
    schema +=
        std::format(R"(,"tool_calls":{{"anyOf":[{{"type":"array","items":{{"anyOf":[{}]}}}},{{"type":"null"}}]}})", branches);
  }
  schema += "}}";
  return schema;
}

namespace {

// The most bytes of tool descriptions a turn's system text carries: it is one command-line argument of the vendor's
// program, which the system bounds.
constexpr std::size_t listed_descriptions_max = 64 * 1024;

/// What each tool does. The reply schema carries only a tool's name and input, and a model that is not told more takes a
/// listed tool for one of its own and calls it by name, which runs nothing.
auto tool_list(std::vector<tool> const& tools) -> std::string {
  auto       out = std::string{"The tools listed here are not functions you can call. To use one, reply in the given JSON schema "
                               "with `tool_calls` holding its name and input.\n"};
  auto const each_max = listed_descriptions_max / tools.size();
  for (auto const& each : tools) {
    auto size = std::min(each.description_.size(), each_max);
    // Never cut inside a UTF-8 character.
    while (size < each.description_.size() && size > 0 &&
           (static_cast<unsigned char>(each.description_[size]) & 0xC0U) == 0x80U) {
      --size;
    }
    out += std::format("- {}: {}\n", each.name_, std::string_view{each.description_}.substr(0, size));
  }
  return out;
}

} // namespace

auto agent_input(input const& call) -> agent_contract::input {
  auto system = call.system_.value_or(std::string{});
  system += system.empty() ? "" : "\n\n";
  if (!call.tools_.empty()) {
    system += tool_list(call.tools_) + "\n";
  }
  system += turn_note;
  return agent_contract::input{.contract_       = 2,
                               .vendor_         = call.vendor_,
                               .prompt_         = call.transcript_,
                               .model_          = call.model_,
                               .effort_         = call.effort_,
                               .tools_          = {},
                               .schema_         = reply_schema(call),
                               .system_         = std::move(system),
                               .max_budget_usd_ = call.max_budget_usd_,
                               .deadline_ms_    = call.deadline_ms_,
                               .commands_       = false};
}

auto to_result(input const& call, agent_contract::result const& ran, run_facts const& facts)
    -> std::expected<std::string, std::string> {
  using agent_contract::outcome;
  auto status = std::string_view{"completed"};
  auto reason = std::optional<std::string>{};
  switch (ran.outcome_) {
  case outcome::completed:
    break;
  case outcome::blocked:
    status = "vendor_action_used";
    reason = "the vendor asked to use a tool of its own";
    break;
  case outcome::schema_unmet:
  case outcome::invalid_stdout:
  case outcome::answer_limit:
  case outcome::output_limit:
    status = "invalid_output";
    reason = std::string{agent_contract::name(ran.outcome_)};
    break;
  case outcome::vendor_failed:
  case outcome::nonzero_exit:
    status = "vendor_failed";
    reason = std::string{agent_contract::name(ran.outcome_)};
    break;
  case outcome::timed_out:
    status = "deadline_exceeded";
    break;
  case outcome::cancelled:
    status = "cancelled";
    break;
  case outcome::evidence_failure:
    status = "evidence_failure";
    break;
  case outcome::launch_failure:
    status = "backend_unavailable";
    reason = ran.reason_ ? std::string{agent_contract::name(*ran.reason_)} : std::string{"launch_failure"};
    break;
  }
  // A Codex turn has no tool, so any command it ran used the vendor's own shell.
  if (status == "completed" && !ran.commands_.empty()) {
    status = "vendor_action_used";
    reason = "the vendor ran a command";
  }

  auto content     = std::string{"[]"};
  auto stop_reason = std::optional<std::string_view>{};
  auto structured  = std::optional<std::string>{};
  if (status == "completed") {
    auto const schema = reply_schema(call);
    if (!schema) {
      auto w      = json::writer{};
      auto text   = w.begin_array()
                        .begin_object()
                        .key("type")
                        .value("text")
                        .key("text")
                        .value(std::string_view{ran.answer_.value_or("")})
                        .end_object()
                        .end_array()
                        .finish();
      content     = text ? *text : "[]";
      stop_reason = "end_turn";
    } else {
      auto const reply  = json::document::parse(ran.structured_.value_or(""));
      auto       answer = std::optional<json::value>{};
      auto       calls  = std::optional<json::array>{};
      if (reply) {
        if (auto found = reply->root().at_key("answer")) {
          answer = *found;
        }
        if (auto found = reply->root().at_key("tool_calls").and_then([](json::value v) { return v.get_array(); })) {
          calls = *found;
        }
      }
      auto w = json::writer{};
      w.begin_array();
      if (calls && calls->size() > 0) {
        if (calls->size() > max_tool_calls) {
          status = "invalid_output";
          reason = "more than 16 tool calls in one reply";
        }
        auto index = std::size_t{};
        for (auto const each : *calls) {
          auto const name = each.at_key("name").and_then([](json::value v) { return v.get<std::string_view>(); });
          auto const args = each.at_key("input");
          // A name the turn did not list still becomes a tool_use: the loop answers it with an error result the model
          // can correct.
          if (!name || !tool_name_valid(*name) || !args || !args->get_object()) {
            status = "invalid_output";
            reason = "a tool call has no valid tool name or no input object";
            break;
          }
          w.begin_object()
              .key("type")
              .value("tool_use")
              .key("id")
              .value(std::string_view{std::format("tu_{}_{}", facts.call_id_, index++)})
              .key("name")
              .value(*name)
              .key("input")
              .value(*args)
              .end_object();
        }
        stop_reason = "tool_use";
      } else if (answer && answer->type() != json::value_type::null) {
        if (call.response_schema_) {
          w.begin_object().key("type").value("json").key("value").value(*answer).end_object();
          structured = json::minify(*answer).value_or("null");
        } else {
          auto const text = answer->get<std::string_view>();
          w.begin_object().key("type").value("text").key("text").value(text.value_or("")).end_object();
        }
        stop_reason = "end_turn";
      } else {
        status = "invalid_output";
        reason = "the reply has neither an answer nor tool calls";
      }
      w.end_array();
      auto text = w.finish();
      content   = status == "completed" && text ? *text : "[]";
      if (status != "completed") {
        stop_reason.reset();
        structured.reset();
      }
    }
  }

  auto w = json::writer{};
  w.begin_object().key("outcome").value(status);
  if (reason) {
    w.key("reason").value(std::string_view{*reason});
  }
  auto const blocks = json::document::parse(content);
  w.key("content");
  if (blocks) {
    w.value(blocks->root());
  } else {
    w.begin_array().end_array();
  }
  if (stop_reason) {
    w.key("stop_reason").value(*stop_reason);
  }
  if (structured) {
    auto const value = json::document::parse(*structured);
    if (value) {
      w.key("structured").value(value->root());
    }
  }
  w.key("model_calls").begin_array();
  if (status != "backend_unavailable") {
    w.begin_object()
        .key("kind")
        .value("model")
        .key("vendor")
        .value(std::string_view{call.vendor_})
        .key("model")
        .value(std::string_view{ran.model_.value_or(call.model_)});
    if (ran.usage_) {
      w.key("usage").begin_object();
      auto const count = [&](std::string_view key, std::optional<std::uint64_t> value) {
        w.key(key);
        if (value) {
          w.value(*value);
        } else {
          w.null();
        }
      };
      count("input_tokens", ran.usage_->input_tokens_);
      count("output_tokens", ran.usage_->output_tokens_);
      count("cache_read_tokens", ran.usage_->cache_read_tokens_);
      count("cache_write_tokens", ran.usage_->cache_write_tokens_);
      w.end_object();
    }
    // Codex reports tokens and no cost: the host's estimate, or none, is the call's cost.
    auto const cost = call.vendor_ == "codex" ? (ran.billed_ ? ran.billed_->cost_usd_ : std::nullopt) : ran.cost_usd_;
    w.key("cost_usd");
    if (cost) {
      w.value(*cost);
    } else {
      w.null();
    }
    w.key("billing").value(call.vendor_ != "codex"
                               ? std::string_view{"cli_reported"}
                               : std::string_view{ran.billed_ ? std::string_view{ran.billed_->billing_} : "codex_unpriced"});
    w.key("latency_ms").value(facts.latency_ms_);
    w.key("backend_version");
    if (facts.backend_version_) {
      w.value(std::string_view{*facts.backend_version_});
    } else {
      w.null();
    }
    w.end_object();
  }
  w.end_array();
  w.key("extras").value(empty_object().root());
  w.end_object();
  auto text = w.finish();
  if (!text) {
    return fixed("the turn result could not be encoded");
  }
  return std::move(*text);
}
/// @endcond

} // namespace centurion::capabilities::turn_contract
