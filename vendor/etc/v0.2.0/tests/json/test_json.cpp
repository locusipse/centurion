#include <catch2/catch_test_macros.hpp>

import std;
import etc.json;

namespace {

namespace json = etc::json;

constexpr std::string_view sample = R"({
  "daemon": {"port": 48100, "replay": false, "ratio": 0.5},
  "name": "centurion",
  "big": 18446744073709551615,
  "tags": ["a", "b", "c"],
  "nothing": null
})";

// ---------------------------------------------------------------------------
// item 12: bind multi-step chains so ->get<> is called on a checked expected
// ---------------------------------------------------------------------------

TEST_CASE("parse and pointer access read typed scalars", "[json]") {
  auto document = json::document::parse(sample);
  REQUIRE(document.has_value());

  auto port = document->at_pointer("/daemon/port");
  REQUIRE(port.has_value());
  CHECK(port->type() == json::value_type::signed_integer);
  CHECK(port->get<std::int64_t>().value() == 48100);
  CHECK(port->get<double>().value() == 48100.0);

  auto replay_val = document->at_pointer("/daemon/replay");
  REQUIRE(replay_val.has_value());
  CHECK(replay_val->get<bool>().value() == false);

  auto ratio_val = document->at_pointer("/daemon/ratio");
  REQUIRE(ratio_val.has_value());
  CHECK(ratio_val->get<double>().value() == 0.5);

  auto name_val = document->at_pointer("/name");
  REQUIRE(name_val.has_value());
  CHECK(name_val->get<std::string_view>().value() == "centurion");
  CHECK(name_val->get<std::string>().value() == "centurion");

  auto big_val = document->at_pointer("/big");
  REQUIRE(big_val.has_value());
  CHECK(big_val->get<std::uint64_t>().value() == std::numeric_limits<std::uint64_t>::max());

  auto nothing_val = document->at_pointer("/nothing");
  REQUIRE(nothing_val.has_value());
  CHECK(nothing_val->type() == json::value_type::null);

  auto root_val = document->at_pointer("");
  REQUIRE(root_val.has_value());
  CHECK(root_val->type() == json::value_type::object);

  // A nested value resolves pointers relative to itself.
  auto daemon = document->at_pointer("/daemon");
  REQUIRE(daemon.has_value());
  auto port_rel = daemon->at_pointer("/port");
  REQUIRE(port_rel.has_value());
  CHECK(port_rel->get<std::int64_t>().value() == 48100);
}

TEST_CASE("failures classify stably and keep the parser's diagnostic", "[json]") {
  auto malformed = json::document::parse("{not json");
  REQUIRE_FALSE(malformed.has_value());
  CHECK(malformed.error().code() == json::error_code::parse_failed);
  CHECK_FALSE(malformed.error().message().empty());

  auto document = json::document::parse(sample);
  REQUIRE(document.has_value());

  auto missing = document->at_pointer("/daemon/absent");
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().code() == json::error_code::not_found);

  auto name_val = document->at_pointer("/name");
  REQUIRE(name_val.has_value());

  auto mistyped = name_val->get<std::int64_t>();
  REQUIRE_FALSE(mistyped.has_value());
  CHECK(mistyped.error().code() == json::error_code::wrong_type);
  CHECK_FALSE(mistyped.error().message().empty());

  CHECK_FALSE(name_val->get_object().has_value());

  auto tags_val = document->at_pointer("/tags");
  REQUIRE(tags_val.has_value());
  CHECK_FALSE(tags_val->get_object().has_value());
}

TEST_CASE("objects and arrays iterate in document order", "[json]") {
  auto document = json::document::parse(sample);
  REQUIRE(document.has_value());

  auto root = document->root().get_object();
  REQUIRE(root.has_value());
  CHECK(root->size() == 5);

  std::vector<std::string> keys;
  for (auto const [key, unused] : *root) {
    keys.emplace_back(key);
  }
  CHECK(keys == std::vector<std::string>{"daemon", "name", "big", "tags", "nothing"});

  auto tags = document->at_pointer("/tags")->get_array();
  REQUIRE(tags.has_value());
  CHECK(tags->size() == 3);
  std::string joined;
  for (auto const element : *tags) {
    joined += element.get<std::string_view>().value();
  }
  CHECK(joined == "abc");
}

TEST_CASE("the writer builds nested documents with automatic separators", "[json][writer]") {
  json::writer writer;
  writer.begin_object()
      .key("name")
      .value("demo")
      .key("count")
      .value(std::int64_t{3})
      .key("nested")
      .begin_object()
      .key("flag")
      .value(true)
      .end_object()
      .key("items")
      .begin_array()
      .value(1)
      .value("two")
      .null()
      .end_array()
      .end_object();

  auto text = writer.finish();
  REQUIRE(text.has_value());
  CHECK(*text == R"({"name":"demo","count":3,"nested":{"flag":true},"items":[1,"two",null]})");
}

TEST_CASE("the writer escapes strings per RFC 8259", "[json][writer]") {
  json::writer writer;
  writer.begin_object().key("q\"b\\").value("line\nfeed\ttab\x01 u\xC3\xA9").end_object();

  auto text = writer.finish();
  REQUIRE(text.has_value());
  CHECK(*text == "{\"q\\\"b\\\\\":\"line\\nfeed\\ttab\\u0001 u\xC3\xA9\"}");
}

TEST_CASE("the writer rejects non-finite doubles", "[json][writer]") {
  json::writer writer;
  writer.begin_array().value(std::numeric_limits<double>::quiet_NaN()).end_array();

  auto text = writer.finish();
  REQUIRE_FALSE(text.has_value());
  CHECK(text.error().code() == json::error_code::non_finite_number);

  json::writer infinite;
  infinite.begin_array().value(std::numeric_limits<double>::infinity()).end_array();
  CHECK(infinite.finish().error().code() == json::error_code::non_finite_number);
}

