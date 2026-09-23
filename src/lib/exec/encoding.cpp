/**
 * @file
 * @brief UTF-8 validation, lossy repair, and boundary-aware truncation for captured output.
 */
module centurion.exec;

import std;

namespace centurion::exec {

namespace {

/** @brief How many bytes the sequence starting with `lead` claims, or 0 when it cannot start one. */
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
  // 0x80–0xBF is a continuation with no lead; 0xF8–0xFF never appears in UTF-8.
  return 0U;
}

auto is_continuation(unsigned char byte) noexcept -> bool {
  return (byte & 0xC0U) == 0x80U;
}

/** @brief The scalar value a validated sequence encodes. */
auto decode_scalar(std::string_view raw, std::size_t offset, std::size_t length) noexcept -> char32_t {
  const auto lead = static_cast<unsigned char>(raw[offset]);
  if (length == 1U) {
    return lead;
  }
  constexpr std::array<unsigned char, 5> lead_mask{0U, 0U, 0x1FU, 0x0FU, 0x07U};
  auto                                   value = static_cast<char32_t>(lead & lead_mask.at(length));
  for (std::size_t index = 1U; index < length; ++index) {
    value = (value << 6U) | static_cast<char32_t>(static_cast<unsigned char>(raw[offset + index]) & 0x3FU);
  }
  return value;
}

/**
 * @brief Classify the sequence at `offset`.
 * @return Its length when it is a well-formed, canonically-encoded scalar; 0 otherwise.
 *
 * Overlong forms, surrogates and values above U+10FFFF are rejected as
 * invalid rather than decoded. Each is a distinct way to smuggle a scalar past
 * a filter that only inspected the shortest form, so accepting them here would
 * make "valid UTF-8" a weaker claim than it sounds.
 */
auto valid_sequence_length(std::string_view raw, std::size_t offset) noexcept -> std::size_t {
  const auto lead   = static_cast<unsigned char>(raw[offset]);
  const auto length = sequence_length(lead);
  if (length == 0U || offset + length > raw.size()) {
    return 0U;
  }
  for (std::size_t index = 1U; index < length; ++index) {
    if (!is_continuation(static_cast<unsigned char>(raw[offset + index]))) {
      return 0U;
    }
  }
  const auto scalar = decode_scalar(raw, offset, length);
  if (length == 2U && scalar < 0x80U) {
    return 0U;
  }
  if (length == 3U && scalar < 0x800U) {
    return 0U;
  }
  if (length == 4U && scalar < 0x10000U) {
    return 0U;
  }
  if (scalar > 0x10FFFFU) {
    return 0U;
  }
  if (scalar >= 0xD800U && scalar <= 0xDFFFU) {
    return 0U;
  }
  return length;
}

/** @brief Whether this scalar must be escaped rather than emitted literally. */
auto needs_escape(char32_t scalar) noexcept -> bool {
  // Tab, newline and carriage return are structure in a transcript and stay as
  // themselves; JSON escapes them on serialization. Every other C0 control, and
  // DEL, is escaped so a transcript cannot carry a terminal control sequence
  // into whatever renders it.
  if (scalar == U'\t' || scalar == U'\n' || scalar == U'\r') {
    return false;
  }
  return scalar < 0x20U || scalar == 0x7FU;
}

constexpr std::string_view replacement = "\xEF\xBF\xBD"; // U+FFFD

} // namespace

auto boundary_before(std::string_view raw, std::size_t limit) -> std::size_t {
  const auto keep = std::min(limit, raw.size());
  if (keep == 0U) {
    return 0U;
  }
  // Walk back from the cut over continuation bytes to the lead that starts the
  // sequence spanning it. At most three steps: a longer run of continuations is
  // already invalid, and invalid bytes are the encoder's problem to mark, not
  // this function's to repair.
  std::size_t start = keep;
  for (std::size_t steps = 0U; start > 0U && steps < 4U; ++steps) {
    const auto candidate = static_cast<unsigned char>(raw[start - 1U]);
    --start;
    if (!is_continuation(candidate)) {
      // `start` is a lead byte, or a byte that cannot lead a sequence at all.
      // Keep the sequence only when all of it is below the cut; an incomplete
      // tail means the rest was dropped and is never coming.
      const auto length = sequence_length(candidate);
      if (length > 1U && start + length > keep) {
        return start;
      }
      return keep;
    }
  }
  // Nothing but continuation bytes behind the cut: no boundary to back off to,
  // so keep what we have and let the encoder mark it.
  return keep;
}

auto encode_stream(std::string_view raw, bool truncated) -> encoded_stream {
  encoded_stream encoded;
  encoded.truncated_ = truncated;
  encoded.text_.reserve(raw.size());

  std::size_t offset = 0U;
  while (offset < raw.size()) {
    const auto length = valid_sequence_length(raw, offset);
    if (length == 0U) {
      // One replacement per maximal invalid subpart, so a run of garbage does
      // not expand into one U+FFFD per byte.
      encoded.text_.append(replacement);
      ++encoded.replacements_;
      encoded.encoding_ = stream_encoding::lossy_utf8;
      ++offset;
      while (offset < raw.size() && is_continuation(static_cast<unsigned char>(raw[offset])) &&
             valid_sequence_length(raw, offset) == 0U) {
        ++offset;
      }
      continue;
    }
    const auto scalar = decode_scalar(raw, offset, length);
    if (needs_escape(scalar)) {
      // Escaped as a JSON-style \u sequence. The text this encoder returns is
      // the STRING CONTENT a JSON serializer will then quote, so the escape is
      // spelled out here rather than left to a serializer that would emit the
      // raw control byte inside quotes.
      encoded.text_.append(std::format("\\u{:04x}", static_cast<std::uint32_t>(scalar)));
    } else {
      encoded.text_.append(raw.substr(offset, length));
    }
    offset += length;
  }
  return encoded;
}

} // namespace centurion::exec
