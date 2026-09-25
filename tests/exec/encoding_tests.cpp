// @file encoding_tests.cpp
// @brief Encoding captured command output into text fit for `result_json` (task 5806).
//
// The encoder runs AFTER the command has already executed, so its central
// property is that it never fails: every byte sequence has an encoding, and
// anything that could not be represented faithfully is marked rather than
// hidden. These cases are mostly about ugly input — invalid sequences,
// overlong forms, control bytes, ceilings landing mid-character — because
// well-formed UTF-8 is the one case that cannot go wrong.

#include <catch2/catch_test_macros.hpp>

import centurion.exec;
import std;

namespace {

using centurion::exec::boundary_before;
using centurion::exec::encode_stream;
using centurion::exec::stream_encoding;

/** @brief Build a byte string from raw values, so a case can state exact bytes. */
auto bytes(std::initializer_list<unsigned char> values) -> std::string {
  std::string raw;
  raw.reserve(values.size());
  for (const auto value : values) {
    raw.push_back(static_cast<char>(value));
  }
  return raw;
}

} // namespace

TEST_CASE("valid UTF-8 passes through unchanged and unmarked", "[exec][encoding][5806]") {
  // The encoder must not "repair" text that was already correct: a transcript
  // marked lossy when nothing was lost would make the marker worthless.
  for (const auto& sample : {std::string("plain ascii"), std::string("héllo wörld"), std::string("日本語のテキスト"),
                             std::string("emoji \xF0\x9F\x9A\x80 end"), std::string("tab\tnewline\ncarriage\r")}) {
    INFO(sample);
    const auto encoded = encode_stream(sample);
    CHECK(encoded.text_ == sample);
    CHECK(encoded.encoding_ == stream_encoding::utf8);
    CHECK(encoded.replacements_ == 0U);
    CHECK_FALSE(encoded.truncated_);
  }
}

TEST_CASE("an empty stream encodes to nothing and is not lossy", "[exec][encoding][5806]") {
  const auto encoded = encode_stream("");
  CHECK(encoded.text_.empty());
  CHECK(encoded.encoding_ == stream_encoding::utf8);
}

TEST_CASE("invalid bytes are replaced and the stream says so", "[exec][encoding][5806]") {
  // The marker is the point. A caller that cannot tell a faithful transcript
  // from a repaired one has to treat every transcript as suspect.
  const auto encoded = encode_stream(bytes({'a', 0xFF, 'b'}));
  CHECK(encoded.encoding_ == stream_encoding::lossy_utf8);
  CHECK(encoded.replacements_ == 1U);
  CHECK(encoded.text_ == "a\xEF\xBF\xBD"
                         "b");
}

TEST_CASE("a run of invalid bytes collapses to one replacement", "[exec][encoding][5806]") {
  // Binary output would otherwise expand: one U+FFFD per byte turns a 3-byte
  // garbage run into 9 bytes, and a large one into a memory problem caused by
  // the repair rather than the input.
  const auto encoded = encode_stream(bytes({0xE0, 0x80, 0x80, 'x'}));
  CHECK(encoded.encoding_ == stream_encoding::lossy_utf8);
  CHECK(encoded.replacements_ == 1U);
  CHECK(encoded.text_ == "\xEF\xBF\xBD"
                         "x");
}

TEST_CASE("a truncated multi-byte sequence at the end is replaced, not dropped", "[exec][encoding][5806]") {
  const auto encoded = encode_stream(bytes({'a', 0xE6, 0x97}));
  CHECK(encoded.encoding_ == stream_encoding::lossy_utf8);
  CHECK(encoded.text_ == "a\xEF\xBF\xBD");
}