TEST_CASE("finish is one-shot and null inputs degrade to errors", "[json][writer]") {
  json::writer writer;
  writer.begin_object().end_object();
  REQUIRE(writer.finish().has_value());

  // A second finish must not fabricate an empty document from the moved-out
  // buffer, and later writes are misuse too.
  auto again = writer.finish();
  REQUIRE_FALSE(again.has_value());
  CHECK(again.error().code() == json::error_code::malformed_document);
  writer.value(1);
  CHECK(writer.finish().error().code() == json::error_code::malformed_document);

  json::writer null_text;
  null_text.value(static_cast<char const*>(nullptr));
  CHECK(null_text.finish().error().code() == json::error_code::malformed_document);

  // A default-constructed string_view (null data) parses as a failure, not a
  // null-pointer crash.
  auto empty = json::document::parse(std::string_view{});
  REQUIRE_FALSE(empty.has_value());
  CHECK(empty.error().code() == json::error_code::parse_failed);
}

TEST_CASE("writer misuse is a sticky malformed_document error", "[json][writer]") {
  json::writer unbalanced;
  unbalanced.begin_object();
  CHECK(unbalanced.finish().error().code() == json::error_code::malformed_document);

  json::writer keyless;
  keyless.begin_object().value(1).end_object();
  CHECK(keyless.finish().error().code() == json::error_code::malformed_document);

  json::writer stray_key;
  stray_key.begin_array().key("k").end_array();
  CHECK(stray_key.finish().error().code() == json::error_code::malformed_document);

  json::writer two_roots;
  two_roots.value(1).value(2);
  CHECK(two_roots.finish().error().code() == json::error_code::malformed_document);

  json::writer empty;
  CHECK(empty.finish().error().code() == json::error_code::malformed_document);
}

TEST_CASE("writer output round-trips through the parser", "[json][writer]") {
  json::writer writer;
  writer.begin_object()
      .key("text")
      .value("quote \" slash \\ newline \n control \x02 utf8 \xE2\x82\xAC")
      .key("min")
      .value(std::numeric_limits<std::int64_t>::min())
      .key("max")
      .value(std::numeric_limits<std::uint64_t>::max())
      .key("ratio")
      .value(-2.25)
      .key("huge")
      .value(1e300)
      .key("truth")
      .value(false)
      .key("hole")
      .null()
      .key("nested")
      .begin_array()
      .value("inner")
      .begin_object()
      .key("depth")
      .value(2)
      .end_object()
      .end_array()
      .end_object();

  auto text = writer.finish();
  REQUIRE(text.has_value());

  auto document = json::document::parse(*text);
  REQUIRE(document.has_value());

  auto text_v = document->at_pointer("/text");
  REQUIRE(text_v.has_value());
  CHECK(text_v->get<std::string_view>().value() ==
        "quote \" slash \\ newline \n control \x02 utf8 \xE2\x82\xAC");

  auto min_v = document->at_pointer("/min");
  REQUIRE(min_v.has_value());
  CHECK(min_v->get<std::int64_t>().value() == std::numeric_limits<std::int64_t>::min());

  auto max_v = document->at_pointer("/max");
  REQUIRE(max_v.has_value());
  CHECK(max_v->get<std::uint64_t>().value() == std::numeric_limits<std::uint64_t>::max());

  auto ratio_v = document->at_pointer("/ratio");
  REQUIRE(ratio_v.has_value());
  CHECK(ratio_v->get<double>().value() == -2.25);

  auto huge_v = document->at_pointer("/huge");
  REQUIRE(huge_v.has_value());
  CHECK(huge_v->get<double>().value() == 1e300);

  auto truth_v = document->at_pointer("/truth");
  REQUIRE(truth_v.has_value());
  CHECK(truth_v->get<bool>().value() == false);

  auto hole_v = document->at_pointer("/hole");
  REQUIRE(hole_v.has_value());
  CHECK(hole_v->type() == json::value_type::null);

  auto inner_v = document->at_pointer("/nested/0");
  REQUIRE(inner_v.has_value());
  CHECK(inner_v->get<std::string_view>().value() == "inner");

  auto depth_v = document->at_pointer("/nested/1/depth");
  REQUIRE(depth_v.has_value());
  CHECK(depth_v->get<std::int64_t>().value() == 2);
}

// ---------------------------------------------------------------------------
// item 1: numeric range failures and scalar type mismatches → wrong_type
// ---------------------------------------------------------------------------

TEST_CASE("numeric range failures and type mismatches yield wrong_type", "[json]") {
  // get<uint64_t> on a negative number → NUMBER_OUT_OF_RANGE → wrong_type
  auto neg_doc = json::document::parse(R"({"n": -1})");
  REQUIRE(neg_doc.has_value());
  auto neg_val = neg_doc->at_pointer("/n");
  REQUIRE(neg_val.has_value());
  auto as_u64 = neg_val->get<std::uint64_t>();
  REQUIRE_FALSE(as_u64.has_value());
  CHECK(as_u64.error().code() == json::error_code::wrong_type);

  // get<int64_t> on UINT64_MAX → NUMBER_OUT_OF_RANGE → wrong_type
  auto umax_doc = json::document::parse(R"({"n": 18446744073709551615})");
  REQUIRE(umax_doc.has_value());
  auto umax_val = umax_doc->at_pointer("/n");
  REQUIRE(umax_val.has_value());
  auto as_i64 = umax_val->get<std::int64_t>();
  REQUIRE_FALSE(as_i64.has_value());
  CHECK(as_i64.error().code() == json::error_code::wrong_type);

  // Scalar type mismatches on a string value
  auto str_doc = json::document::parse(R"({"s": "hello"})");
  REQUIRE(str_doc.has_value());
  auto str_val = str_doc->at_pointer("/s");
  REQUIRE(str_val.has_value());

  auto bool_of_str = str_val->get<bool>();
  REQUIRE_FALSE(bool_of_str.has_value());
  CHECK(bool_of_str.error().code() == json::error_code::wrong_type);

  auto dbl_of_str = str_val->get<double>();
  REQUIRE_FALSE(dbl_of_str.has_value());
  CHECK(dbl_of_str.error().code() == json::error_code::wrong_type);

  // get<string_view> on a number → wrong_type
  auto num_doc = json::document::parse(R"({"n": 42})");
  REQUIRE(num_doc.has_value());
  auto num_val = num_doc->at_pointer("/n");
  REQUIRE(num_val.has_value());
  auto sv_of_num = num_val->get<std::string_view>();
  REQUIRE_FALSE(sv_of_num.has_value());
  CHECK(sv_of_num.error().code() == json::error_code::wrong_type);
}

