/**
 * @file
 * @brief Implements the Codex adapter: argv and stream parsing.
 *
 * Written against streams recorded from codex-cli 0.157.0
 * (tests/provider/captures).
 * @see centurion.provider
 */
module centurion.provider;

import :stream;
import std;

namespace centurion::provider {
namespace {

using detail::object_view;
using detail::parse_object;
using detail::unsigned_of;

/// The HTTP status Codex names in an error message, as recorded:
/// "unexpected status 401 Unauthorized: ...", also inside the
/// "Reconnecting... n/5 (unexpected status 401 ...)" announcements.
auto status_in(std::string_view message) -> std::optional<std::int64_t> {
  constexpr std::string_view marker = "status ";
  for (auto at = message.find(marker); at != std::string_view::npos; at = message.find(marker, at + 1)) {
    const auto   digits = message.substr(at + marker.size(), 3);
    std::int64_t status{};
    const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), status);
    if (error == std::errc{} && end == digits.data() + 3 && status >= 100 && status <= 599) {
      return status;
    }
  }
  return std::nullopt;
}

class codex_stream final : public stream_parser {
  stream_verdict             _verdict;
  std::optional<std::string> _last_message;

  auto on_error(std::string_view message) -> void {
    // Tech spec D8: Codex error events carrying 401, 403 or 429. Recorded
    // Codex announces each reconnect this way, so the first one is enough.
    const auto status = status_in(message);
    auto       reason = status ? blocked_by_status(*status) : std::nullopt;
    if (!reason) {
      reason = blocked_by_text(message);
    }
    if (reason && !_verdict.blocked_) {
      _verdict.blocked_ = reason;
      if (status) {
        _verdict.error_status_ = static_cast<int>(*status);
      }
    }
  }

public:
  auto consume(std::string_view line) -> void override {
    const auto event = parse_object(line);
    if (!event) {
      return;
    }
    const auto type = event->text("type").value_or("");
    if (type == "thread.started") {
      if (!_verdict.session_id_) {
        _verdict.session_id_ = event->text("thread_id");
      }
    } else if (type == "item.completed") {
      const auto item = event->child("item");
      if (item && item->text("type") == std::optional<std::string>{"agent_message"}) {
        _last_message = item->text("text");
      }
    } else if (type == "turn.completed") {
      // The terminal object (tech spec D4). Codex reports usage here, with
      // no cost; cached input is what Claude calls a cache read.
      _verdict.terminal_       = true;
      _verdict.terminal_error_ = false;
      _verdict.final_text_     = _last_message.value_or("");
      _verdict.usage_.reset();
      if (const auto usage = event->child("usage")) {
        _verdict.usage_ = stream_usage{.input_tokens_          = unsigned_of(*usage, "input_tokens"),
                                       .output_tokens_         = unsigned_of(*usage, "output_tokens"),
                                       .cache_read_tokens_     = unsigned_of(*usage, "cached_input_tokens"),
                                       .cache_creation_tokens_ = unsigned_of(*usage, "cache_write_input_tokens"),
                                       .cost_usd_              = std::nullopt};
      }
    } else if (type == "turn.failed") {
      _verdict.terminal_       = true;
      _verdict.terminal_error_ = true;
      _verdict.final_text_.reset();
      _verdict.usage_.reset();
      if (const auto error = event->child("error")) {
        on_error(error->text("message").value_or(""));
      }
    } else if (type == "error") {
      on_error(event->text("message").value_or(""));
    }
  }

  [[nodiscard]] auto verdict() const -> const stream_verdict& override {
    return _verdict;
  }
};

} // namespace

auto codex_argv(const request& request, const std::optional<std::string>& model) -> std::vector<std::string> {
  std::vector<std::string> argv{"exec"};
  if (model) {
    argv.insert(argv.end(), {"--model", *model});
  }
  argv.insert(argv.end(), {"--json", "--sandbox", mapping_for(request.tool_access_).codex_sandbox_, "--"});
  argv.push_back(request.brief_);
  return argv;
}

auto codex_parser() -> std::unique_ptr<stream_parser> {
  return std::make_unique<codex_stream>();
}

} // namespace centurion::provider