TEST_CASE("overlong forms, surrogates and out-of-range scalars are invalid", "[exec][encoding][5806]") {
  // Each of these decodes to a legitimate-looking scalar under a naive decoder.
  // Accepting them would make "valid UTF-8" a weaker claim than it sounds: the
  // same character would have several spellings, and a filter that inspected
  // only the canonical one could be walked straight past.
  struct sample {
    std::string_view name;
    std::string      raw;
  };
  const auto samples = std::array{
      sample{"overlong two-byte solidus", bytes({0xC0, 0xAF})},
      sample{"overlong three-byte NUL", bytes({0xE0, 0x80, 0x80})},
      sample{"overlong four-byte", bytes({0xF0, 0x80, 0x80, 0x80})},
      sample{"lone high surrogate U+D800", bytes({0xED, 0xA0, 0x80})},
      sample{"lone low surrogate U+DFFF", bytes({0xED, 0xBF, 0xBF})},
      sample{"beyond U+10FFFF", bytes({0xF4, 0x90, 0x80, 0x80})},
      sample{"five-byte sequence", bytes({0xF8, 0x88, 0x80, 0x80, 0x80})},
      sample{"lone continuation byte", bytes({0x80})},
  };
  for (const auto& [name, raw] : samples) {
    INFO(name);
    const auto encoded = encode_stream(raw);
    CHECK(encoded.encoding_ == stream_encoding::lossy_utf8);
    CHECK(encoded.replacements_ >= 1U);
    // Whatever it was, it is not passed through.
    CHECK(encoded.text_.find(raw) == std::string::npos);
  }
}

TEST_CASE("C0 controls are escaped so a transcript cannot drive a terminal", "[exec][encoding][5806]") {
  // A command that emits an escape sequence must not be able to repaint, clear
  // or retitle whatever later renders its transcript.
  const auto encoded = encode_stream(bytes({0x1B, '[', '2', 'J', 0x07}));
  CHECK(encoded.text_ == "\\u001b[2J\\u0007");
  // Escaping is not a repair: nothing was lost, so the stream stays faithful.
  CHECK(encoded.encoding_ == stream_encoding::utf8);
  CHECK(encoded.replacements_ == 0U);

  SECTION("a NUL byte is escaped rather than terminating the text") {
    const auto embedded = encode_stream(bytes({'a', 0x00, 'b'}));
    CHECK(embedded.text_ == "a\\u0000b");
  }

  SECTION("DEL is escaped too") {
    CHECK(encode_stream(bytes({0x7F})).text_ == "\\u007f");
  }
}

TEST_CASE("tab, newline and carriage return survive as themselves", "[exec][encoding][5806]") {
  // These are structure in a transcript rather than control codes to defend
  // against, and a JSON serializer escapes them on the way out anyway.
  const auto encoded = encode_stream("line\tone\r\nline two\n");
  CHECK(encoded.text_ == "line\tone\r\nline two\n");
  CHECK(encoded.encoding_ == stream_encoding::utf8);
}

TEST_CASE("a byte ceiling never splits a character", "[exec][encoding][5806]") {
  // Cutting mid-sequence would invent invalid UTF-8 the command never wrote,
  // and the stream would then be marked lossy because of our limit rather than
  // its output.
  const std::string text = "aé日"; // 1 + 2 + 3 bytes.
  REQUIRE(text.size() == 6U);

  CHECK(boundary_before(text, 0U) == 0U);
  CHECK(boundary_before(text, 1U) == 1U); // after 'a'
  CHECK(boundary_before(text, 2U) == 1U); // mid-'é' backs off
  CHECK(boundary_before(text, 3U) == 3U); // after 'é'
  CHECK(boundary_before(text, 4U) == 3U); // mid-'日' backs off
  CHECK(boundary_before(text, 5U) == 3U); // still mid-'日'
  CHECK(boundary_before(text, 6U) == 6U); // whole string
  CHECK(boundary_before(text, 99U) == 6U);

  SECTION("a buffer already ending mid-sequence is trimmed at its own length") {
    // The limit is not the only way to end mid-character: a stream that simply
    // stopped there has an incomplete tail too, and the rest is never coming.
    const auto partial = bytes({'a', 0xE6, 0x97});
    CHECK(boundary_before(partial, partial.size()) == 1U);
  }

  SECTION("a boundary-respecting prefix encodes cleanly") {
    const auto kept    = boundary_before(text, 4U);
    const auto encoded = encode_stream(std::string_view(text).substr(0, kept), true);
    CHECK(encoded.encoding_ == stream_encoding::utf8);
    CHECK(encoded.replacements_ == 0U);
    CHECK(encoded.truncated_);
    CHECK(encoded.text_ == "aé");
  }
}