// ---------------------------------------------------------------------------
// item 2: big_integer type and all value_type enum arms
// ---------------------------------------------------------------------------

TEST_CASE("value_type covers all classifications including big_integer", "[json]") {
  // The strict default parse rejects out-of-64-bit integers outright.
  auto big_doc = json::document::parse(R"({"n": 18446744073709551616})");
  REQUIRE_FALSE(big_doc.has_value());
  CHECK(big_doc.error().code() == json::error_code::parse_failed);

  // Opting in classifies them as big_integer with the raw digits readable.
  auto opted = json::document::parse(R"({"n": 184467440737095516160})",
                                     json::parse_options{.big_integers_ = true});
  REQUIRE(opted.has_value());
  auto n = opted->at_pointer("/n");
  REQUIRE(n.has_value());
  CHECK(n->type() == json::value_type::big_integer);
  CHECK(n->get_big_integer().value() == "184467440737095516160");

  auto negative = json::document::parse(R"({"m": -99999999999999999999})",
                                        json::parse_options{.big_integers_ = true});
  REQUIRE(negative.has_value());
  auto m = negative->at_pointer("/m");
  REQUIRE(m.has_value());
  CHECK(m->get_big_integer().value() == "-99999999999999999999");

  // Upstream boundary quirk (simdjson 4.6.4, documented on parse_options): a
  // positive 20-digit overflow like 2^64 classifies as a plain number error,
  // so it still fails the parse even with the option on.
  auto boundary = json::document::parse(R"({"n": 18446744073709551616})",
                                        json::parse_options{.big_integers_ = true});
  REQUIRE_FALSE(boundary.has_value());
  CHECK(boundary.error().code() == json::error_code::parse_failed);

  // In-range numbers keep their ordinary typing with the option on, and
  // get_big_integer on anything else is wrong_type.
  auto mixed = json::document::parse(R"({"small": 7})", json::parse_options{.big_integers_ = true});
  REQUIRE(mixed.has_value());
  auto small = mixed->at_pointer("/small");
  REQUIRE(small.has_value());
  CHECK(small->type() == json::value_type::signed_integer);
  CHECK(small->get<std::int64_t>().value() == 7);
  CHECK(small->get_big_integer().error().code() == json::error_code::wrong_type);

  // All arms: object, array, string, signed_integer, unsigned_integer, floating,
  //           boolean, null (big_integer covered above)
  auto all_doc = json::document::parse(
      R"({"obj":{},"arr":[],"str":"x","si":-1,"ui":18446744073709551615,"fp":1.5,"b":true,"n":null})");
  REQUIRE(all_doc.has_value());

  auto obj_v = all_doc->at_pointer("/obj");
  REQUIRE(obj_v.has_value());
  CHECK(obj_v->type() == json::value_type::object);

  auto arr_v = all_doc->at_pointer("/arr");
  REQUIRE(arr_v.has_value());
  CHECK(arr_v->type() == json::value_type::array);

  auto str_v = all_doc->at_pointer("/str");
  REQUIRE(str_v.has_value());
  CHECK(str_v->type() == json::value_type::string);

  auto si_v = all_doc->at_pointer("/si");
  REQUIRE(si_v.has_value());
  CHECK(si_v->type() == json::value_type::signed_integer);

  auto ui_v = all_doc->at_pointer("/ui");
  REQUIRE(ui_v.has_value());
  CHECK(ui_v->type() == json::value_type::unsigned_integer);

  auto fp_v = all_doc->at_pointer("/fp");
  REQUIRE(fp_v.has_value());
  CHECK(fp_v->type() == json::value_type::floating);

  auto b_v = all_doc->at_pointer("/b");
  REQUIRE(b_v.has_value());
  CHECK(b_v->type() == json::value_type::boolean);

  auto n_v = all_doc->at_pointer("/n");
  REQUIRE(n_v.has_value());
  CHECK(n_v->type() == json::value_type::null);
}

// ---------------------------------------------------------------------------
// item 3: get_array on a non-array → wrong_type
// ---------------------------------------------------------------------------

TEST_CASE("get_array on a non-array yields wrong_type", "[json]") {
  auto document = json::document::parse(sample);
  REQUIRE(document.has_value());

  // The root is an object, not an array.
  auto root_arr = document->root().get_array();
  REQUIRE_FALSE(root_arr.has_value());
  CHECK(root_arr.error().code() == json::error_code::wrong_type);

  // A scalar is also not an array.
  auto name_val = document->at_pointer("/name");
  REQUIRE(name_val.has_value());
  auto name_arr = name_val->get_array();
  REQUIRE_FALSE(name_arr.has_value());
  CHECK(name_arr.error().code() == json::error_code::wrong_type);
}

// ---------------------------------------------------------------------------
// item 4: at_pointer without leading slash → not_found
// ---------------------------------------------------------------------------

TEST_CASE("at_pointer without a leading slash yields not_found", "[json]") {
  auto document = json::document::parse(sample);
  REQUIRE(document.has_value());

  // RFC 6901 pointers must start with '/' or be empty; "daemon" is syntactically
  // invalid as a pointer and maps to INVALID_JSON_POINTER → not_found.
  auto result = document->at_pointer("daemon");
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == json::error_code::not_found);
}

// ---------------------------------------------------------------------------
// item 5: document move preserves borrowed value handles
// ---------------------------------------------------------------------------

