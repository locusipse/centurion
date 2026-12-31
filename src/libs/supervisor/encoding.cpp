/// @file
/// @brief UTF-8 encoding, scrubbing and truncation of captured output.
module centurion.supervisor;

import std;

namespace centurion::supervisor {
namespace {

constexpr std::string_view replacement = "\xEF\xBF\xBD"; // U+FFFD

/// How many bytes the sequence introduced by `lead` claims, or 0 when `lead` cannot start one.
auto sequence_length(unsigned char lead) noexcept -> std::size_t {
  if (lead < 0x80U) {
    return 1U;
  }
  if ((lead & 0xE0U) == 0xC0U) {
    return 2U;
  }
  if ((lead & 0xF0U) == 0xE0U) {
    return 3U;
  }
  if ((lead & 0xF8U) == 0xF0U) {
    return 4U;
  }
  return 0U;
}

auto is_continuation(unsigned char byte) noexcept -> bool {
  return (byte & 0xC0U) == 0x80U;
}

/// The length of the well-formed sequence at `offset`, or 0. Overlong forms, surrogates and values above U+10FFFF are
/// invalid: each is a way to pass a character by a filter that looked only at the shortest form.
auto valid_length(std::string_view raw, std::size_t offset) noexcept -> std::size_t {
  const auto lead   = static_cast<unsigned char>(raw[offset]);
  const auto length = sequence_length(lead);
  if (length == 0U || offset + length > raw.size()) {
    return 0U;
  }
  constexpr std::array<unsigned char, 5> lead_mask{0U, 0U, 0x1FU, 0x0FU, 0x07U};
  auto scalar = length == 1U ? static_cast<char32_t>(lead) : static_cast<char32_t>(lead & lead_mask.at(length));
  for (std::size_t index = 1U; index < length; ++index) {
    const auto byte = static_cast<unsigned char>(raw[offset + index]);
    if (!is_continuation(byte)) {
      return 0U;
    }
    scalar = (scalar << 6U) | static_cast<char32_t>(byte & 0x3FU);
  }
  const bool overlong =
      (length == 2U && scalar < 0x80U) || (length == 3U && scalar < 0x800U) || (length == 4U && scalar < 0x10000U);
  const bool surrogate = scalar >= 0xD800U && scalar <= 0xDFFFU;
  return overlong || surrogate || scalar > 0x10FFFFU ? 0U : length;
}

/// Tab, LF and CR are the structure of a transcript and stay; every other C0 control and DEL is written as an escape, so
/// output cannot carry a terminal control sequence into whatever shows it.
auto needs_escape(unsigned char byte) noexcept -> bool {
  return (byte < 0x20U && byte != '\t' && byte != '\n' && byte != '\r') || byte == 0x7FU;
}

} // namespace

namespace {

/// One character, escape or replacement of the encoded text, and where the raw bytes it stands for end.
struct unit {
  std::string text_;
  std::size_t next_;
  bool        lossy_;
};

auto unit_at(std::string_view raw, std::size_t offset) -> unit {
  const auto length = valid_length(raw, offset);
  if (length == 0U) {
    // One replacement for the invalid byte and the stray continuation bytes after it.
    auto next = offset + 1U;
    while (next < raw.size() && is_continuation(static_cast<unsigned char>(raw[next])) && valid_length(raw, next) == 0U) {
      ++next;
    }
    return {.text_ = std::string{replacement}, .next_ = next, .lossy_ = true};
  }
  if (needs_escape(static_cast<unsigned char>(raw[offset]))) {
    return {.text_  = std::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(raw[offset]))),
            .next_  = offset + 1U,
            .lossy_ = false};
  }
  return {.text_ = std::string{raw.substr(offset, length)}, .next_ = offset + length, .lossy_ = false};
}

/// As `encode_text`, keeping the end: the text starts at the first whole character from which all that follows fits.
auto encode_tail(std::string_view raw, std::size_t limit) -> encoded_text {
  auto total = std::size_t{0U};
  for (std::size_t offset = 0U; offset < raw.size();) {
    const auto next = unit_at(raw, offset);
    total += next.text_.size();
    offset = next.next_;
  }
  auto encoded = encoded_text{.text_ = {}, .truncated_ = total > limit, .lossy_ = false};
  encoded.text_.reserve(std::min(total, limit));
  for (std::size_t offset = 0U; offset < raw.size();) {
    const auto next = unit_at(raw, offset);
    offset          = next.next_;
    if (total > limit) {
      total -= next.text_.size();
      continue;
    }
    encoded.text_.append(next.text_);
    encoded.lossy_ = encoded.lossy_ || next.lossy_;
  }
  return encoded;
}

} // namespace