TEST_CASE("the boundary walk terminates on bytes that lead nothing", "[exec][encoding][5806]") {
  // Invalid input must not send the backoff scanning indefinitely, and it must
  // not silently eat valid text behind the garbage either.
  const auto continuations = bytes({0x80, 0x80, 0x80, 0x80, 0x80, 0x80});
  CHECK(boundary_before(continuations, 5U) <= 5U);

  const auto trailing_garbage = bytes({'a', 'b', 0xFF});
  CHECK(boundary_before(trailing_garbage, 3U) == 3U);
}

TEST_CASE("truncation is reported independently of fidelity", "[exec][encoding][5806]") {
  // "Cut short" and "could not be represented" are different facts about a
  // transcript, and a reader may care about either.
  const auto cut_but_clean = encode_stream("hello", true);
  CHECK(cut_but_clean.truncated_);
  CHECK(cut_but_clean.encoding_ == stream_encoding::utf8);

  const auto whole_but_lossy = encode_stream(bytes({0xFF}), false);
  CHECK_FALSE(whole_but_lossy.truncated_);
  CHECK(whole_but_lossy.encoding_ == stream_encoding::lossy_utf8);
}

TEST_CASE("encoded text is always valid UTF-8, whatever went in", "[exec][encoding][5806]") {
  // The closing property: the encoder is total, and its output can always
  // become `result_json` without tripping the column's json_valid CHECK.
  const auto validate = [](std::string_view text) {
    std::size_t offset = 0U;
    while (offset < text.size()) {
      const auto  lead   = static_cast<unsigned char>(text[offset]);
      std::size_t length = 0U;
      if (lead < 0x80U) {
        length = 1U;
      } else if ((lead & 0xE0U) == 0xC0U) {
        length = 2U;
      } else if ((lead & 0xF0U) == 0xE0U) {
        length = 3U;
      } else if ((lead & 0xF8U) == 0xF0U) {
        length = 4U;
      } else {
        return false;
      }
      if (offset + length > text.size()) {
        return false;
      }
      for (std::size_t index = 1U; index < length; ++index) {
        if ((static_cast<unsigned char>(text[offset + index]) & 0xC0U) != 0x80U) {
          return false;
        }
      }
      offset += length;
    }
    return true;
  };

  // Every byte value on its own, then every value adjacent to a valid
  // character, so a lead byte that swallows its neighbour is caught too.
  for (unsigned value = 0U; value <= 0xFFU; ++value) {
    const auto single = bytes({static_cast<unsigned char>(value)});
    INFO(value);
    CHECK(validate(encode_stream(single).text_));
    const auto adjacent = single + "é";
    CHECK(validate(encode_stream(adjacent).text_));
  }

  // And a deterministic pseudo-random byte soup, which is what a command that
  // writes binary to stdout actually produces.
  std::mt19937                            generator(20260923U);
  std::uniform_int_distribution<unsigned> byte_value(0U, 255U);
  for (int trial = 0; trial < 200; ++trial) {
    std::string soup;
    for (int index = 0; index < 64; ++index) {
      soup.push_back(static_cast<char>(byte_value(generator)));
    }
    INFO(trial);
    const auto encoded = encode_stream(soup);
    CHECK(validate(encoded.text_));
    // And the same after a ceiling lands anywhere in it.
    for (std::size_t limit = 0U; limit <= soup.size(); limit += 7U) {
      const auto kept = boundary_before(soup, limit);
      CHECK(kept <= limit);
      CHECK(validate(encode_stream(std::string_view(soup).substr(0, kept), true).text_));
    }
  }
}
