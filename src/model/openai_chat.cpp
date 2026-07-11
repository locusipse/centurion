module;

#include <simdjson.h>

module centurion.model.openai_chat;

import centurion.http.sse;
import centurion.model;
import std;

namespace centurion::model::openai_chat {
namespace {

struct tool_builder {
  std::size_t index_{};
  std::string id_;
  std::string name_;
  std::string arguments_;
};

auto optional_string(simdjson::dom::element parent, std::string_view key, bool& invalid) -> std::optional<std::string_view> {
  simdjson::dom::element element;
  const auto             status = parent[key].get(element);
  if (status == simdjson::NO_SUCH_FIELD) {
    return std::nullopt;
  }
  if (status || element.is_null()) {
    invalid = status != simdjson::SUCCESS;
    return std::nullopt;
  }
  std::string_view value;
  if (element.get(value)) {
    invalid = true;
    return std::nullopt;
  }
  return value;
}

auto optional_uint(simdjson::dom::element parent, std::string_view key, bool& invalid) -> std::optional<std::uint64_t> {
  simdjson::dom::element element;
  const auto             status = parent[key].get(element);
  if (status == simdjson::NO_SUCH_FIELD) {
    return std::nullopt;
  }
  if (status || element.is_null()) {
    invalid = status != simdjson::SUCCESS;
    return std::nullopt;
  }
  std::uint64_t value{};
  if (element.get(value)) {
    invalid = true;
    return std::nullopt;
  }
  return value;
}

auto append_bounded(std::string& destination, std::string_view fragment, std::size_t limit) -> bool {
  if (destination.size() > limit || fragment.size() > limit - destination.size()) {
    return false;
  }
  destination.append(fragment);
  return true;
}

} // namespace

struct decoder::state {
  decode_limits                       limits_;
  std::string                         request_id_;
  std::string                         model_;
  std::string                         content_;
  std::string                         reasoning_;
  std::map<std::size_t, tool_builder> tools_;
  usage                               usage_;
  std::optional<finish_reason>        finish_reason_;
  std::optional<decode_error>         failure_;
  bool                                done_{};
  bool                                finalized_{};

  auto fail(decode_error_code code, std::string message, std::optional<failure> provider = std::nullopt)
      -> std::unexpected<decode_error> {
    failure_ = decode_error{.code_ = code, .message_ = std::move(message), .provider_failure_ = std::move(provider)};
    return std::unexpected(*failure_);
  }

  auto set_identity(std::string& destination, std::optional<std::string_view> value) -> bool {
    if (!value || value->empty()) {
      return true;
    }
    if (destination.empty()) {
      destination = *value;
      return true;
    }
    return destination == *value;
  }

  auto process_usage(simdjson::dom::element document) -> bool {
    simdjson::dom::element value;
    const auto             status = document["usage"].get(value);
    if (status == simdjson::NO_SUCH_FIELD || (!status && value.is_null())) {
      return true;
    }
    if (status || !value.is_object()) {
      return false;
    }
    bool invalid{};
    if (auto prompt_tokens = optional_uint(value, "prompt_tokens", invalid)) {
      usage_.input_tokens_ = prompt_tokens;
    } else if (auto input_tokens = optional_uint(value, "input_tokens", invalid)) {
      usage_.input_tokens_ = input_tokens;
    }
    if (auto completion_tokens = optional_uint(value, "completion_tokens", invalid)) {
      usage_.output_tokens_ = completion_tokens;
    } else if (auto output_tokens = optional_uint(value, "output_tokens", invalid)) {
      usage_.output_tokens_ = output_tokens;
    }
    if (auto parsed = optional_uint(value, "total_tokens", invalid)) {
      usage_.total_tokens_ = parsed;
    }
    simdjson::dom::element details;
    if (!value["prompt_tokens_details"].get(details) && details.is_object()) {
      if (auto parsed = optional_uint(details, "cached_tokens", invalid)) {
        usage_.cached_tokens_ = parsed;
      }
    } else if (!value["input_tokens_details"].get(details) && details.is_object()) {
      if (auto parsed = optional_uint(details, "cached_tokens", invalid)) {
        usage_.cached_tokens_ = parsed;
      }
    }
    return !invalid;
  }

