module centurion.capabilities.session_stdout;

import std;
import centurion.engine.json;

namespace centurion::capabilities::session_stdout {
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

auto keep_tail(std::string& tail, std::string_view more, std::size_t max) -> void {
  tail.append(more);
  if (tail.size() <= max) {
    return;
  }
  auto cut = tail.size() - max;
  while (cut < tail.size() && (static_cast<unsigned char>(tail[cut]) & 0xC0U) == 0x80U) {
    ++cut; // never start inside a character
  }
  tail.erase(0, cut);
}

auto line_splitter::feed(std::string_view piece, std::function<void(std::string_view)> const& each) -> void {
  while (!piece.empty()) {
    auto const newline = piece.find('\n');
    if (newline == std::string_view::npos) {
      _partial.append(piece);
      return;
    }
    if (_partial.empty()) {
      each(piece.substr(0, newline));
    } else {
      _partial.append(piece.substr(0, newline));
      each(_partial);
      _partial.clear();
    }
    piece.remove_prefix(newline + 1);
  }
}

auto line_splitter::finish(std::function<void(std::string_view)> const& each) -> void {
  if (!_partial.empty()) {
    each(_partial);
    _partial.clear();
  }
}

namespace {

// A command's first word: the program, never its arguments.
[[nodiscard]] auto program_of(std::string_view command) -> std::optional<std::string> {
  auto const start = command.find_first_not_of(" \t\n");
  if (start == std::string_view::npos) {
    return std::nullopt;
  }
  command.remove_prefix(start);
  return std::string{command.substr(0, command.find_first_of(" \t\n"))};
}

// Adds a tool use to a live list, or notes that the list is full.
auto ask(live_progress& live, std::vector<std::string>& ids, std::string id, live_tool use) -> void {
  if (live.tools_.size() == max_live_tools) {
    live.tools_truncated_ = true;
    return;
  }
  live.tools_.push_back(std::move(use));
  ids.push_back(std::move(id));
}

auto answer(live_progress& live, std::vector<std::string> const& ids, std::string_view id, std::string status) -> void {
  for (auto index = std::size_t{}; index < ids.size(); ++index) {
    if (!id.empty() && ids[index] == id && live.tools_[index].status_ == "asked") {
      live.tools_[index].status_ = std::move(status);
      return;
    }
  }
}

[[nodiscard]] auto counts_of(json::value usage) -> measurements {
  auto tokens = [&](std::string_view key) -> std::optional<std::uint64_t> {
    auto const number = field<std::uint64_t>(usage, key);
    return number ? std::optional{*number} : std::nullopt;
  };
  return measurements{.input_tokens_       = tokens("input_tokens"),
                      .output_tokens_      = tokens("output_tokens"),
                      .cache_read_tokens_  = tokens("cache_read_input_tokens"),
                      .cache_write_tokens_ = tokens("cache_creation_input_tokens"),
                      .cost_usd_           = std::nullopt};
}

auto add(std::optional<std::uint64_t>& total, std::optional<std::uint64_t> more) -> void {
  if (more) {
    total = total.value_or(0) + *more;
  }
}

} // namespace

struct claude_reader::state {
  std::size_t                                       events_{0};
  bool                                              broken_{false};
  std::vector<pending_command>                      calls_;
  std::vector<pending_tool>                         tools_;
  std::optional<json::document>                     result_;
  std::string                                       result_text_;
  live_progress                                     live_;
  std::vector<std::string>                          live_ids_;
  std::vector<std::pair<std::string, measurements>> messages_; // each assistant message's usage, by message id
  // With --include-partial-messages the text comes from the stream events, and the assistant lines' text is not added
  // again; each open block's index and its type, or a tool use's name.
  bool                                              partials_{false};
  std::vector<std::pair<std::int64_t, std::string>> open_blocks_;

