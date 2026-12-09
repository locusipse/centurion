// Scrubbing, cutting and encoding of captured output, without a process.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.supervisor;

namespace {

namespace sup = centurion::supervisor;

constexpr auto replacement = std::string_view{"\xEF\xBF\xBD"};

auto collect(std::size_t limit, std::vector<sup::secret> secrets, std::vector<std::string> chunks) -> sup::stream_text {
  auto collector = sup::stream_collector{limit, secrets};
  for (const auto& chunk : chunks) {
    collector.feed(chunk);
  }
  return collector.finish();
}

} // namespace

TEST_CASE("valid text passes through unchanged", "[supervisor][encoding]") {
  const auto encoded = sup::encode_text("plain, tab\t, newline\n, carriage\r and \xC3\xA9", 100U);
  CHECK(encoded.text_ == "plain, tab\t, newline\n, carriage\r and \xC3\xA9");
  CHECK_FALSE(encoded.truncated_);
  CHECK_FALSE(encoded.lossy_);
}

TEST_CASE("the cut falls on a character boundary", "[supervisor][encoding]") {
  CHECK(sup::encode_text("a\xC3\xA9", 2U).text_ == "a");
  CHECK(sup::encode_text("a\xC3\xA9", 2U).truncated_);
  CHECK(sup::encode_text("\xC3\xA9\xC3\xA9", 3U).text_ == "\xC3\xA9");
  CHECK(sup::encode_text("\xC3\xA9\xC3\xA9", 4U).text_ == "\xC3\xA9\xC3\xA9");
  CHECK_FALSE(sup::encode_text("\xC3\xA9\xC3\xA9", 4U).truncated_);
  CHECK(sup::encode_text("\xF0\x9F\x98\x80", 3U).text_.empty());
  CHECK(sup::encode_text("\xF0\x9F\x98\x80", 4U).text_ == "\xF0\x9F\x98\x80");
}

TEST_CASE("invalid bytes become one replacement per run and mark the text lossy", "[supervisor][encoding]") {
  const auto mixed = sup::encode_text("a\xFF"
                                      "b\xC3(c",
                                      100U);
  CHECK(mixed.text_ == std::string{"a"} + std::string{replacement} + "b" + std::string{replacement} + "(c");
  CHECK(mixed.lossy_);
  CHECK(sup::encode_text("\xFF\x80\x80", 100U).text_ == replacement);
  CHECK(sup::encode_text("\xC0\xAF", 100U).text_ == replacement);                                // overlong
  CHECK(sup::encode_text("\xED\xA0\x80", 100U).text_ == replacement);                            // a surrogate
  CHECK(sup::encode_text("\xF4\x90\x80\x80", 100U).text_ == replacement);                        // above U+10FFFF
  CHECK(sup::encode_text("ab\xC3", 100U).text_ == std::string{"ab"} + std::string{replacement}); // cut short
}

TEST_CASE("control characters are escaped, so a stream cannot carry a terminal sequence", "[supervisor][encoding]") {
  CHECK(sup::encode_text("\x1b[31m", 100U).text_ == "\\u001b[31m");
  CHECK(sup::encode_text(std::string_view{"a\0b", 3U}, 100U).text_ == "a\\u0000b");
  CHECK(sup::encode_text("\x7f", 100U).text_ == "\\u007f");
}

TEST_CASE("the ceiling is on the encoded text, so a control-heavy stream keeps fewer raw bytes", "[supervisor][encoding]") {
  const auto raw     = std::string(100U, '\x01');
  const auto encoded = sup::encode_text(raw, 60U);
  CHECK(encoded.text_.size() == 60U);
  CHECK(encoded.truncated_);
  const auto collected = collect(60U, {}, {raw});
  CHECK(collected.text_.size() == 60U);
  CHECK(collected.truncated_);
  CHECK(collected.bytes_ == 100U);
  CHECK(collect(7U, {}, {std::string(100U, '\x01')}).text_.size() == 6U); // an escape never fits in part
}

