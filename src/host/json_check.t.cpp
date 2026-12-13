// The structural JSON Schema check the anthropic vendor applies to structured answers and tool inputs (ADR-0116
// section 3): each keyword it checks, the pointer it reports, and keywords it leaves alone.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.host.json_check;

namespace {

namespace check = centurion::host::json_check;

constexpr auto person =
    R"({"type":"object","required":["name","age"],"additionalProperties":false,"properties":{"name":{"type":"string","minLength":1,"maxLength":4},"age":{"type":"integer","minimum":0,"exclusiveMaximum":150},"tags":{"type":"array","maxItems":2,"items":{"enum":["a","b"]}},"kind":{"const":"p"}}})";

} // namespace

TEST_CASE("json_check: a conforming value passes", "[json_check]") {
  CHECK_FALSE(check::violation(person, R"({"name":"Ana","age":30,"tags":["a"],"kind":"p"})"));
  CHECK_FALSE(check::violation(person, R"({"name":"Ünï","age":30.0})"));
}

TEST_CASE("json_check: each keyword reports where it broke", "[json_check]") {
  CHECK(check::violation(person, R"({"name":"Ana"})") == "/age breaks required");
  CHECK(check::violation(person, R"({"name":"Ana","age":1,"x":0})") == "/x breaks additionalProperties");
  CHECK(check::violation(person, R"({"name":"","age":1})") == "/name breaks minLength");
  CHECK(check::violation(person, R"({"name":"Anabel","age":1})") == "/name breaks maxLength");
  CHECK(check::violation(person, R"({"name":"Ana","age":1.5})") == "/age breaks type");
  CHECK(check::violation(person, R"({"name":"Ana","age":-1})") == "/age breaks minimum");
  CHECK(check::violation(person, R"({"name":"Ana","age":150})") == "/age breaks exclusiveMaximum");
  CHECK(check::violation(person, R"({"name":"Ana","age":1,"tags":["a","b","a"]})") == "/tags breaks maxItems");
  CHECK(check::violation(person, R"({"name":"Ana","age":1,"tags":["c"]})") == "/tags/0 breaks enum");
  CHECK(check::violation(person, R"({"name":"Ana","age":1,"kind":"q"})") == "/kind breaks const");
  CHECK(check::violation(person, R"([1])") == "/ breaks type");
}

TEST_CASE("json_check: anyOf, oneOf and type lists", "[json_check]") {
  constexpr auto either = R"({"anyOf":[{"type":"string"},{"type":"null"}]})";
  CHECK_FALSE(check::violation(either, R"(null)"));
  CHECK(check::violation(either, R"(1)") == "/ breaks anyOf");
  constexpr auto one = R"({"oneOf":[{"type":"number"},{"type":"integer"}]})";
  CHECK(check::violation(one, R"(1)") == "/ breaks oneOf");
  CHECK_FALSE(check::violation(one, R"(1.5)"));
  CHECK_FALSE(check::violation(R"({"type":["string","null"]})", R"(null)"));
}

TEST_CASE("json_check: keywords it does not check never fail", "[json_check]") {
  CHECK_FALSE(check::violation(R"({"type":"string","pattern":"^x$","format":"email"})", R"("y")"));
  CHECK_FALSE(check::violation(R"({"$ref":"#/defs/a"})", R"(1)"));
  CHECK(check::violation(R"(false)", R"(1)") == "/ breaks false");
  CHECK(check::violation(R"({})", R"(not json)") == "/ is not JSON");
}