TEST_CASE("document move preserves borrowed value handles", "[json]") {
  auto doc1 = json::document::parse(sample);
  REQUIRE(doc1.has_value());

  // Capture a value handle borrowing doc1's tape.
  auto port_before = doc1->at_pointer("/daemon/port");
  REQUIRE(port_before.has_value());

  // Move-construct doc2 from doc1; the tape ownership moves with the impl.
  json::document doc2 = std::move(*doc1);

  // The pre-move value handle is still valid (tape lives in doc2 now).
  auto as_i64 = port_before->get<std::int64_t>();
  REQUIRE(as_i64.has_value());
  CHECK(*as_i64 == 48100);

  // doc2 is independently usable.
  auto port_from_doc2 = doc2.at_pointer("/daemon/port");
  REQUIRE(port_from_doc2.has_value());
  CHECK(port_from_doc2->get<std::int64_t>().value() == 48100);
}

// ---------------------------------------------------------------------------
// item 6: empty containers parse, iterate, write, and round-trip
// ---------------------------------------------------------------------------

TEST_CASE("empty containers parse iterate and write cleanly", "[json]") {
  // Parse empty object
  auto obj_doc = json::document::parse("{}");
  REQUIRE(obj_doc.has_value());
  auto obj = obj_doc->root().get_object();
  REQUIRE(obj.has_value());
  CHECK(obj->size() == 0);
  CHECK(obj->begin() == obj->end());

  // Parse empty array
  auto arr_doc = json::document::parse("[]");
  REQUIRE(arr_doc.has_value());
  auto arr = arr_doc->root().get_array();
  REQUIRE(arr.has_value());
  CHECK(arr->size() == 0);
  CHECK(arr->begin() == arr->end());

  // Writer emits {} and []
  json::writer obj_writer;
  obj_writer.begin_object().end_object();
  auto obj_text = obj_writer.finish();
  REQUIRE(obj_text.has_value());
  CHECK(*obj_text == "{}");

  json::writer arr_writer;
  arr_writer.begin_array().end_array();
  auto arr_text = arr_writer.finish();
  REQUIRE(arr_text.has_value());
  CHECK(*arr_text == "[]");

  // Round-trip both
  auto obj_rt = json::document::parse(*obj_text);
  REQUIRE(obj_rt.has_value());
  CHECK(obj_rt->root().get_object()->size() == 0);

  auto arr_rt = json::document::parse(*arr_text);
  REQUIRE(arr_rt.has_value());
  CHECK(arr_rt->root().get_array()->size() == 0);
}

// ---------------------------------------------------------------------------
// item 7: additional writer misuse variants and sticky-first-error ordering
// ---------------------------------------------------------------------------

TEST_CASE("writer misuse variants each yield malformed_document", "[json][writer]") {
  // end_object while an array is open
  {
    json::writer w;
    w.begin_array().end_object();
    auto r = w.finish();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().code() == json::error_code::malformed_document);
  }

  // end_array while an object is open
  {
    json::writer w;
    w.begin_object().end_array();
    auto r = w.finish();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().code() == json::error_code::malformed_document);
  }

  // end_object with nothing open
  {
    json::writer w;
    w.end_object();
    auto r = w.finish();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().code() == json::error_code::malformed_document);
  }

  // key() twice in a row inside an object
  {
    json::writer w;
    w.begin_object().key("first").key("second");
    auto r = w.finish();
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().code() == json::error_code::malformed_document);
  }
}

TEST_CASE("sticky-first-error ordering: non_finite_number precedes later misuse", "[json][writer]") {
  // Write NaN (sets non_finite_number), then attempt a stray key.
  // The key call is silently swallowed because _error is already set;
  // finish reports the first error, non_finite_number.
  json::writer w;
  w.value(std::numeric_limits<double>::quiet_NaN());
  w.key("k");  // stray key; silently ignored under the sticky error
  auto r = w.finish();
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().code() == json::error_code::non_finite_number);
}

// ---------------------------------------------------------------------------
// item 8: duplicate keys — pin actual simdjson dom behavior
// ---------------------------------------------------------------------------

TEST_CASE("duplicate keys pin simdjson dom behavior", "[json]") {
  auto doc = json::document::parse(R"({"a":1,"a":2})");
  REQUIRE(doc.has_value());

  auto root = doc->root().get_object();
  REQUIRE(root.has_value());

  // simdjson DOM preserves both duplicate entries in document order.
  CHECK(root->size() == 2);

  std::vector<std::int64_t> values;
  for (auto const& [key, val] : *root) {
    CHECK(key == "a");
    auto as_i64 = val.get<std::int64_t>();
    REQUIRE(as_i64.has_value());
    values.push_back(*as_i64);
  }
  // Both entries are yielded in document order.
  CHECK(values == std::vector<std::int64_t>{1, 2});

  // at_pointer resolves to the first matching key.
  auto via_pointer = doc->at_pointer("/a");
  REQUIRE(via_pointer.has_value());
  CHECK(via_pointer->get<std::int64_t>().value() == 1);
}

// ---------------------------------------------------------------------------
// item 9: deeply nested input beyond simdjson's depth limit → parse_failed
// ---------------------------------------------------------------------------

TEST_CASE("deeply nested input beyond depth limit yields parse_failed", "[json]") {
  // simdjson's DOM depth limit is 1024; exceed it clearly.
  constexpr std::size_t depth = 1100;
  std::string deep;
  deep.reserve(depth * 2 + 4);
  for (std::size_t i = 0; i < depth; ++i) {
    deep.push_back('[');
  }
  deep += "null";
  for (std::size_t i = 0; i < depth; ++i) {
    deep.push_back(']');
  }
  auto result = json::document::parse(deep);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == json::error_code::parse_failed);
}

// ---------------------------------------------------------------------------
// item 10: writer escaping edge cases
// ---------------------------------------------------------------------------

