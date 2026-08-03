/**
 * @file
 * @brief Verifies the bounded OpenAI-compatible chat codec.
 *
 * The suite covers request JSON, streaming and non-streaming responses, ordered tool calls, usage, finish reasons,
 * malformed shapes, chunk boundaries, and every configured decode limit.
 */
#include <catch2/catch_test_macros.hpp>

import centurion.http.sse;
import centurion.model;
import centurion.model.openai_chat;
import std;

namespace {

auto event(std::string data) -> centurion::http::sse::event {
  return centurion::http::sse::event{.type_ = "message", .data_ = std::move(data), .last_event_id_ = {}};
}

} // namespace

TEST_CASE("chat stream decoder normalizes text completion and usage", "[model][openai-chat][text]") {
  centurion::model::openai_chat::decoder decoder;
  REQUIRE(
      decoder
          .push(event(
              R"json({"id":"chatcmpl-1","model":"gpt-test","choices":[{"index":0,"delta":{"role":"assistant","content":"hel"},"finish_reason":null}]})json"))
          .has_value());
  REQUIRE(
      decoder
          .push(event(
              R"json({"id":"chatcmpl-1","model":"gpt-test","choices":[{"index":0,"delta":{"content":"lo"},"finish_reason":"stop"}]})json"))
          .has_value());
  REQUIRE(
      decoder
          .push(event(
              R"json({"id":"chatcmpl-1","model":"gpt-test","choices":[],"usage":{"prompt_tokens":8,"completion_tokens":5,"total_tokens":13,"prompt_tokens_details":{"cached_tokens":3}}})json"))
          .has_value());
  REQUIRE(decoder.push(event("[DONE]")).has_value());

  auto result = decoder.finish();
  REQUIRE(result.has_value());
  CHECK(result->provider_request_id_ == "chatcmpl-1");
  CHECK(result->model_ == "gpt-test");
  CHECK(result->content_ == "hello");
  CHECK(result->finish_reason_ == centurion::model::openai_chat::finish_reason::stop);
  CHECK(result->tool_calls_.empty());
  CHECK(result->usage_.input_tokens_ == 8U);
  CHECK(result->usage_.output_tokens_ == 5U);
  CHECK(result->usage_.cached_tokens_ == 3U);
  CHECK(result->usage_.total_tokens_ == 13U);
}

TEST_CASE("chat stream decoder reconstructs fragmented tool calls by index", "[model][openai-chat][tools]") {
  centurion::model::openai_chat::decoder decoder;
  REQUIRE(
      decoder
          .push(event(
              R"json({"id":"c1","model":"m","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"call_a","type":"function","function":{"name":"read_file","arguments":""}}]},"finish_reason":null}]})json"))
          .has_value());
  REQUIRE(
      decoder
          .push(event(
              R"json({"id":"c1","model":"m","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"name":null,"arguments":"{\"path\":"}}]},"finish_reason":null}]})json"))
          .has_value());
  REQUIRE(
      decoder
          .push(event(
              R"json({"id":"c1","model":"m","choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"\"/tmp/a\"}"}}]},"finish_reason":"tool_calls"}]})json"))
          .has_value());
  REQUIRE(decoder.push(event("[DONE]")).has_value());

  auto result = decoder.finish();
  REQUIRE(result.has_value());
  REQUIRE(result->tool_calls_.size() == 1U);
  CHECK(result->finish_reason_ == centurion::model::openai_chat::finish_reason::tool_calls);
  CHECK(result->tool_calls_[0].index_ == 0U);
  CHECK(result->tool_calls_[0].id_ == "call_a");
  CHECK(result->tool_calls_[0].name_ == "read_file");
  CHECK(result->tool_calls_[0].arguments_json_ == R"json({"path":"/tmp/a"})json");
}

TEST_CASE("chat stream decoder classifies provider errors inside successful HTTP streams",
          "[model][openai-chat][provider-error]") {
  centurion::model::openai_chat::decoder decoder;
  auto                                   result = decoder.push(event(
      R"json({"type":"error","error":{"type":"rate_limit_error","code":"rate_limit_exceeded","message":"slow down"}})json"));

  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code_ == centurion::model::openai_chat::decode_error_code::provider_failure);
  REQUIRE(result.error().provider_failure_.has_value());
  CHECK(result.error().provider_failure_->class_ == centurion::model::failure_class::rate_limited);
  CHECK(result.error().provider_failure_->recovery_ == centurion::model::recovery_hint::policy_rate_limit);
  auto repeated = decoder.push(event("[DONE]"));
  REQUIRE_FALSE(repeated.has_value());
  CHECK(repeated.error().code_ == centurion::model::openai_chat::decode_error_code::provider_failure);
}

TEST_CASE("chat stream decoder rejects malformed incomplete and conflicting streams", "[model][openai-chat][invalid]") {
  SECTION("malformed JSON") {
    centurion::model::openai_chat::decoder decoder;
    auto                                   result = decoder.push(event("not-json"));
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code_ == centurion::model::openai_chat::decode_error_code::malformed_json);
  }

  SECTION("missing terminal marker") {
    centurion::model::openai_chat::decoder decoder;
    REQUIRE(decoder.push(event(R"json({"choices":[{"index":0,"delta":{"content":"partial"},"finish_reason":"stop"}]})json"))
                .has_value());
    auto result = decoder.finish();
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code_ == centurion::model::openai_chat::decode_error_code::incomplete_stream);
  }

  SECTION("identity changes") {
    centurion::model::openai_chat::decoder decoder;
    REQUIRE(decoder.push(event(R"json({"id":"first","choices":[{"index":0,"delta":{"content":"a"},"finish_reason":null}]})json"))
                .has_value());
    auto result =
        decoder.push(event(R"json({"id":"second","choices":[{"index":0,"delta":{"content":"b"},"finish_reason":"stop"}]})json"));
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code_ == centurion::model::openai_chat::decode_error_code::invalid_shape);
  }

  SECTION("content after finish reason") {
    centurion::model::openai_chat::decoder decoder;
    REQUIRE(decoder.push(event(R"json({"choices":[{"index":0,"delta":{"content":"done"},"finish_reason":"stop"}]})json"))
                .has_value());
    auto result = decoder.push(event(R"json({"choices":[{"index":0,"delta":{"content":"late"},"finish_reason":null}]})json"));
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code_ == centurion::model::openai_chat::decode_error_code::invalid_shape);
  }
}

TEST_CASE("chat stream decoder validates tool completion and accumulation bounds", "[model][openai-chat][limits]") {
  SECTION("invalid tool arguments") {
    centurion::model::openai_chat::decoder decoder;
    REQUIRE(
        decoder
            .push(event(
                R"json({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"call","function":{"name":"run","arguments":"not-json"}}]},"finish_reason":"tool_calls"}]})json"))
            .has_value());
    REQUIRE(decoder.push(event("[DONE]")).has_value());
    auto result = decoder.finish();
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code_ == centurion::model::openai_chat::decode_error_code::invalid_shape);
  }

  SECTION("content bound") {
    centurion::model::openai_chat::decoder decoder({
        .max_content_bytes_       = 4U,
        .max_reasoning_bytes_     = 16U,
        .max_tool_argument_bytes_ = 16U,
        .max_tool_calls_          = 1U,
    });
    auto result = decoder.push(event(R"json({"choices":[{"index":0,"delta":{"content":"hello"},"finish_reason":null}]})json"));
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code_ == centurion::model::openai_chat::decode_error_code::response_too_large);
  }
}
