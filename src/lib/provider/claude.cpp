/**
 * @file
 * @brief Implements the Claude adapter: argv, stream parsing, and blocked detection.
 *
 * Written against streams recorded from Claude Code 2.1.282
 * (tests/provider/captures), not only against documentation.
 * @see centurion.provider
 */
module centurion.provider;

import :stream;
import etc.json;
import std;

namespace centurion::provider {
namespace {

using detail::object_view;
using detail::parse_object;
using detail::unsigned_of;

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

auto blocked_by_status(std::int64_t status) -> std::optional<blocked_reason> {
  if (status == 401 || status == 403) {
    return blocked_reason::authentication;
  }
  if (status == 429) {
    return blocked_reason::rate_limit;
  }
  return std::nullopt;
}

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