TEST_CASE("writer escaping edge cases for NUL DEL and invalid utf-8", "[json][writer]") {
  // NUL byte (0x00) in a string_view: escaped as \u0000, round-trips.
  {
    json::writer w;
    w.value(std::string_view{"a\0b", 3});
    auto text = w.finish();
    REQUIRE(text.has_value());
    // The NUL is escaped as \u0000 in the JSON output.
    CHECK(*text == "\"a\\u0000b\"");

    auto doc = json::document::parse(*text);
    REQUIRE(doc.has_value());
    auto sv = doc->root().get<std::string_view>();
    REQUIRE(sv.has_value());
    // simdjson decodes \u0000 to a NUL byte; the string length is preserved.
    REQUIRE(sv->size() == 3);
    CHECK((*sv)[0] == 'a');
    CHECK((*sv)[1] == '\0');
    CHECK((*sv)[2] == 'b');
  }

  // DEL (0x7f): not a control character in the JSON escape sense; passes through
  // unescaped and round-trips.
  {
    json::writer w;
    w.value(std::string_view{"\x7f", 1});
    auto text = w.finish();
    REQUIRE(text.has_value());
    CHECK(*text == "\"\x7f\"");  // 0x7F passes through unescaped

    auto doc = json::document::parse(*text);
    REQUIRE(doc.has_value());
    auto sv = doc->root().get<std::string_view>();
    REQUIRE(sv.has_value());
    CHECK(*sv == std::string_view{"\x7f", 1});
  }

  // Invalid UTF-8 byte (0xFF): the writer passes it through (finish succeeds),
  // but the emitted document cannot be re-parsed because simdjson validates UTF-8.
  // NOTE: The writer does not validate UTF-8; it emits what it receives verbatim
  // for bytes ≥ 0x20 that are not quote or backslash. simdjson rejects 0xFF as
  // invalid UTF-8 on re-parse, creating an intentional write-vs-read asymmetry.
  {
    json::writer w;
    w.value(std::string_view{"\xff", 1});
    auto text = w.finish();
    REQUIRE(text.has_value());  // writer does not validate UTF-8

    auto doc = json::document::parse(*text);
    REQUIRE_FALSE(doc.has_value());  // simdjson rejects invalid UTF-8
    CHECK(doc.error().code() == json::error_code::parse_failed);
  }
}

// ---------------------------------------------------------------------------
// item 11: round-trip additions
// ---------------------------------------------------------------------------

TEST_CASE("round-trip additions for -0.0 int64-max 2^63 and json-pointer key escapes",
          "[json][writer]") {
  // -0.0: std::format emits "-0" (shortest round-trip, no decimal point).
  // simdjson (without SIMDJSON_MINUS_ZERO_AS_FLOAT) classifies "-0" as
  // signed_integer(0), discarding the floating-point negative-zero property.
  // NOTE: negative zero is not preserved through the JSON round-trip because
  // std::format("{}", -0.0) produces "-0" (integer-looking) and simdjson's DOM
  // parser stores that as INT64(0), losing the sign bit.
  {
    json::writer w;
    w.value(-0.0);
    auto text = w.finish();
    REQUIRE(text.has_value());
    CHECK(*text == "-0");  // std::format shortest round-trip for -0.0

    auto doc = json::document::parse(*text);
    REQUIRE(doc.has_value());
    CHECK(doc->root().type() == json::value_type::signed_integer);
    CHECK(doc->root().get<std::int64_t>().value() == 0);
  }

  // INT64_MAX round-trips as signed_integer with the correct value.
  {
    json::writer w;
    w.value(std::numeric_limits<std::int64_t>::max());
    auto text = w.finish();
    REQUIRE(text.has_value());
    CHECK(*text == "9223372036854775807");

    auto doc = json::document::parse(*text);
    REQUIRE(doc.has_value());
    CHECK(doc->root().type() == json::value_type::signed_integer);
    CHECK(doc->root().get<std::int64_t>().value() == std::numeric_limits<std::int64_t>::max());
  }

  // 2^63 = INT64_MAX+1 = 9223372036854775808: only fits in uint64, so simdjson
  // classifies it as unsigned_integer.
  {
    json::writer w;
    w.value(std::uint64_t{1} << 63);
    auto text = w.finish();
    REQUIRE(text.has_value());
    CHECK(*text == "9223372036854775808");

    auto doc = json::document::parse(*text);
    REQUIRE(doc.has_value());
    CHECK(doc->root().type() == json::value_type::unsigned_integer);
    CHECK(doc->root().get<std::uint64_t>().value() == (std::uint64_t{1} << 63));
  }

  // JSON-pointer key escapes: '~' in a key → ~0 in pointer; '/' in a key → ~1.
  {
    json::writer w;
    w.begin_object()
        .key("a~b")
        .value(std::int64_t{1})
        .key("a/b")
        .value(std::int64_t{2})
        .end_object();
    auto text = w.finish();
    REQUIRE(text.has_value());

    auto doc = json::document::parse(*text);
    REQUIRE(doc.has_value());

    // '~' in key → escaped as ~0 in RFC 6901 pointer
    auto tilde_val = doc->at_pointer("/a~0b");
    REQUIRE(tilde_val.has_value());
    CHECK(tilde_val->get<std::int64_t>().value() == 1);

    // '/' in key → escaped as ~1 in RFC 6901 pointer
    auto slash_val = doc->at_pointer("/a~1b");
    REQUIRE(slash_val.has_value());
    CHECK(slash_val->get<std::int64_t>().value() == 2);
  }
}


TEST_CASE("writer.number emits raw integer tokens that round-trip big integers", "[json][writer]") {
  json::writer writer;
  writer.begin_object()
      .key("huge")
      .number("184467440737095516160")
      .key("negative")
      .number("-99999999999999999999")
      .key("zero")
      .number("0")
      .end_object();
  auto text = writer.finish();
  REQUIRE(text.has_value());
  CHECK(*text == R"({"huge":184467440737095516160,"negative":-99999999999999999999,"zero":0})");

  // The emitted document round-trips through the opt-in parse.
  auto reread = json::document::parse(*text, json::parse_options{.big_integers_ = true});
  REQUIRE(reread.has_value());
  auto huge = reread->at_pointer("/huge");
  REQUIRE(huge.has_value());
  CHECK(huge->get_big_integer().value() == "184467440737095516160");

  // Malformed digit strings are sticky misuse, not emitted text.
  for (auto const bad : {"", "-", "007", "+5", "1.5", "1e3", "12a"}) {
    json::writer rejecting;
    rejecting.begin_array().number(bad).end_array();
    auto outcome = rejecting.finish();
    REQUIRE_FALSE(outcome.has_value());
    CHECK(outcome.error().code() == json::error_code::malformed_document);
  }
}