auto encode_text(std::string_view raw, std::size_t limit) -> encoded_text {
  auto encoded = encoded_text{.text_ = {}, .truncated_ = false, .lossy_ = false};
  encoded.text_.reserve(std::min(raw.size(), limit));
  std::size_t offset = 0U;
  while (offset < raw.size()) {
    const auto next = unit_at(raw, offset);
    if (encoded.text_.size() + next.text_.size() > limit) {
      encoded.truncated_ = true;
      break;
    }
    encoded.text_.append(next.text_);
    encoded.lossy_ = encoded.lossy_ || next.lossy_;
    offset         = next.next_;
  }
  return encoded;
}

stream_collector::stream_collector(std::size_t limit, std::span<const secret> secrets, bool keep_end)
    // A raw byte encodes to at least one byte, so `limit` raw bytes fill the text; four more let a character that
    // straddles the end be seen whole.
    : _limit(limit), _cap(limit + 4U), _keep_end(keep_end) {
  for (const auto& entry : secrets) {
    if (!entry.value_.empty()) {
      _secrets.emplace_back(entry.value_, "[redacted:" + entry.name_ + "]");
      _hold = std::max(_hold, entry.value_.size() - 1U);
    }
  }
}

auto stream_collector::trim() -> void {
  if (_kept.size() > _cap) {
    _kept.erase(0U, _kept.size() - _cap);
    _cut = true;
  }
}

auto stream_collector::keep(std::string_view piece) -> void {
  if (_keep_end) {
    // What goes from the front has been scrubbed already, so a cut never leaves part of a secret.
    _kept.append(piece);
    if (_kept.size() > 2U * _cap) {
      trim();
    }
    return;
  }
  const auto room = _cap - _kept.size();
  if (piece.size() > room) {
    _kept.append(piece.substr(0U, room));
    _dropped = true;
    _pending.clear();
    return;
  }
  _kept.append(piece);
}

auto stream_collector::scan(bool final) -> void {
  constexpr auto unknown = std::string_view::npos - 1U;
  const auto     buffer  = std::string_view{_pending};
  auto           next    = std::vector<std::size_t>(_secrets.size(), unknown);
  std::size_t    pos     = 0U;
  while (!_dropped && !_secrets.empty()) {
    // The leftmost match wins, and the longest at that place. Each value is searched for again only after the scan
    // has moved past its last hit, so a buffer full of hits is still one pass per value.
    auto best = std::string_view::npos;
    auto pick = std::size_t{0U};
    for (std::size_t index = 0U; index < _secrets.size(); ++index) {
      if (next[index] == unknown || (next[index] != std::string_view::npos && next[index] < pos)) {
        next[index] = buffer.find(_secrets[index].first, pos);
      }
      if (next[index] != std::string_view::npos &&
          (best == std::string_view::npos || next[index] < best ||
           (next[index] == best && _secrets[index].first.size() > _secrets[pick].first.size()))) {
        best = next[index];
        pick = index;
      }
    }
    if (best == std::string_view::npos) {
      break;
    }
    keep(buffer.substr(pos, best - pos));
    keep(_secrets[pick].second);
    pos = best + _secrets[pick].first.size();
  }
  if (_dropped) {
    return;
  }
  // What is left cannot hold a whole value. Unless the stream has ended, the last bytes may start one, so they stay.
  const auto held = final ? 0U : std::min(_hold, buffer.size() - pos);
  const auto emit = buffer.size() - pos - held;
  keep(buffer.substr(pos, emit));
  if (!_dropped) {
    _pending.erase(0U, pos + emit);
  }
}

auto stream_collector::feed(std::string_view chunk) -> void {
  _bytes += chunk.size();
  if (_dropped) {
    return;
  }
  _pending.append(chunk);
  scan(false);
}

auto stream_collector::fresh(bool final) -> std::string_view {
  if (final && !_dropped) {
    scan(true);
  }
  auto const from = std::min(_reported, _kept.size());
  _reported       = _kept.size();
  return std::string_view{_kept}.substr(from);
}

auto stream_collector::finish() -> stream_text {
  if (!_dropped) {
    scan(true);
  }
  auto kept = std::string_view{};
  if (_keep_end) {
    trim();
    kept = _kept;
    // The cut may lie inside a character: leave out what is left of it.
    for (auto left = 0; _cut && left < 3 && !kept.empty() && is_continuation(static_cast<unsigned char>(kept.front())); ++left) {
      kept.remove_prefix(1U);
    }
  } else {
    kept = _kept;
  }
  auto encoded = _keep_end ? encode_tail(kept, _limit) : encode_text(kept, _limit);
  return stream_text{.text_      = std::move(encoded.text_),
                     .truncated_ = _dropped || _cut || encoded.truncated_,
                     .lossy_     = encoded.lossy_,
                     .bytes_     = _bytes};
}

} // namespace centurion::supervisor
