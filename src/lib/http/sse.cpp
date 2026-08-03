/**
 * @file
 * @brief Implements the bounded incremental Server-Sent Events parser.
 *
 * Incoming HTTP chunks are normalized into complete SSE events while enforcing line, field, event, and buffer limits
 * needed by streaming model-provider codecs.
 * @see centurion.http.sse
 * @see centurion.model.openai_chat
 */
module centurion.http.sse;

import std;

namespace centurion::http::sse {
namespace {

constexpr auto utf8_bom = std::string_view{"\xEF\xBB\xBF", 3};

} // namespace

parser::parser(limits configured_limits) : _limits(configured_limits) {
  if (_limits.max_line_bytes_ == 0U || _limits.max_event_bytes_ == 0U) {
    _failure = error{.code_ = error_code::invalid_limits, .message_ = "SSE parser limits must be positive"};
  }
}

auto parser::fail(error_code code, std::string message) -> std::unexpected<error> {
  _failure = error{.code_ = code, .message_ = std::move(message)};
  return std::unexpected(*_failure);
}

auto parser::event_size(std::size_t data_size, std::size_t type_size, std::size_t id_size) const -> bool {
  if (data_size > _limits.max_event_bytes_) {
    return false;
  }
  const auto remaining_after_data = _limits.max_event_bytes_ - data_size;
  if (type_size > remaining_after_data) {
    return false;
  }
  return id_size <= remaining_after_data - type_size;
}

auto parser::append_data(std::string_view value) -> bool {
  if (_data.size() >= _limits.max_event_bytes_ || value.size() >= _limits.max_event_bytes_ - _data.size() ||
      !event_size(_data.size() + value.size() + 1U, _event_type.size(), _last_event_id.size())) {
    _failure = error{.code_ = error_code::event_too_large, .message_ = "SSE event exceeded its byte limit"};
    return false;
  }
  _data.append(value);
  _data.push_back('\n');
  return true;
}

auto parser::process_line(std::vector<event>& events) -> bool {
  if (_line.empty()) {
    if (_data.empty()) {
      _event_type.clear();
      return true;
    }
    _data.pop_back();
    events.push_back(event{
        .type_          = _event_type.empty() ? "message" : std::move(_event_type),
        .data_          = std::move(_data),
        .last_event_id_ = _last_event_id,
    });
    _data.clear();
    _event_type.clear();
    return true;
  }
  if (_line.front() == ':') {
    _line.clear();
    return true;
  }

  const auto colon = _line.find(':');
  const auto field = std::string_view(_line).substr(0, colon);
  auto       value = colon == std::string::npos ? std::string_view{} : std::string_view(_line).substr(colon + 1U);
  if (!value.empty() && value.front() == ' ') {
    value.remove_prefix(1U);
  }

  bool accepted = true;
  if (field == "data") {
    accepted = append_data(value);
  } else if (field == "event") {
    accepted = event_size(_data.size(), value.size(), _last_event_id.size());
    if (accepted) {
      _event_type = value;
    }
  } else if (field == "id" && value.find('\0') == std::string_view::npos) {
    accepted = event_size(_data.size(), _event_type.size(), value.size());
    if (accepted) {
      _last_event_id = value;
    }
  }
  _line.clear();
  if (!accepted) {
    _failure = error{.code_ = error_code::event_too_large, .message_ = "SSE event exceeded its byte limit"};
  }
  return accepted;
}

auto parser::append_byte(char byte, std::vector<event>& events) -> bool {
  if (_pending_cr) {
    _pending_cr = false;
    if (!process_line(events)) {
      return false;
    }
    if (byte == '\n') {
      return true;
    }
  }
  if (byte == '\r') {
    _pending_cr = true;
    return true;
  }
  if (byte == '\n') {
    return process_line(events);
  }
  if (_line.size() >= _limits.max_line_bytes_) {
    _failure = error{.code_ = error_code::line_too_large, .message_ = "SSE line exceeded its byte limit"};
    return false;
  }
  _line.push_back(byte);
  return true;
}

auto parser::push(std::string_view bytes) -> std::expected<std::vector<event>, error> {
  if (_failure) {
    return std::unexpected(*_failure);
  }
  if (_finished) {
    return fail(error_code::finished, "SSE parser received bytes after end of stream");
  }
  std::vector<event> events;
  for (const auto byte : bytes) {
    if (!_started) {
      _bom_probe.push_back(byte);
      if (utf8_bom.starts_with(_bom_probe)) {
        if (_bom_probe.size() == utf8_bom.size()) {
          _bom_probe.clear();
          _started = true;
        }
        continue;
      }
      _started = true;
      for (const auto probed : std::exchange(_bom_probe, {})) {
        if (!append_byte(probed, events)) {
          return std::unexpected(*_failure);
        }
      }
      continue;
    }
    if (!append_byte(byte, events)) {
      return std::unexpected(*_failure);
    }
  }
  return events;
}

auto parser::finish() -> std::expected<std::vector<event>, error> {
  if (_failure) {
    return std::unexpected(*_failure);
  }
  std::vector<event> events;
  if (!_finished && _pending_cr && !process_line(events)) {
    return std::unexpected(*_failure);
  }
  _finished = true;
  _line.clear();
  _data.clear();
  _event_type.clear();
  _bom_probe.clear();
  _pending_cr = false;
  return events;
}

} // namespace centurion::http::sse
