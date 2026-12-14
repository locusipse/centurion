module centurion.host.session_stdout;

import std;
import centurion.engine.json;

namespace centurion::host::session_stdout {
namespace {

namespace json = centurion::engine::json;

constexpr std::size_t max_bytes  = 4 * 1024 * 1024;
constexpr std::size_t max_events = 65'536;

template <typename T> [[nodiscard]] auto field(json::value object, std::string_view key) -> std::expected<T, json::error> {
  return object.at_key(key).and_then([](json::value value) { return value.get<T>(); });
}

[[nodiscard]] auto has_text(json::value object, std::string_view key) -> bool {
  auto const value = field<std::string_view>(object, key);
  return value && !value->empty();
}

// The JSON reader keeps the last value for a repeated key. Compare the
// original and parsed top-level member counts before reading the envelope.
[[nodiscard]] auto envelope(std::string_view text) -> std::optional<json::document> {
  auto parsed = json::document::parse(text);
  if (!parsed) {
    return std::nullopt;
  }
  auto const root = parsed->root().get_object();
  if (!root) {
    return std::nullopt;
  }

  std::size_t members = 0;
  std::size_t depth   = 0;
  bool        quoted  = false;
  bool        escaped = false;
  for (auto const ch : text) {
    if (quoted) {
      if (escaped) {
        escaped = false;
      } else if (ch == '\\') {
        escaped = true;
      } else if (ch == '"') {
        quoted = false;
      }
      continue;
    }
    switch (ch) {
    case '"':
      quoted = true;
      break;
    case '{':
    case '[':
      ++depth;
      break;
    case '}':
    case ']':
      --depth;
      break;
    case ':':
      members += depth == 1;
      break;
    default:
      break;
    }
  }
  if (members != root->size()) {
    return std::nullopt;
  }
  return std::optional{std::move(*parsed)};
}

enum class codex_phase { awaiting_thread, awaiting_turn, active, completed, failed };

[[nodiscard]] auto usage_valid(json::value event) -> bool {
  auto const usage = event.at_key("usage");
  return usage && field<std::uint64_t>(*usage, "input_tokens") && field<std::uint64_t>(*usage, "cached_input_tokens") &&
         field<std::uint64_t>(*usage, "output_tokens");
}

[[nodiscard]] auto uuid_text(std::string_view value) -> bool {
  return value.size() == 36U &&
         std::ranges::all_of(value, [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || ch == '-'; });
}

// The last agent message and each completed command, from one `item.completed` event of an active turn.
auto collect(json::value item, codex_turn& turn) -> void {
  auto const kind = field<std::string_view>(item, "type");
  if (kind == "agent_message") {
    if (auto const text = field<std::string_view>(item, "text")) {
      turn.message_ = std::string{*text};
    }
  } else if (kind == "command_execution") {
    auto entry = codex_command{};
    if (auto const command = field<std::string_view>(item, "command")) {
      entry.command_ = *command;
    }
    if (auto const code = field<std::int64_t>(item, "exit_code");
        code && *code >= std::numeric_limits<int>::min() && *code <= std::numeric_limits<int>::max()) {
      entry.exit_code_ = static_cast<int>(*code);
    }
    if (auto const status = field<std::string_view>(item, "status")) {
      entry.status_ = *status;
    }
    turn.commands_.push_back(std::move(entry));
  }
}

[[nodiscard]] auto codex(std::string_view bytes) -> codex_turn {
  auto turn     = codex_turn{};
  auto phase    = codex_phase::awaiting_thread;
  auto identity = std::string{};
  bool fatal    = false;
  auto invalid  = [&turn] {
    turn          = codex_turn{};
    turn.outcome_ = outcome::invalid;
    return turn;
  };

  for (std::size_t events = 0; !bytes.empty(); ++events) {
    if (events == max_events || phase == codex_phase::completed || phase == codex_phase::failed) {
      return invalid();
    }

    auto const newline = bytes.find('\n');
    auto const event   = envelope(bytes.substr(0, newline));
    bytes              = newline == std::string_view::npos ? std::string_view{} : bytes.substr(newline + 1);
    if (!event) {
      return invalid();
    }
    auto const root = event->root();
    auto const type = field<std::string_view>(root, "type");
    if (!type) {
      return invalid();
    }

    if (*type == "error" && has_text(root, "message")) {
      fatal = true;
    } else if (*type == "thread.started" && phase == codex_phase::awaiting_thread && !fatal && has_text(root, "thread_id")) {
      if (auto const value = *field<std::string_view>(root, "thread_id"); uuid_text(value)) {
        identity = value;
      }
      phase = codex_phase::awaiting_turn;
    } else if (*type == "turn.started" && phase == codex_phase::awaiting_turn && !fatal) {
      phase = codex_phase::active;
    } else if (*type == "turn.completed" && phase == codex_phase::active && !fatal && usage_valid(root)) {
      auto const values              = *root.at_key("usage");
      turn.usage_.input_tokens_      = *field<std::uint64_t>(values, "input_tokens");
      turn.usage_.output_tokens_     = *field<std::uint64_t>(values, "output_tokens");
      turn.usage_.cache_read_tokens_ = *field<std::uint64_t>(values, "cached_input_tokens");
      phase                          = codex_phase::completed;
    } else if (*type == "turn.failed" && phase == codex_phase::active) {
      auto const error = root.at_key("error");
      if (!error || !has_text(*error, "message")) {
        return invalid();
      }
      phase = codex_phase::failed;
    } else if (*type == "item.started" || *type == "item.updated" || *type == "item.completed") {
      auto const item = root.at_key("item");
      if (!item || !has_text(*item, "id") || !has_text(*item, "type")) {
        return invalid();
      }
      // Codex can emit nonfatal deprecation and configuration notices before the turn starts.
      auto const notice = *type == "item.completed" && field<std::string_view>(*item, "type") == "error";
      if (phase != codex_phase::active && !(notice && phase == codex_phase::awaiting_turn)) {
        return invalid();
      }
      if (*type == "item.completed" && phase == codex_phase::active) {
        collect(*item, turn);
      }
    } else {
      return invalid();
    }
  }

  turn.thread_ = std::move(identity);
  if (phase == codex_phase::completed) {
    turn.outcome_ = outcome::completed;
    return turn;
  }
  if (fatal || phase == codex_phase::failed) {
    turn.outcome_ = outcome::failed;
    turn.usage_   = {};
    return turn;
  }
  return invalid();
}

[[nodiscard]] auto claude(std::string_view bytes, measurements& usage) -> outcome {
  auto const result = envelope(bytes);
  if (!result) {
    return outcome::invalid;
  }
  auto const root     = result->root();
  auto const subtype  = field<std::string_view>(root, "subtype");
  auto const is_error = field<bool>(root, "is_error");
  auto const denials  = root.at_key("permission_denials").and_then([](json::value value) { return value.get_array(); });
  if (field<std::string_view>(root, "type") != "result" || !has_text(root, "session_id") || !subtype || !is_error || !denials) {
    return outcome::invalid;
  }

  // Claude reports some failures as a success subtype with is_error set.
  if (*subtype == "success") {
    if (!field<std::string_view>(root, "result")) {
      return outcome::invalid;
    }
    if (denials->size() != 0) {
      return outcome::blocked;
    }
    if (*is_error) {
      return outcome::failed;
    }
    if (auto const values = root.at_key("usage")) {
      auto tokens = [&](std::string_view key) -> std::optional<std::uint64_t> {
        auto const number = field<std::uint64_t>(*values, key);
        return number ? std::optional{*number} : std::nullopt;
      };
      usage.input_tokens_       = tokens("input_tokens");
      usage.output_tokens_      = tokens("output_tokens");
      usage.cache_read_tokens_  = tokens("cache_read_input_tokens");
      usage.cache_write_tokens_ = tokens("cache_creation_input_tokens");
    }
    if (auto const cost = field<double>(root, "total_cost_usd"); cost && std::isfinite(*cost) && *cost >= 0) {
      usage.cost_usd_ = *cost;
    }
    return outcome::completed;
  }
  if (*subtype == "error_during_execution" || *subtype == "error_max_turns" || *subtype == "error_max_budget_usd" ||
      *subtype == "error_max_structured_output_retries") {
    return outcome::failed;
  }
  return outcome::invalid;
}

// The text of a tool result's `content`: a string, or the text blocks of an array joined.
[[nodiscard]] auto content_text(json::value block) -> std::string {
  auto const content = block.at_key("content");
  if (!content) {
    return {};
  }
  if (auto const text = content->get<std::string_view>()) {
    return std::string{*text};
  }
  auto out = std::string{};
  if (auto const parts = content->get_array()) {
    for (auto const part : *parts) {
      if (part.type() == json::value_type::object) {
        if (auto const text = field<std::string_view>(part, "text")) {
          out += *text;
        }
      }
    }
  }
  return out;
}

// Claude Code reports a command that exited non-zero as an error result whose text begins `Exit code N`.
[[nodiscard]] auto exit_code_of(std::string_view text) -> std::optional<int> {
  constexpr auto prefix = std::string_view{"Exit code "};
  if (!text.starts_with(prefix)) {
    return std::nullopt;
  }
  text.remove_prefix(prefix.size());
  auto code              = 0;
  auto const [end, fail] = std::from_chars(text.data(), text.data() + text.size(), code);
  if (fail != std::errc{} || (end != text.data() + text.size() && *end != '\n' && *end != ' ')) {
    return std::nullopt;
  }
  return code;
}

struct pending_command {
  std::string    id_;
  claude_command entry_;
  bool           answered_{false};
};

struct pending_tool {
  std::string id_;
  claude_tool entry_;
  bool        answered_{false};
};

// The tool calls of one assistant message, and the answers of one user message: Bash into @p calls, the rest into
// @p tools.
auto collect_claude(std::string_view type, json::value root, std::vector<pending_command>& calls,
                    std::vector<pending_tool>& tools) -> void {
  auto const blocks =
      root.at_key("message").and_then([](json::value m) { return m.at_key("content"); }).and_then([](json::value c) {
        return c.get_array();
      });
  if (!blocks) {
    return;
  }
  for (auto const block : *blocks) {
    if (block.type() != json::value_type::object) {
      continue;
    }
    auto const kind = field<std::string_view>(block, "type");
    if (type == "assistant" && kind == "tool_use" && field<std::string_view>(block, "name") == "Bash") {
      auto call = pending_command{};
      if (auto const id = field<std::string_view>(block, "id")) {
        call.id_ = *id;
      }
      if (auto const command = block.at_key("input")
                                   .and_then([](json::value input) { return input.at_key("command"); })
                                   .and_then([](json::value text) { return text.get<std::string_view>(); })) {
        call.entry_.command_ = *command;
      }
      call.entry_.status_ = "failed";
      calls.push_back(std::move(call));
    } else if (type == "assistant" && kind == "tool_use") {
      auto use         = pending_tool{};
      use.id_          = field<std::string_view>(block, "id").value_or("");
      use.entry_.tool_ = field<std::string_view>(block, "name").value_or("unknown");
      if (auto const input = block.at_key("input")) {
        use.entry_.fields_ = tool_fields_of(*input);
      }
      use.entry_.status_ = "failed";
      tools.push_back(std::move(use));
    } else if (type == "user" && kind == "tool_result") {
      auto const id = field<std::string_view>(block, "tool_use_id");
      if (auto const other =
              id ? std::ranges::find_if(tools, [&](pending_tool const& use) { return !use.answered_ && use.id_ == *id; })
                 : tools.end();
          other != tools.end()) {
        other->answered_      = true;
        other->entry_.status_ = field<bool>(block, "is_error").value_or(false) ? "failed" : "ran";
        continue;
      }
      auto const found =
          id ? std::ranges::find_if(calls, [&](pending_command const& call) { return !call.answered_ && call.id_ == *id; })
             : calls.end();
      if (found == calls.end()) {
        continue;
      }
      found->answered_ = true;
      if (field<bool>(block, "is_error").value_or(false)) {
        found->entry_.exit_code_ = exit_code_of(content_text(block));
      } else {
        found->entry_.exit_code_ = 0;
      }
      found->entry_.status_ = found->entry_.exit_code_ ? "ran" : "failed";
    }
  }
}

} // namespace

/// @cond implementation
auto tool_fields_of(json::value input) -> claude_tool_fields {
  auto out = claude_tool_fields{};
  if (input.type() != json::value_type::object) {
    return out;
  }
  auto const text = [&](std::string_view key) -> std::optional<std::string> {
    auto const value = field<std::string_view>(input, key);
    return value ? std::optional<std::string>{std::string{*value}} : std::nullopt;
  };
  out.file_path_     = text("file_path");
  out.notebook_path_ = text("notebook_path");
  out.pattern_       = text("pattern");
  out.path_          = text("path");
  return out;
}

auto read_claude_stream(std::string_view bytes, std::size_t bound) -> claude_stream {
  auto out = claude_stream{};
  if (bytes.empty() || bytes.size() > bound) {
    return out;
  }
  auto calls  = std::vector<pending_command>{};
  auto tools  = std::vector<pending_tool>{};
  auto result = std::optional<json::document>{};
  for (std::size_t events = 0; !bytes.empty(); ++events) {
    if (events == max_events || result) {
      return out; // nothing may follow the result line
    }
    auto const newline = bytes.find('\n');
    auto const text    = bytes.substr(0, newline);
    bytes              = newline == std::string_view::npos ? std::string_view{} : bytes.substr(newline + 1);
    auto event         = envelope(text);
    if (!event) {
      return out;
    }
    auto const root = event->root();
    auto const type = field<std::string_view>(root, "type");
    if (!type || (events == 0 && (*type != "system" || field<std::string_view>(root, "subtype") != "init"))) {
      return out;
    }
    if (*type == "result") {
      out.result_ = text;
      result      = std::move(*event);
    } else if (*type == "assistant" || *type == "user") {
      collect_claude(*type, root, calls, tools);
    }
  }
  if (!result) {
    return out;
  }
  // Denied Bash calls: by tool-use id, and those the stream never showed.
  if (auto const denials = result->root().at_key("permission_denials").and_then([](json::value v) { return v.get_array(); })) {
    for (auto const denial : *denials) {
      if (denial.type() != json::value_type::object) {
        continue;
      }
      if (auto const name = field<std::string_view>(denial, "tool_name"); name != "Bash") {
        auto const id    = field<std::string_view>(denial, "tool_use_id").value_or("");
        auto const found = std::ranges::find_if(tools, [&](pending_tool const& use) { return !id.empty() && use.id_ == id; });
        if (found != tools.end()) {
          found->entry_.status_ = "denied";
          continue;
        }
        auto use           = pending_tool{};
        use.id_            = id;
        use.entry_.tool_   = name.value_or("unknown");
        use.entry_.status_ = "denied";
        if (auto const input = denial.at_key("tool_input")) {
          use.entry_.fields_ = tool_fields_of(*input);
        }
        tools.push_back(std::move(use));
        continue;
      }
      auto const id    = field<std::string_view>(denial, "tool_use_id").value_or("");
      auto const found = std::ranges::find_if(calls, [&](pending_command const& call) { return !id.empty() && call.id_ == id; });
      if (found != calls.end()) {
        found->entry_.status_    = "denied";
        found->entry_.exit_code_ = std::nullopt;
        continue;
      }
      auto call           = pending_command{};
      call.id_            = id;
      call.entry_.status_ = "denied";
      if (auto const command = denial.at_key("tool_input")
                                   .and_then([](json::value input) { return input.at_key("command"); })
                                   .and_then([](json::value text) { return text.get<std::string_view>(); })) {
        call.entry_.command_ = *command;
      }
      calls.push_back(std::move(call));
    }
  }
  out.valid_ = true;
  for (auto& call : calls) {
    out.commands_.push_back(std::move(call.entry_));
  }
  for (auto& use : tools) {
    out.tools_.push_back(std::move(use.entry_));
  }
  return out;
}

auto strict_object(std::string_view text) -> std::optional<json::document> {
  return envelope(text);
}

auto classify(std::string_view vendor, std::string_view bytes, measurements* usage, std::string* codex_thread) -> outcome {
  if (usage) {
    *usage = {};
  }
  if (codex_thread) {
    codex_thread->clear();
  }
  if (bytes.empty() || bytes.size() > max_bytes) {
    return outcome::invalid;
  }
  if (vendor == "codex") {
    auto turn = codex(bytes);
    if (turn.outcome_ == outcome::completed) {
      if (usage) {
        *usage = turn.usage_;
      }
      if (codex_thread) {
        *codex_thread = std::move(turn.thread_);
      }
    }
    return turn.outcome_;
  }
  measurements values;
  auto const   result = vendor == "claude" ? claude(bytes, values) : outcome::invalid;
  if (usage && result == outcome::completed) {
    *usage = values;
  }
  return result;
}

auto read_codex(std::string_view bytes, std::size_t bound) -> codex_turn {
  if (bytes.empty() || bytes.size() > bound) {
    return codex_turn{};
  }
  return codex(bytes);
}
/// @endcond

} // namespace centurion::host::session_stdout