  // One `stream_event`: a text delta adds to the text, a StructuredOutput input delta to the partial reply.
  auto partial(json::value event) -> void {
    partials_       = true;
    auto const kind = field<std::string_view>(event, "type").value_or("");
    auto const at   = field<std::int64_t>(event, "index").value_or(-1);
    auto const name = [&] {
      auto const found = std::ranges::find_if(open_blocks_, [&](auto const& each) { return each.first == at; });
      return found == open_blocks_.end() ? std::string_view{} : std::string_view{found->second};
    };
    if (kind == "message_start") {
      open_blocks_.clear();
    } else if (kind == "content_block_start") {
      auto const block = event.at_key("content_block");
      auto const type  = block ? field<std::string_view>(*block, "type").value_or("") : std::string_view{};
      auto const label = type == "tool_use" ? field<std::string_view>(*block, "name").value_or("") : type;
      open_blocks_.emplace_back(at, std::string{label});
      if (type == "text" && !live_.text_.empty()) {
        keep_tail(live_.text_, "\n\n");
      } else if (label == "StructuredOutput") {
        live_.reply_partial_.clear();
      }
    } else if (kind == "content_block_delta") {
      auto const delta = event.at_key("delta");
      auto const type  = delta ? field<std::string_view>(*delta, "type").value_or("") : std::string_view{};
      if (type == "text_delta" && name() == "text") {
        keep_tail(live_.text_, field<std::string_view>(*delta, "text").value_or(""));
      } else if (type == "input_json_delta" && name() == "StructuredOutput") {
        keep_tail(live_.reply_partial_, field<std::string_view>(*delta, "partial_json").value_or(""));
      }
    }
  }