  auto process_tool_call(simdjson::dom::element value) -> bool {
    std::uint64_t raw_index{};
    if (value["index"].get(raw_index) || raw_index > std::numeric_limits<std::size_t>::max()) {
      return false;
    }
    const auto index = static_cast<std::size_t>(raw_index);
    if (!tools_.contains(index) && tools_.size() >= limits_.max_tool_calls_) {
      failure_ = decode_error{.code_             = decode_error_code::response_too_large,
                              .message_          = "Chat response contained too many tool calls",
                              .provider_failure_ = std::nullopt};
      return false;
    }
    auto  position = tools_.try_emplace(index, tool_builder{.index_ = index, .id_ = {}, .name_ = {}, .arguments_ = {}}).first;
    auto& tool     = position->second;
    bool  invalid{};
    if (auto type = optional_string(value, "type", invalid); type && !type->empty() && *type != "function") {
      return false;
    }
    if (auto id = optional_string(value, "id", invalid); id && !id->empty()) {
      if (!tool.id_.empty() && tool.id_ != *id) {
        return false;
      }
      tool.id_ = *id;
    }
    simdjson::dom::element function;
    const auto             function_status = value["function"].get(function);
    if (function_status != simdjson::NO_SUCH_FIELD) {
      if (function_status || !function.is_object()) {
        return false;
      }
      if (auto name = optional_string(function, "name", invalid); name && !name->empty()) {
        if (!tool.name_.empty() && tool.name_ != *name) {
          return false;
        }
        tool.name_ = *name;
      }
      if (auto arguments = optional_string(function, "arguments", invalid); arguments) {
        if (!append_bounded(tool.arguments_, *arguments, limits_.max_tool_argument_bytes_)) {
          failure_ = decode_error{.code_             = decode_error_code::response_too_large,
                                  .message_          = "Tool-call arguments exceeded their byte limit",
                                  .provider_failure_ = std::nullopt};
          return false;
        }
      }
    }
    return !invalid;
  }