// ---------------------------------------------------------------------------
// Subtree re-emission: writer.value(parsed value) and minify
// ---------------------------------------------------------------------------

TEST_CASE("minify re-emits every scalar type and container byte-stably", "[json][reemit]") {
  // Structure, strings, and integers re-emit byte-identically from an
  // already-minified source; floats go through the shortest-round-trip policy.
  constexpr std::string_view minified =
      R"({"array":[1,-2,3],"deep":{"inner":{"leaf":null}},"flag":true,"off":false,)"
      R"("text":"hi","unsigned":18446744073709551615})";
  auto document = json::document::parse(minified);
  REQUIRE(document.has_value());

  auto text = json::minify(document->root());
  REQUIRE(text.has_value());
  CHECK(*text == minified);

  // Idempotence: re-parsing the emission and minifying again is a fixpoint,
  // which is the structural round-trip in one check.
  auto reparsed = json::document::parse(*text);
  REQUIRE(reparsed.has_value());
  CHECK(json::minify(reparsed->root()).value() == *text);
}

TEST_CASE("minify round-trips floats by value under the shortest form", "[json][reemit]") {
  auto document = json::document::parse(R"({"half":0.5,"exp":1e2,"neg":-2.25})");
  REQUIRE(document.has_value());
  auto text = json::minify(document->root());
  REQUIRE(text.has_value());

  auto reparsed = json::document::parse(*text);
  REQUIRE(reparsed.has_value());
  CHECK(reparsed->at_pointer("/half")->get<double>().value() == 0.5);
  CHECK(reparsed->at_pointer("/exp")->get<double>().value() == 100.0);
  CHECK(reparsed->at_pointer("/neg")->get<double>().value() == -2.25);
  // The spelling may legitimately differ ("1e2" → "100"); the value may not.
}

TEST_CASE("minify re-escapes unicode and control-character strings", "[json][reemit]") {
  // UTF-8 passes through raw; C0 controls re-escape through the writer's own
  // escaping (conventional two-character escapes, \u00XX otherwise).
  auto document = json::document::parse("{\"s\":\"café \\u0001\\n\\t\\\" \\\\\"}");
  REQUIRE(document.has_value());
  auto text = json::minify(document->root());
  REQUIRE(text.has_value());
  CHECK(*text == "{\"s\":\"café \\u0001\\n\\t\\\" \\\\\"}");

  auto reparsed = json::document::parse(*text);
  REQUIRE(reparsed.has_value());
  CHECK(reparsed->at_pointer("/s")->get<std::string_view>().value() ==
        document->at_pointer("/s")->get<std::string_view>().value());
}

TEST_CASE("minify re-emits big integers through the digit path", "[json][reemit]") {
  auto document = json::document::parse(R"({"huge":184467440737095516160,"tiny":-1})",
                                        json::parse_options{.big_integers_ = true});
  REQUIRE(document.has_value());
  REQUIRE(document->at_pointer("/huge")->type() == json::value_type::big_integer);

  auto text = json::minify(document->root());
  REQUIRE(text.has_value());
  CHECK(*text == R"({"huge":184467440737095516160,"tiny":-1})");
}

TEST_CASE("a parsed subtree embeds mid-document under a key", "[json][reemit]") {
  auto document = json::document::parse(R"({"result":{"ok":true,"items":[1,2]},"noise":0})");
  REQUIRE(document.has_value());
  auto subtree = document->at_pointer("/result");
  REQUIRE(subtree.has_value());

  json::writer writer;
  writer.begin_object()
      .key("agent")
      .value("worker-1")
      .key("result")
      .value(*subtree)
      .key("attempt")
      .value(2)
      .end_object();
  auto text = writer.finish();
  REQUIRE(text.has_value());
  CHECK(*text == R"({"agent":"worker-1","result":{"ok":true,"items":[1,2]},"attempt":2})");

  // A scalar subtree composes inside an array like any other value overload.
  json::writer array_writer;
  array_writer.begin_array().value(*document->at_pointer("/noise")).end_array();
  CHECK(array_writer.finish().value() == "[0]");
}

TEST_CASE("subtree emission respects the writer's sticky error", "[json][reemit]") {
  auto document = json::document::parse(R"({"k":1})");
  REQUIRE(document.has_value());

  // A writer that already failed ignores the subtree and reports the first
  // error at finish, exactly like every other value overload.
  json::writer writer;
  writer.value(1).value(2); // second root: sticky malformed_document
  writer.value(document->root());
  auto outcome = writer.finish();
  REQUIRE_FALSE(outcome.has_value());
  CHECK(outcome.error().code() == json::error_code::malformed_document);

  // A subtree emitted where no value may go records the same misuse.
  json::writer keyless;
  keyless.begin_object().value(document->root()).end_object();
  auto keyless_outcome = keyless.finish();
  REQUIRE_FALSE(keyless_outcome.has_value());
  CHECK(keyless_outcome.error().code() == json::error_code::malformed_document);
}

// ---------------------------------------------------------------------------
// raw_fragment: splicing already-serialized JSON
// ---------------------------------------------------------------------------

