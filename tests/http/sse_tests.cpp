/**
 * @file
 * @brief Verifies incremental bounded Server-Sent Events parsing.
 *
 * The suite splits valid and malformed streams across arbitrary chunks and checks fields, line endings, UTF-8 bytes,
 * limits, reset behavior, and terminal flushing in `centurion.http.sse`.
 */
#include <catch2/catch_test_macros.hpp>

import centurion.http.sse;
import std;

namespace {

auto feed_one_byte_at_a_time(centurion::http::sse::parser& parser, std::string_view bytes)
    -> std::expected<std::vector<centurion::http::sse::event>, centurion::http::sse::error> {
  std::vector<centurion::http::sse::event> events;
  for (const auto byte : bytes) {
    auto parsed = parser.push(std::string_view(std::addressof(byte), 1U));
    if (!parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
    std::ranges::move(*parsed, std::back_inserter(events));
  }
  return events;
}

} // namespace

TEST_CASE("SSE framing survives every byte boundary and preserves event state", "[http][sse][fragmentation]") {
  centurion::http::sse::parser parser;
  const auto                   input = std::string{"\xEF\xBB\xBF", 3} +
                                       ": ignored\r\nid: run-7\r\nevent: token\r\ndata: hello\r\ndata: world\r\n\r\n"
                                       "data: next\n\n";

  auto events = feed_one_byte_at_a_time(parser, input);
  REQUIRE(events.has_value());
  REQUIRE(events->size() == 2U);
  CHECK((*events)[0].type_ == "token");
  CHECK((*events)[0].data_ == "hello\nworld");
  CHECK((*events)[0].last_event_id_ == "run-7");
  CHECK((*events)[1].type_ == "message");
  CHECK((*events)[1].data_ == "next");
  CHECK((*events)[1].last_event_id_ == "run-7");
  CHECK(parser.finish().has_value());
}

TEST_CASE("SSE framing accepts CR, LF, and CRLF line endings", "[http][sse][line-endings]") {
  centurion::http::sse::parser parser;
  auto                         events = parser.push("data: one\r\rdata: two\n\ndata: three\r\n\r\n");

  REQUIRE(events.has_value());
  REQUIRE(events->size() == 3U);
  CHECK((*events)[0].data_ == "one");
  CHECK((*events)[1].data_ == "two");
  CHECK((*events)[2].data_ == "three");
}

TEST_CASE("SSE framing is invariant across every two-chunk split", "[http][sse][fragmentation]") {
  constexpr auto input = std::string_view{"event: delta\r\ndata: first\r\ndata: second\r\n\r\ndata: [DONE]\n\n"};

  for (std::size_t split = 0; split <= input.size(); ++split) {
    centurion::http::sse::parser             parser;
    std::vector<centurion::http::sse::event> events;
    auto                                     first = parser.push(input.substr(0U, split));
    REQUIRE(first.has_value());
    std::ranges::move(*first, std::back_inserter(events));
    auto second = parser.push(input.substr(split));
    REQUIRE(second.has_value());
    std::ranges::move(*second, std::back_inserter(events));

    REQUIRE(events.size() == 2U);
    CHECK(events[0].type_ == "delta");
    CHECK(events[0].data_ == "first\nsecond");
    CHECK(events[1].type_ == "message");
    CHECK(events[1].data_ == "[DONE]");
  }
}

TEST_CASE("SSE EOF discards an event without a terminating blank line", "[http][sse][eof]") {
  centurion::http::sse::parser parser;
  auto                         events = parser.push("data: complete\n\ndata: incomplete\n");

  REQUIRE(events.has_value());
  REQUIRE(events->size() == 1U);
  CHECK(events->front().data_ == "complete");
  CHECK(parser.finish().has_value());
  auto after_finish = parser.push("\n");
  REQUIRE_FALSE(after_finish.has_value());
  CHECK(after_finish.error().code_ == centurion::http::sse::error_code::finished);
}

TEST_CASE("SSE finalization honors a terminal CR blank line", "[http][sse][eof]") {
  centurion::http::sse::parser parser;
  auto                         before_eof = parser.push("data: complete\r\r");
  REQUIRE(before_eof.has_value());
  CHECK(before_eof->empty());

  auto at_eof = parser.finish();
  REQUIRE(at_eof.has_value());
  REQUIRE(at_eof->size() == 1U);
  CHECK(at_eof->front().data_ == "complete");
}

TEST_CASE("SSE empty data dispatches and NUL event ids are ignored", "[http][sse][fields]") {
  centurion::http::sse::parser parser;
  const auto                   first  = std::string{"id: stable\ndata\n\n"};
  auto                         second = std::string{"id: bad"};
  second.push_back('\0');
  second.append("id\ndata:\n\n");

  auto first_events = parser.push(first);
  REQUIRE(first_events.has_value());
  REQUIRE(first_events->size() == 1U);
  CHECK(first_events->front().data_.empty());
  CHECK(first_events->front().last_event_id_ == "stable");

  auto second_events = parser.push(second);
  REQUIRE(second_events.has_value());
  REQUIRE(second_events->size() == 1U);
  CHECK(second_events->front().last_event_id_ == "stable");
}

TEST_CASE("SSE line and event bounds fail closed and remain sticky", "[http][sse][limits]") {
  SECTION("line bound") {
    centurion::http::sse::parser parser({.max_line_bytes_ = 8U, .max_event_bytes_ = 64U});
    auto                         result = parser.push("data: 123");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code_ == centurion::http::sse::error_code::line_too_large);
    auto repeated = parser.push("\n\n");
    REQUIRE_FALSE(repeated.has_value());
    CHECK(repeated.error().code_ == centurion::http::sse::error_code::line_too_large);
  }

  SECTION("event bound") {
    centurion::http::sse::parser parser({.max_line_bytes_ = 64U, .max_event_bytes_ = 8U});
    auto                         result = parser.push("data: 12345678\n");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code_ == centurion::http::sse::error_code::event_too_large);
  }

  SECTION("invalid limits") {
    centurion::http::sse::parser parser({.max_line_bytes_ = 0U, .max_event_bytes_ = 1U});
    auto                         result = parser.push("");
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code_ == centurion::http::sse::error_code::invalid_limits);
  }
}