  auto process_choice(simdjson::dom::element choice) -> bool {
    if (finish_reason_) {
      return false;
    }
    std::uint64_t index{};
    if (choice["index"].get(index) || index != 0U) {
      return false;
    }
    simdjson::dom::element delta;
    const auto             delta_status = choice["delta"].get(delta);
    if (delta_status != simdjson::NO_SUCH_FIELD) {
      if (delta_status || !delta.is_object()) {
        return false;
      }
      bool invalid{};
      if (auto content = optional_string(delta, "content", invalid);
          content && !append_bounded(content_, *content, limits_.max_content_bytes_)) {
        failure_ = decode_error{.code_             = decode_error_code::response_too_large,
                                .message_          = "Assistant content exceeded its byte limit",
                                .provider_failure_ = std::nullopt};
        return false;
      }
      if (auto reasoning = optional_string(delta, "reasoning_content", invalid);
          reasoning && !append_bounded(reasoning_, *reasoning, limits_.max_reasoning_bytes_)) {
        failure_ = decode_error{.code_             = decode_error_code::response_too_large,
                                .message_          = "Reasoning summary exceeded its byte limit",
                                .provider_failure_ = std::nullopt};
        return false;
      }
      simdjson::dom::element calls;
      const auto             calls_status = delta["tool_calls"].get(calls);
      if (calls_status != simdjson::NO_SUCH_FIELD) {
        if (calls_status || (!calls.is_null() && !calls.is_array())) {
          return false;
        }
        if (calls.is_array()) {
          for (const auto call : simdjson::dom::array(calls)) {
            if (!call.is_object() || !process_tool_call(call)) {
              return false;
            }
          }
        }
      }
      if (invalid) {
        return false;
      }
    }

    bool invalid{};
    if (auto reason = optional_string(choice, "finish_reason", invalid); reason) {
      std::optional<finish_reason> normalized;
      if (*reason == "stop") {
        normalized = finish_reason::stop;
      } else if (*reason == "tool_calls" || *reason == "function_call") {
        normalized = finish_reason::tool_calls;
      } else if (*reason == "length") {
        normalized = finish_reason::length;
      } else if (*reason == "content_filter") {
        normalized = finish_reason::safety_refusal;
      } else {
        return false;
      }
      if (finish_reason_ && finish_reason_ != normalized) {
        return false;
      }
      finish_reason_ = normalized;
    }
    return !invalid;
  }
};

decoder::decoder(decode_limits limits) {
  if (limits.max_content_bytes_ == 0U || limits.max_reasoning_bytes_ == 0U || limits.max_tool_argument_bytes_ == 0U ||
      limits.max_tool_calls_ == 0U) {
    throw std::invalid_argument("OpenAI chat decoder limits must be positive");
  }
  _state          = std::make_unique<state>();
  _state->limits_ = limits;
}

decoder::~decoder()                                           = default;
decoder::decoder(decoder&& other) noexcept                    = default;
auto decoder::operator=(decoder&& other) noexcept -> decoder& = default;

auto decoder::push(const http::sse::event& value) -> std::expected<void, decode_error> {
  if (_state->failure_) {
    return std::unexpected(*_state->failure_);
  }
  if (_state->finalized_ || _state->done_) {
    return _state->fail(decode_error_code::invalid_shape, "Chat stream contained data after its terminal marker");
  }
  if (value.data_ == "[DONE]") {
    _state->done_ = true;
    return {};
  }

  simdjson::dom::parser  parser;
  simdjson::dom::element document;
  if (parser.parse(value.data_).get(document)) {
    return _state->fail(decode_error_code::malformed_json, "Chat stream event was not valid JSON");
  }
  if (!document.is_object()) {
    return _state->fail(decode_error_code::invalid_shape, "Chat stream event must be a JSON object");
  }

  simdjson::dom::element provider_error;
  bool                   invalid{};
  const auto             type = optional_string(document, "type", invalid);
  if (!document["error"].get(provider_error) || (type && *type == "error")) {
    auto failure = classify_provider_error(200L, {}, value.data_);
    return _state->fail(decode_error_code::provider_failure, "Provider reported an in-stream failure", std::move(failure));
  }
  if (invalid) {
    return _state->fail(decode_error_code::invalid_shape, "Chat stream event type must be a string");
  }

  if (!_state->set_identity(_state->request_id_, optional_string(document, "id", invalid)) ||
      !_state->set_identity(_state->model_, optional_string(document, "model", invalid)) || invalid) {
    return _state->fail(decode_error_code::invalid_shape, "Chat stream identity changed or had an invalid type");
  }
  if (!_state->process_usage(document)) {
    return _state->fail(decode_error_code::invalid_shape, "Chat stream usage had an invalid shape");
  }

  simdjson::dom::element choices_value;
  if (document["choices"].get(choices_value) || !choices_value.is_array()) {
    return _state->fail(decode_error_code::invalid_shape, "Chat stream event requires a choices array");
  }
  std::size_t choice_count{};
  for (const auto choice : simdjson::dom::array(choices_value)) {
    ++choice_count;
    if (choice_count > 1U || !choice.is_object() || !_state->process_choice(choice)) {
      if (_state->failure_) {
        return std::unexpected(*_state->failure_);
      }
      return _state->fail(decode_error_code::invalid_shape, "Chat stream choice violated the endpoint contract");
    }
  }
  return {};
}

auto decoder::finish() -> std::expected<response, decode_error> {
  if (_state->failure_) {
    return std::unexpected(*_state->failure_);
  }
  if (_state->finalized_) {
    return _state->fail(decode_error_code::invalid_shape, "Chat stream decoder was finalized more than once");
  }
  _state->finalized_ = true;
  if (!_state->done_ || !_state->finish_reason_) {
    return _state->fail(decode_error_code::incomplete_stream, "Chat stream ended without a terminal reason and marker");
  }
  if (*_state->finish_reason_ == finish_reason::tool_calls && _state->tools_.empty()) {
    return _state->fail(decode_error_code::invalid_shape, "Tool-call finish reason contained no tool calls");
  }
  if (*_state->finish_reason_ != finish_reason::tool_calls && !_state->tools_.empty()) {
    return _state->fail(decode_error_code::invalid_shape, "Chat stream contained tool calls with a non-tool finish reason");
  }

  std::vector<tool_call> tools;
  tools.reserve(_state->tools_.size());
  for (auto& [index, tool] : _state->tools_) {
    if (tool.id_.empty() || tool.name_.empty() || tool.arguments_.empty()) {
      return _state->fail(decode_error_code::invalid_shape, "Chat stream contained an incomplete tool call");
    }
    simdjson::dom::parser  parser;
    simdjson::dom::element arguments;
    if (parser.parse(tool.arguments_).get(arguments) || !arguments.is_object()) {
      return _state->fail(decode_error_code::invalid_shape, "Tool-call arguments must be a complete JSON object");
    }
    tools.push_back(tool_call{
        .index_          = index,
        .id_             = std::move(tool.id_),
        .name_           = std::move(tool.name_),
        .arguments_json_ = std::move(tool.arguments_),
    });
  }

  return response{
      .provider_request_id_ = std::move(_state->request_id_),
      .model_               = std::move(_state->model_),
      .content_             = std::move(_state->content_),
      .reasoning_summary_   = std::move(_state->reasoning_),
      .tool_calls_          = std::move(tools),
      .finish_reason_       = *_state->finish_reason_,
      .usage_               = _state->usage_,
  };
}

} // namespace centurion::model::openai_chat