TEST_CASE("a fragment occupies one value position anywhere a value may go",
          "[json][writer][fragment]") {
  SECTION("as the root value") {
    json::writer writer;
    writer.raw_fragment(R"({"cached":true})");
    CHECK(writer.finish().value() == R"({"cached":true})");
  }
  SECTION("as an object member") {
    json::writer writer;
    writer.begin_object().key("payload").raw_fragment(R"({"a":[1,2]})").end_object();
    CHECK(writer.finish().value() == R"({"payload":{"a":[1,2]}})");
  }
  SECTION("as an array element") {
    json::writer writer;
    writer.begin_array().raw_fragment("[1,2]").raw_fragment("{}").end_array();
    CHECK(writer.finish().value() == R"([[1,2],{}])");
  }
  SECTION("several fragments alongside ordinary values") {
    json::writer writer;
    writer.begin_object()
        .key("name")
        .value("demo")
        .key("first")
        .raw_fragment(R"({"x":1})")
        .key("count")
        .value(2)
        .key("second")
        .raw_fragment(R"([true,null])")
        .end_object();
    CHECK(writer.finish().value() ==
          R"({"name":"demo","first":{"x":1},"count":2,"second":[true,null]})");
  }
  SECTION("a bare scalar fragment") {
    json::writer writer;
    writer.begin_array().raw_fragment("42").raw_fragment("null").raw_fragment(R"("text")").end_array();
    CHECK(writer.finish().value() == R"([42,null,"text"])");
  }
}

TEST_CASE("a fragment is appended verbatim, not re-escaped", "[json][writer][fragment]") {
  // Whatever the caller asserts is what lands: the writer neither re-escapes
  // nor reformats the bytes.
  json::writer writer;
  writer.begin_object().key("raw").raw_fragment(R"({"k":"a\"b","n":1e2})").end_object();
  CHECK(writer.finish().value() == R"({"raw":{"k":"a\"b","n":1e2}})");
}

TEST_CASE("a structurally broken fragment records the sticky error",
          "[json][writer][fragment][error]") {
  // Each of these would emit output that cannot be parsed back, so the writer
  // refuses at finish() rather than shipping invalid JSON.
  for (auto const bad : {"", "   ", "{", "}", "[", "]", "{]", "[}", R"({"a":1)",
                         R"("unterminated)", R"({"a":"x")"}) {
    INFO("fragment: " << bad);
    json::writer writer;
    writer.begin_object().key("k").raw_fragment(bad).end_object();
    auto const outcome = writer.finish();
    REQUIRE_FALSE(outcome.has_value());
    CHECK(outcome.error().code() == json::error_code::malformed_document);
  }
}

TEST_CASE("bracket-like bytes inside strings do not unbalance a fragment",
          "[json][writer][fragment]") {
  // The scan must skip string contents, escapes included, or perfectly good
  // fragments would be rejected.
  for (auto const good : {R"({"a":"}"})", R"({"a":"]["})", R"({"a":"\""})",
                          R"({"a":"\\"})", R"(["{","}","[","]"])"}) {
    INFO("fragment: " << good);
    json::writer writer;
    writer.raw_fragment(good);
    auto const outcome = writer.finish();
    REQUIRE(outcome.has_value());
    CHECK(*outcome == good);
    // And the emitted document really does parse back.
    CHECK(json::document::parse(*outcome).has_value());
  }
}

TEST_CASE("parse -> minify -> raw_fragment round-trips byte-for-byte",
          "[json][writer][fragment][reemit]") {
  // The safe pairing: a fragment produced by this library needs no assertion
  // from the caller, and splicing it changes nothing.
  constexpr std::string_view source = R"({"b":[1,2,{"c":null}],"a":"x \" y"})";
  auto document = json::document::parse(source);
  REQUIRE(document.has_value());
  auto const minified = json::minify(document->root());
  REQUIRE(minified.has_value());

  json::writer writer;
  writer.begin_object().key("wrapped").raw_fragment(*minified).end_object();
  auto const text = writer.finish();
  REQUIRE(text.has_value());

  auto reparsed = json::document::parse(*text);
  REQUIRE(reparsed.has_value());
  auto const inner = reparsed->at_key("wrapped");
  REQUIRE(inner.has_value());
  CHECK(json::minify(*inner).value() == *minified);
}

TEST_CASE("a fragment respects an existing sticky error", "[json][writer][fragment][error]") {
  json::writer writer;
  writer.value(1).value(2); // second root: sticky malformed_document
  writer.raw_fragment(R"({"a":1})");
  auto const outcome = writer.finish();
  REQUIRE_FALSE(outcome.has_value());
  CHECK(outcome.error().code() == json::error_code::malformed_document);
}

// ---------------------------------------------------------------------------
// at_key: literal key lookup
// ---------------------------------------------------------------------------

TEST_CASE("at_key resolves keys that JSON pointer syntax would mangle",
          "[json][at_key]") {
  // `/` separates pointer segments and `~` introduces a pointer escape, so a
  // naive `"/" + key` lookup silently misresolves for these keys. at_key takes
  // the key literally.
  auto document = json::document::parse(R"({"a/b":1,"a~b":2,"plain":3,"~1":4})");
  REQUIRE(document.has_value());

  CHECK(document->at_key("a/b")->get<std::int64_t>().value() == 1);
  CHECK(document->at_key("a~b")->get<std::int64_t>().value() == 2);
  CHECK(document->at_key("plain")->get<std::int64_t>().value() == 3);
  CHECK(document->at_key("~1")->get<std::int64_t>().value() == 4);

  // The naive composed pointer does not reach the same members: "/a/b" is two
  // segments, and "/a~b" is a malformed escape.
  CHECK_FALSE(document->at_pointer("/a/b").has_value());
  CHECK_FALSE(document->at_pointer("/a~b").has_value());
  // Correctly escaped pointers do agree with at_key, which pins the equivalence.
  CHECK(document->at_pointer("/a~1b")->get<std::int64_t>().value() == 1);
  CHECK(document->at_pointer("/a~0b")->get<std::int64_t>().value() == 2);
}

TEST_CASE("at_key classifies misses the same way at_pointer does", "[json][at_key]") {
  auto document = json::document::parse(R"({"obj":{"inner":1},"scalar":7,"arr":[1]})");
  REQUIRE(document.has_value());

  auto const missing = document->at_key("absent");
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().code() == json::error_code::not_found);
  CHECK_FALSE(missing.error().message().empty());

  // Not an object: a scalar and an array both fail as wrong_type.
  auto const on_scalar = document->at_key("scalar")->at_key("nope");
  REQUIRE_FALSE(on_scalar.has_value());
  CHECK(on_scalar.error().code() == json::error_code::wrong_type);

  auto const on_array = document->at_key("arr")->at_key("nope");
  REQUIRE_FALSE(on_array.has_value());
  CHECK(on_array.error().code() == json::error_code::wrong_type);

  // Nested lookup composes without building any pointer string.
  CHECK(document->at_key("obj")->at_key("inner")->get<std::int64_t>().value() == 1);
}

