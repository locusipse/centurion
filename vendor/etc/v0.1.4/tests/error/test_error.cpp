#include <catch2/catch_test_macros.hpp>

import etc.error;
import std;

namespace {

enum class parse_code { unexpected_token, depth_exceeded };
enum class io_code { not_found, permission_denied };

using parse_error = etc::basic_error<parse_code>;
using io_error    = etc::basic_error<io_code>;

// The concept admits scoped enums only.
static_assert(etc::error_code_type<parse_code>);
static_assert(!etc::error_code_type<int>);
static_assert(!etc::error_code_type<std::string>);
enum unscoped_code { legacy };
static_assert(!etc::error_code_type<unscoped_code>);

// Distinct enums instantiate distinct, non-interchangeable carriers.
static_assert(!std::is_same_v<parse_error, io_error>);
static_assert(!std::is_constructible_v<parse_error, io_code, std::string>);

} // namespace

TEST_CASE("basic_error carries the code and message it was constructed with", "[error]") {
  const parse_error failure(parse_code::depth_exceeded, "nesting exceeds 32 levels");
  CHECK(failure.code() == parse_code::depth_exceeded);
  CHECK(failure.message() == "nesting exceeds 32 levels");
}

TEST_CASE("basic_error captures the call site as its source location", "[error]") {
  const io_error failure(io_code::not_found, "no such file");
  CHECK(std::string_view(failure.location().file_name()).ends_with("test_error.cpp"));
  CHECK(failure.location().line() > 0);
}

TEST_CASE("basic_error works as the error type of std::expected", "[error]") {
  const auto fail = [](bool trigger) -> std::expected<int, parse_error> {
    if (trigger) {
      return std::unexpected(parse_error(parse_code::unexpected_token, "expected '}'"));
    }
    return 7;
  };

  CHECK(fail(false).value() == 7);
  const auto failed = fail(true);
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().code() == parse_code::unexpected_token);
  CHECK(failed.error().message() == "expected '}'");
}

// ---------------------------------------------------------------------------
// item 15: exact source location — line, file, and explicit override
// ---------------------------------------------------------------------------

TEST_CASE("basic_error captures the exact call-site line", "[error]") {
  // Capture the location of this line; the construction must be on the next line
  // so that location().line() == here.line() + 1.
  auto const here = std::source_location::current();
  const parse_error failure(parse_code::depth_exceeded, "msg");

  CHECK(failure.location().line() == here.line() + 1);
  CHECK(std::string_view(failure.location().file_name()).ends_with("test_error.cpp"));
}

TEST_CASE("basic_error preserves an explicit location argument verbatim", "[error]") {
  auto const explicit_loc = std::source_location::current();
  // Pass explicit_loc as the location; the stored location must equal it exactly.
  const parse_error with_loc(parse_code::unexpected_token, "override", explicit_loc);

  CHECK(with_loc.location().line() == explicit_loc.line());
  CHECK(std::string_view(with_loc.location().file_name()) ==
        std::string_view(explicit_loc.file_name()));
  CHECK(with_loc.location().column() == explicit_loc.column());
}