TEST_CASE("the collector counts the bytes past the ceiling", "[supervisor][encoding]") {
  const auto many = collect(10U, {}, {std::string(100U, 'a'), std::string(1000U, 'b')});
  CHECK(many.text_ == std::string(10U, 'a'));
  CHECK(many.truncated_);
  CHECK(many.bytes_ == 1100U);

  const auto exact = collect(5U, {}, {"abc", "de"});
  CHECK(exact.text_ == "abcde");
  CHECK_FALSE(exact.truncated_);
  CHECK(exact.bytes_ == 5U);

  const auto over = collect(5U, {}, {"abcdef"});
  CHECK(over.text_ == "abcde");
  CHECK(over.truncated_);
}

TEST_CASE("a character split across reads is whole", "[supervisor][encoding]") {
  const auto split = collect(100U, {}, {"a\xC3", "\xA9z"});
  CHECK(split.text_ == "a\xC3\xA9z");
  CHECK_FALSE(split.lossy_);
}

TEST_CASE("a replacement past the ceiling does not make the text lossy", "[supervisor][encoding]") {
  const auto cut = collect(3U, {}, {"abc\xFF"});
  CHECK(cut.text_ == "abc");
  CHECK(cut.truncated_);
  CHECK_FALSE(cut.lossy_);
}

TEST_CASE("a secret is replaced by its name wherever the reads fall", "[supervisor][encoding]") {
  const auto secrets = std::vector<sup::secret>{{.name_ = "TOKEN", .value_ = "s3cr3t-value"}};
  const auto input   = std::string{"before s3cr3t-value after, again s3cr3t-value"};
  const auto want    = std::string{"before [redacted:TOKEN] after, again [redacted:TOKEN]"};
  CHECK(collect(1000U, secrets, {input}).text_ == want);
  for (std::size_t cut = 0U; cut <= input.size(); ++cut) {
    INFO("split at " << cut);
    CHECK(collect(1000U, secrets, {input.substr(0U, cut), input.substr(cut)}).text_ == want);
  }
  auto bytewise = std::vector<std::string>{};
  for (const auto ch : input) {
    bytewise.emplace_back(1U, ch);
  }
  CHECK(collect(1000U, secrets, bytewise).text_ == want);
}

TEST_CASE("a secret that straddles the ceiling is never shown in part", "[supervisor][encoding]") {
  const auto secrets = std::vector<sup::secret>{{.name_ = "TOKEN", .value_ = "s3cr3t-value"}};
  for (std::size_t limit = 1U; limit <= 40U; ++limit) {
    const auto text = collect(limit, secrets, {"abcd", "s3cr3t", "-value", "tail"}).text_;
    INFO("limit " << limit << " gave " << text);
    CHECK_FALSE(text.contains("s3c"));
    CHECK(text.size() <= limit);
    CHECK(std::string{"abcd[redacted:TOKEN]tail"}.starts_with(text));
  }
}

TEST_CASE("the longest of the secrets at one place wins, and an empty one is ignored", "[supervisor][encoding]") {
  const auto secrets = std::vector<sup::secret>{
      {.name_ = "SHORT", .value_ = "abc"}, {.name_ = "LONG", .value_ = "abcdef"}, {.name_ = "EMPTY", .value_ = ""}};
  CHECK(collect(1000U, secrets, {"abcdefabc"}).text_ == "[redacted:LONG][redacted:SHORT]");
  CHECK(collect(1000U, secrets, {"nothing here"}).text_ == "nothing here");
}

TEST_CASE("the start of a secret at the end of the stream is only text", "[supervisor][encoding]") {
  const auto secrets = std::vector<sup::secret>{{.name_ = "TOKEN", .value_ = "s3cr3t-value"}};
  CHECK(collect(1000U, secrets, {"xx s3cr3t-va"}).text_ == "xx s3cr3t-va");
}

TEST_CASE("a secret in raw bytes is found though it would not encode as itself", "[supervisor][encoding]") {
  const auto secrets = std::vector<sup::secret>{{.name_ = "KEY", .value_ = "\x01\x02\xFF\xFE\xFD\xFC"}};
  CHECK(collect(1000U, secrets,
                {"a\x01\x02\xFF", "\xFE\xFD\xFC"
                                  "b"})
            .text_ == "a[redacted:KEY]b");
}