// ---------------------------------------------------------------------------
// Integer overload selection
// ---------------------------------------------------------------------------

TEST_CASE("every integer width writes without a call-site cast", "[json][writer][integer]") {
  // The regression this closes: on a platform where size_t and uint64_t are
  // distinct types, value(size_t) used to be ambiguous and fail to compile.
  std::size_t const size_value = 7;
  std::uint32_t const u32 = 32;
  std::uint16_t const u16 = 16;
  std::int16_t const i16 = -16;
  unsigned char const uchar = 8;
  signed char const schar = -8;
  long const long_value = -100;
  unsigned long const ulong_value = 100;
  long long const llong_value = -1000;
  unsigned long long const ullong_value = 1000;

  json::writer writer;
  writer.begin_array()
      .value(size_value)
      .value(u32)
      .value(u16)
      .value(i16)
      .value(uchar)
      .value(schar)
      .value(long_value)
      .value(ulong_value)
      .value(llong_value)
      .value(ullong_value)
      .end_array();
  CHECK(writer.finish().value() == "[7,32,16,-16,8,-8,-100,100,-1000,1000]");
}

TEST_CASE("bool still renders as a boolean, not as a number", "[json][writer][integer]") {
  // The template excludes bool precisely so it keeps selecting value(bool).
  json::writer writer;
  writer.begin_array().value(true).value(false).end_array();
  CHECK(writer.finish().value() == "[true,false]");

  bool const flag = true;
  json::writer named;
  named.value(flag);
  CHECK(named.finish().value() == "true");
}

TEST_CASE("floating and fixed-width paths are unchanged", "[json][writer][integer]") {
  json::writer writer;
  writer.begin_array()
      .value(0.5)
      .value(std::int64_t{-9007199254740993})
      .value(std::numeric_limits<std::uint64_t>::max())
      .value(std::numeric_limits<std::int64_t>::min())
      .end_array();
  CHECK(writer.finish().value() ==
        "[0.5,-9007199254740993,18446744073709551615,-9223372036854775808]");
}

// ---------------------------------------------------------------------------
// Reusable parser
// ---------------------------------------------------------------------------

TEST_CASE("a reusable parser parses a sequence of documents", "[json][parser]") {
  json::parser parser;
  constexpr std::array<std::string_view, 3> events{
      R"({"id":1,"delta":"a"})", R"({"id":2,"delta":"b"})", R"({"id":3,"delta":"c"})"};

  std::vector<std::int64_t> ids;
  std::vector<std::string> deltas;
  for (auto const event : events) {
    auto document = parser.parse(event);
    REQUIRE(document.has_value());
    ids.push_back(document->at_key("id")->get<std::int64_t>().value());
    // Copied out, per the lifetime contract: the next parse invalidates it.
    deltas.push_back(document->at_key("delta")->get<std::string>().value());
  }

  CHECK(ids == std::vector<std::int64_t>{1, 2, 3});
  CHECK(deltas == std::vector<std::string>{"a", "b", "c"});
}

TEST_CASE("a reusable parser matches document::parse on every surface", "[json][parser]") {
  constexpr std::string_view text = R"({"daemon":{"port":48100},"tags":["a","b"],"f":0.25})";

  json::parser parser;
  auto reused = parser.parse(text);
  auto owned = json::document::parse(text);
  REQUIRE(reused.has_value());
  REQUIRE(owned.has_value());

  CHECK(json::minify(reused->root()).value() == json::minify(owned->root()).value());
  CHECK(reused->at_pointer("/daemon/port")->get<std::int64_t>().value() ==
        owned->at_pointer("/daemon/port")->get<std::int64_t>().value());
  CHECK(reused->at_key("f")->get<double>().value() == owned->at_key("f")->get<double>().value());
  CHECK(reused->root().get_object()->size() == owned->root().get_object()->size());
}

TEST_CASE("a reusable parser reports failures like the one-shot", "[json][parser][error]") {
  json::parser parser;

  auto const malformed = parser.parse("{not json");
  REQUIRE_FALSE(malformed.has_value());
  CHECK(malformed.error().code() == json::error_code::parse_failed);
  CHECK_FALSE(malformed.error().message().empty());

  // A failed parse leaves the parser usable for the next document.
  auto const recovered = parser.parse(R"({"ok":true})");
  REQUIRE(recovered.has_value());
  CHECK(recovered->at_key("ok")->get<bool>().value() == true);

  CHECK_FALSE(parser.parse("").has_value()); // empty input, non-null buffer path
}

TEST_CASE("a reusable parser honors parse_options", "[json][parser][big-integer]") {
  json::parser parser;
  constexpr std::string_view text = R"({"huge":184467440737095516160})";

  CHECK_FALSE(parser.parse(text).has_value()); // strict default still rejects

  auto opted = parser.parse(text, json::parse_options{.big_integers_ = true});
  REQUIRE(opted.has_value());
  auto const huge = opted->at_key("huge");
  REQUIRE(huge.has_value());
  CHECK(huge->type() == json::value_type::big_integer);
  CHECK(huge->get_big_integer().value() == "184467440737095516160");
}

TEST_CASE("a reusable parser is move-only and movable", "[json][parser]") {
  static_assert(!std::copyable<json::parser>);
  static_assert(std::movable<json::parser>);

  json::parser parser;
  REQUIRE(parser.parse(R"({"a":1})").has_value());

  json::parser moved{std::move(parser)};
  auto document = moved.parse(R"({"b":2})");
  REQUIRE(document.has_value());
  CHECK(document->at_key("b")->get<std::int64_t>().value() == 2);
}

} // namespace