  auto watch(std::string_view type, json::value root) -> void {
    auto const message = root.at_key("message");
    auto const blocks =
        message.and_then([](json::value m) { return m.at_key("content"); }).and_then([](json::value c) { return c.get_array(); });
    if (type == "assistant" && message) {
      if (auto const usage = message->at_key("usage")) {
        auto const id = std::string{field<std::string_view>(*message, "id").value_or("")};
        auto const at = std::ranges::find_if(messages_, [&](auto const& each) { return each.first == id; });
        if (at == messages_.end() || id.empty()) {
          messages_.emplace_back(id, counts_of(*usage));
        } else {
          at->second = counts_of(*usage); // the same message, reported again with each block
        }
        live_.usage_ = {};
        for (auto const& [_, counts] : messages_) {
          add(live_.usage_.input_tokens_, counts.input_tokens_);
          add(live_.usage_.output_tokens_, counts.output_tokens_);
          add(live_.usage_.cache_read_tokens_, counts.cache_read_tokens_);
          add(live_.usage_.cache_write_tokens_, counts.cache_write_tokens_);
        }
      }
    }
    if (!blocks) {
      return;
    }
    for (auto const block : *blocks) {
      if (block.type() != json::value_type::object) {
        continue;
      }
      auto const kind = field<std::string_view>(block, "type");
      if (type == "assistant" && kind == "text") {
        if (!partials_) {
          keep_tail(live_.text_, field<std::string_view>(block, "text").value_or(""));
        }
      } else if (type == "assistant" && kind == "tool_use" && field<std::string_view>(block, "name") == "StructuredOutput") {
        // The turn's reply, not a tool use.
        auto const input = block.at_key("input");
        auto       whole = input ? json::minify(*input).value_or("") : std::string{};
        live_.reply_     = whole.size() <= max_live_reply_bytes ? std::move(whole) : std::string{};
        if (!live_.reply_.empty()) {
          live_.reply_partial_.clear();
        }
      } else if (type == "assistant" && kind == "tool_use") {
        auto       use   = live_tool{.tool_    = std::string{field<std::string_view>(block, "name").value_or("unknown")},
                                     .fields_  = {},
                                     .program_ = std::nullopt,
                                     .status_  = "asked"};
        auto const input = block.at_key("input");
        if (use.tool_ == "Bash") {
          use.program_ = program_of(input ? field<std::string_view>(*input, "command").value_or("") : "");
        } else if (input) {
          use.fields_ = tool_fields_of(*input);
        }
        ask(live_, live_ids_, std::string{field<std::string_view>(block, "id").value_or("")}, std::move(use));
      } else if (type == "user" && kind == "tool_result") {
        answer(live_, live_ids_, field<std::string_view>(block, "tool_use_id").value_or(""),
               field<bool>(block, "is_error").value_or(false) ? "failed" : "ran");
      }
    }
  }
};

claude_reader::claude_reader() : _state(std::make_unique<state>()) {
}
claude_reader::~claude_reader()                                           = default;
claude_reader::claude_reader(claude_reader&&) noexcept                    = default;
auto claude_reader::operator=(claude_reader&&) noexcept -> claude_reader& = default;

auto claude_reader::line(std::string_view text) -> bool {
  auto& s = *_state;
  if (s.broken_) {
    return false;
  }
  if (s.events_ == max_events || s.result_) {
    s.broken_ = true; // nothing may follow the result line
    return false;
  }
  auto event = envelope(text);
  if (!event) {
    s.broken_ = true;
    return false;
  }
  auto const root = event->root();
  auto const type = field<std::string_view>(root, "type");
  if (!type || (s.events_ == 0 && (*type != "system" || field<std::string_view>(root, "subtype") != "init"))) {
    s.broken_ = true;
    return false;
  }
  ++s.events_;
  if (*type == "result") {
    s.result_text_ = text;
    if (auto const usage = root.at_key("usage")) {
      s.live_.usage_ = counts_of(*usage);
    }
    s.result_ = std::move(*event);
  } else if (*type == "assistant" || *type == "user") {
    collect_claude(*type, root, s.calls_, s.tools_);
    s.watch(*type, root);
  } else if (*type == "stream_event") {
    if (auto const streamed = root.at_key("event")) {
      s.partial(*streamed);
    }
  }
  return true;
}

auto claude_reader::progress() const -> live_progress const& {
  return _state->live_;
}

auto claude_reader::finish() -> claude_stream {
  auto  out   = claude_stream{};
  auto& s     = *_state;
  auto& calls = s.calls_;
  auto& tools = s.tools_;
  if (s.broken_ || !s.result_) {
    return out;
  }
  out.result_  = s.result_text_;
  auto& result = s.result_;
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

struct codex_reader::state {
  codex_turn               turn_{};
  codex_phase              phase_{codex_phase::awaiting_thread};
  std::string              identity_;
  bool                     fatal_{false};
  bool                     broken_{false};
  std::size_t              events_{0};
  live_progress            live_;
  std::vector<std::string> live_ids_;

  auto invalid() -> bool {
    broken_ = true;
    return false;
  }

  auto watch(std::string_view type, json::value item) -> void {
    auto const kind = field<std::string_view>(item, "type");
    auto const id   = field<std::string_view>(item, "id").value_or("");
    if (kind == "agent_message" && type == "item.completed") {
      if (auto const text = field<std::string_view>(item, "text")) {
        // The last message is the reply; one before it is text.
        if (!live_.reply_.empty()) {
          keep_tail(live_.text_, live_.text_.empty() ? std::string_view{} : "\n\n");
          keep_tail(live_.text_, live_.reply_);
        }
        live_.reply_.clear();
        if (text->size() <= max_live_reply_bytes) {
          live_.reply_ = *text;
        } else {
          keep_tail(live_.text_, live_.text_.empty() ? std::string_view{} : "\n\n");
          keep_tail(live_.text_, *text);
        }
      }
    } else if (kind == "command_execution") {
      if (std::ranges::find(live_ids_, id) == live_ids_.end()) {
        ask(live_, live_ids_, std::string{id},
            live_tool{.tool_    = "command",
                      .fields_  = {},
                      .program_ = program_of(field<std::string_view>(item, "command").value_or("")),
                      .status_  = "asked"});
      }
      if (type == "item.completed") {
        auto const declined = field<std::string_view>(item, "status") == "declined";
        auto const code     = field<std::int64_t>(item, "exit_code");
        answer(live_, live_ids_, id, declined ? "denied" : code ? "ran" : "failed");
      }
    }
  }
};

codex_reader::codex_reader() : _state(std::make_unique<state>()) {
}
codex_reader::~codex_reader()                                          = default;
codex_reader::codex_reader(codex_reader&&) noexcept                    = default;
auto codex_reader::operator=(codex_reader&&) noexcept -> codex_reader& = default;

auto codex_reader::line(std::string_view text) -> bool {
  auto& s = *_state;
  if (s.broken_) {
    return false;
  }
  if (s.events_ == max_events || s.phase_ == codex_phase::completed || s.phase_ == codex_phase::failed) {
    return s.invalid();
  }
  ++s.events_;
  auto const event = envelope(text);
  if (!event) {
    return s.invalid();
  }
  auto const root = event->root();
  auto const type = field<std::string_view>(root, "type");
  if (!type) {
    return s.invalid();
  }
  if (*type == "error" && has_text(root, "message")) {
    s.fatal_ = true;
  } else if (*type == "thread.started" && s.phase_ == codex_phase::awaiting_thread && !s.fatal_ && has_text(root, "thread_id")) {
    if (auto const value = *field<std::string_view>(root, "thread_id"); uuid_text(value)) {
      s.identity_ = value;
    }
    s.phase_ = codex_phase::awaiting_turn;
  } else if (*type == "turn.started" && s.phase_ == codex_phase::awaiting_turn && !s.fatal_) {
    s.phase_ = codex_phase::active;
  } else if (*type == "turn.completed" && s.phase_ == codex_phase::active && !s.fatal_ && usage_valid(root)) {
    auto const values                 = *root.at_key("usage");
    s.turn_.usage_.input_tokens_      = *field<std::uint64_t>(values, "input_tokens");
    s.turn_.usage_.output_tokens_     = *field<std::uint64_t>(values, "output_tokens");
    s.turn_.usage_.cache_read_tokens_ = *field<std::uint64_t>(values, "cached_input_tokens");
    // Reported only by a Codex that writes the cache; absent, none were written.
    if (auto const written = field<std::uint64_t>(values, "cache_write_input_tokens")) {
      s.turn_.usage_.cache_write_tokens_ = *written;
    }
    s.live_.usage_ = s.turn_.usage_;
    s.phase_       = codex_phase::completed;
  } else if (*type == "turn.failed" && s.phase_ == codex_phase::active) {
    auto const error = root.at_key("error");
    if (!error || !has_text(*error, "message")) {
      return s.invalid();
    }
    s.phase_ = codex_phase::failed;
  } else if (*type == "item.started" || *type == "item.updated" || *type == "item.completed") {
    auto const item = root.at_key("item");
    if (!item || !has_text(*item, "id") || !has_text(*item, "type")) {
      return s.invalid();
    }
    // Codex can emit nonfatal deprecation and configuration notices before the turn starts.
    auto const notice = *type == "item.completed" && field<std::string_view>(*item, "type") == "error";
    if (s.phase_ != codex_phase::active && !(notice && s.phase_ == codex_phase::awaiting_turn)) {
      return s.invalid();
    }
    if (s.phase_ == codex_phase::active) {
      s.watch(*type, *item);
      if (*type == "item.completed") {
        collect(*item, s.turn_);
      }
    }
  } else {
    return s.invalid();
  }
  return true;
}

auto codex_reader::progress() const -> live_progress const& {
  return _state->live_;
}

auto codex_reader::finish() -> codex_turn {
  auto& s = *_state;
  if (s.broken_) {
    return codex_turn{};
  }
  auto turn    = std::move(s.turn_);
  turn.thread_ = std::move(s.identity_);
  if (s.phase_ == codex_phase::completed) {
    turn.outcome_ = outcome::completed;
    return turn;
  }
  if (s.fatal_ || s.phase_ == codex_phase::failed) {
    turn.outcome_ = outcome::failed;
    turn.usage_   = {};
    return turn;
  }
  return codex_turn{};
}

namespace {

// Feeds every line of a whole buffer, as the stream arrived: each line ends at a newline, and a last line without one
// is read when it is not empty.
template <typename Reader> auto read_all(std::string_view bytes, Reader& reader) -> void {
  while (!bytes.empty()) {
    auto const newline = bytes.find('\n');
    if (!reader.line(bytes.substr(0, newline))) {
      return;
    }
    bytes = newline == std::string_view::npos ? std::string_view{} : bytes.substr(newline + 1);
  }
}

[[nodiscard]] auto codex(std::string_view bytes) -> codex_turn {
  auto reader = codex_reader{};
  read_all(bytes, reader);
  return reader.finish();
}

} // namespace

auto read_claude_stream(std::string_view bytes, std::size_t bound) -> claude_stream {
  if (bytes.empty() || bytes.size() > bound) {
    return claude_stream{};
  }
  auto reader = claude_reader{};
  read_all(bytes, reader);
  return reader.finish();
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

} // namespace centurion::capabilities::session_stdout
