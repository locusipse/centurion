/**
 * @file
 * @brief Implements the Claude adapter: argv, stream parsing, and blocked detection.
 *
 * Written against streams recorded from Claude Code 2.1.282
 * (tests/provider/captures), not only against documentation.
 * @see centurion.provider
 */
module centurion.provider;

import etc.json;
import std;

namespace centurion::provider {
namespace {

/// One parsed JSON object, with typed lookups that treat a missing or
/// wrongly typed field as absent: a stream is the vendor's, and a field it
/// changes must degrade the verdict, not crash the parser.
///
/// `etc::json` objects and values are handles into their document's buffer,
/// so the view shares ownership of that document; a child view shares the
/// same one. Holding an object past its document is a use-after-free.
class object_view {
  std::shared_ptr<const etc::json::document> _document;
  etc::json::object                          _object;

public:
  object_view(std::shared_ptr<const etc::json::document> document, etc::json::object object)
      : _document(std::move(document)), _object(std::move(object)) {
  }

  [[nodiscard]] auto value(std::string_view key) const -> std::optional<etc::json::value> {
    for (const auto& member : _object) {
      if (member.key_ == key) {
        return member.value_;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] auto text(std::string_view key) const -> std::optional<std::string> {
    const auto found = value(key);
    if (!found) {
      return std::nullopt;
    }
    auto text = found->get<std::string>();
    return text ? std::optional{std::move(*text)} : std::nullopt;
  }

  [[nodiscard]] auto integer(std::string_view key) const -> std::optional<std::int64_t> {
    const auto found = value(key);
    if (!found) {
      return std::nullopt;
    }
    auto number = found->get<std::int64_t>();
    return number ? std::optional{*number} : std::nullopt;
  }

  [[nodiscard]] auto number(std::string_view key) const -> std::optional<double> {
    const auto found = value(key);
    if (!found) {
      return std::nullopt;
    }
    if (auto real = found->get<double>()) {
      return *real;
    }
    if (auto whole = found->get<std::int64_t>()) {
      return static_cast<double>(*whole);
    }
    return std::nullopt;
  }

  [[nodiscard]] auto flag(std::string_view key) const -> std::optional<bool> {
    const auto found = value(key);
    if (!found) {
      return std::nullopt;
    }
    auto flag = found->get<bool>();
    return flag ? std::optional{*flag} : std::nullopt;
  }

  [[nodiscard]] auto child(std::string_view key) const -> std::optional<object_view> {
    const auto found = value(key);
    if (!found) {
      return std::nullopt;
    }
    auto object = found->get_object();
    return object ? std::optional{object_view(_document, std::move(*object))} : std::nullopt;
  }
};

auto parse_object(std::string_view line) -> std::optional<object_view> {
  auto parsed = etc::json::document::parse(line);
  if (!parsed) {
    return std::nullopt;
  }
  // Moved into shared ownership BEFORE any handle is taken from it.
  auto document = std::make_shared<const etc::json::document>(std::move(*parsed));
  auto object   = document->root().get_object();
  if (!object) {
    return std::nullopt;
  }
  return object_view(std::move(document), std::move(*object));
}

auto unsigned_of(const object_view& object, std::string_view key) -> std::optional<std::uint64_t> {
  const auto value = object.integer(key);
  return value && *value >= 0 ? std::optional{static_cast<std::uint64_t>(*value)} : std::nullopt;
}

/// The reason an HTTP status states, when it states one.
auto blocked_by_status(std::int64_t status) -> std::optional<blocked_reason> {
  if (status == 401 || status == 403) {
    return blocked_reason::authentication;
  }
  if (status == 429) {
    return blocked_reason::rate_limit;
  }
  return std::nullopt;
}

class claude_stream final : public stream_parser {
  stream_verdict _verdict;

  auto refuse(blocked_reason reason, std::optional<std::int64_t> status) -> void {
    // The first refusal is the one that matters: it is what lets the caller
    // stop a run that would otherwise retry for minutes.
    if (!_verdict.blocked_) {
      _verdict.blocked_ = reason;
    }
    if (status && !_verdict.error_status_) {
      _verdict.error_status_ = static_cast<int>(*status);
    }
  }

  auto on_retry(const object_view& event) -> void {
    const auto status = event.integer("error_status");
    if (status) {
      if (const auto reason = blocked_by_status(*status)) {
        refuse(*reason, status);
        return;
      }
    }
    // Recorded: an invalid key retries as error "authentication_failed".
    if (event.text("error") == std::optional<std::string>{"authentication_failed"}) {
      refuse(blocked_reason::authentication, status);
    }
  }

  auto on_rate_limit(const object_view& event) -> void {
    const auto info   = event.child("rate_limit_info");
    const auto status = info ? info->text("status") : std::nullopt;
    // Every real run reports its status; "allowed" (and "allowed_warning") is
    // routine and must never read as blocked.
    if (status && !status->starts_with("allowed")) {
      refuse(blocked_reason::rate_limit, std::nullopt);
    }
  }

  auto on_result(const object_view& event) -> void {
    // The LAST result object is the terminal one (tech spec D4): a later one
    // replaces anything an earlier one said.
    _verdict.terminal_       = true;
    _verdict.terminal_error_ = event.flag("is_error").value_or(false);
    _verdict.final_text_.reset();
    _verdict.usage_.reset();
    const auto text = event.text("result");
    if (!_verdict.terminal_error_) {
      _verdict.final_text_ = text.value_or("");
      if (const auto usage = event.child("usage")) {
        _verdict.usage_ = stream_usage{.input_tokens_          = unsigned_of(*usage, "input_tokens"),
                                       .output_tokens_         = unsigned_of(*usage, "output_tokens"),
                                       .cache_read_tokens_     = unsigned_of(*usage, "cache_read_input_tokens"),
                                       .cache_creation_tokens_ = unsigned_of(*usage, "cache_creation_input_tokens"),
                                       .cost_usd_              = event.number("total_cost_usd")};
      }
      return;
    }
    // Recorded: the terminal result of an authentication failure is still
    // subtype "success", with is_error true and api_error_status 401.
    const auto status = event.integer("api_error_status");
    if (status) {
      if (const auto reason = blocked_by_status(*status)) {
        refuse(*reason, status);
        return;
      }
    }
    if (text) {
      if (const auto reason = blocked_by_text(*text)) {
        refuse(*reason, status);
      }
    }
  }

public:
  auto consume(std::string_view line) -> void override {
    const auto event = parse_object(line);
    if (!event) {
      return;
    }
    if (!_verdict.session_id_) {
      _verdict.session_id_ = event->text("session_id");
    }
    const auto type = event->text("type").value_or("");
    if (type == "result") {
      on_result(*event);
    } else if (type == "rate_limit_event") {
      on_rate_limit(*event);
    } else if (type == "system" && event->text("subtype") == std::optional<std::string>{"api_retry"}) {
      on_retry(*event);
    }
  }

  [[nodiscard]] auto verdict() const -> const stream_verdict& override {
    return _verdict;
  }
};

} // namespace

auto consume_transcript(stream_parser& parser, std::string_view transcript) -> void {
  for (const auto line : std::views::split(transcript, '\n')) {
    const std::string_view text(line.begin(), line.end());
    if (!text.empty()) {
      parser.consume(text);
    }
  }
}

auto blocked_by_text(std::string_view text) -> std::optional<blocked_reason> {
  std::string lower(text);
  std::ranges::transform(lower, lower.begin(), [](unsigned char character) { return std::tolower(character); });
  if (lower.contains("session limit") || lower.contains("rate limit exceeded") || lower.contains("rate limit reached")) {
    return blocked_reason::rate_limit;
  }
  // "api_error_status ... 429": the status named after the key, anywhere later.
  if (const auto key = lower.find("api_error_status"); key != std::string::npos && lower.find("429", key) != std::string::npos) {
    return blocked_reason::rate_limit;
  }
  return std::nullopt;
}

auto claude_argv(const request& request, const std::optional<std::string>& model) -> std::vector<std::string> {
  std::vector<std::string> argv;
  if (model) {
    argv.insert(argv.end(), {"--model", *model});
  }
  argv.insert(argv.end(), {"-p", "--output-format", "stream-json", "--verbose", "--permission-mode", "dontAsk"});
  std::string tools   = "--allowedTools=";
  const auto  mapping = mapping_for(request.tool_access_);
  for (std::size_t index = 0; index < mapping.claude_allowed_tools_.size(); ++index) {
    tools += (index == 0 ? "" : ",") + mapping.claude_allowed_tools_[index];
  }
  argv.push_back(std::move(tools));
  argv.emplace_back("--");
  argv.push_back(request.brief_);
  return argv;
}

auto claude_parser() -> std::unique_ptr<stream_parser> {
  return std::make_unique<claude_stream>();
}

} // namespace centurion::provider
