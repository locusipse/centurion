/**
 * @file
 * @brief Implements the bounded OpenAI-compatible chat completion codec.
 *
 * The codec serializes provider-neutral requests and incrementally decodes JSON or SSE responses, including ordered
 * tool calls and usage, into the contracts consumed by daemon model adapters.
 * @see centurion.model.openai_chat
 * @see centurion.http.sse
 */
module centurion.model.openai_chat;

import etc.json;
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

auto optional_string(etc::json::value parent, std::string_view key, bool& invalid) -> std::optional<std::string_view> {
  auto elem_result = parent.at_key(key);
  if (!elem_result) {
    if (elem_result.error().code() == etc::json::error_code::not_found) {
      return std::nullopt;
    }
    invalid = true;
    return std::nullopt;
  }
  if (elem_result->type() == etc::json::value_type::null) {
    return std::nullopt;
  }
  auto value_result = elem_result->get<std::string_view>();
  if (!value_result) {
    invalid = true;
    return std::nullopt;
  }
  return *value_result;
}

auto optional_uint(etc::json::value parent, std::string_view key, bool& invalid) -> std::optional<std::uint64_t> {
  auto elem_result = parent.at_key(key);
  if (!elem_result) {
    if (elem_result.error().code() == etc::json::error_code::not_found) {
      return std::nullopt;
    }
    invalid = true;
    return std::nullopt;
  }
  if (elem_result->type() == etc::json::value_type::null) {
    return std::nullopt;
  }
  auto value_result = elem_result->get<std::uint64_t>();
  if (!value_result) {
    invalid = true;
    return std::nullopt;
  }
  return *value_result;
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

  auto process_usage(etc::json::value doc) -> bool {
    auto usage_result = doc.at_pointer("/usage");
    if (!usage_result) {
      if (usage_result.error().code() == etc::json::error_code::not_found) {
        return true;
      }
      return false;
    }
    if (usage_result->type() == etc::json::value_type::null) {
      return true;
    }
    if (!usage_result->get_object()) {
      return false;
    }
    auto value = *usage_result;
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
    auto det1 = value.at_pointer("/prompt_tokens_details");
    if (det1 && det1->get_object()) {
      if (auto parsed = optional_uint(*det1, "cached_tokens", invalid)) {
        usage_.cached_tokens_ = parsed;
      }
    } else {
      auto det2 = value.at_pointer("/input_tokens_details");
      if (det2 && det2->get_object()) {
        if (auto parsed = optional_uint(*det2, "cached_tokens", invalid)) {
          usage_.cached_tokens_ = parsed;
        }
      }
    }
    return !invalid;
  }

  auto process_tool_call(etc::json::value value) -> bool {
    auto idx_ptr = value.at_pointer("/index");
    if (!idx_ptr) {
      return false;
    }
    auto idx_val = idx_ptr->get<std::uint64_t>();
    if (!idx_val || *idx_val > std::numeric_limits<std::size_t>::max()) {
      return false;
    }
    const auto index = static_cast<std::size_t>(*idx_val);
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
    auto fn_result    = value.at_pointer("/function");
    bool fn_not_found = !fn_result && fn_result.error().code() == etc::json::error_code::not_found;
    if (!fn_not_found) {
      if (!fn_result || !fn_result->get_object()) {
        return false;
      }
      auto function = *fn_result;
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

  auto process_choice(etc::json::value choice) -> bool {
    if (finish_reason_) {
      return false;
    }
    auto idx_ptr = choice.at_pointer("/index");
    if (!idx_ptr) {
      return false;
    }
    auto idx_val = idx_ptr->get<std::uint64_t>();
    if (!idx_val || *idx_val != 0U) {
      return false;
    }
    auto delta_result    = choice.at_pointer("/delta");
    bool delta_not_found = !delta_result && delta_result.error().code() == etc::json::error_code::not_found;
    if (!delta_not_found) {
      if (!delta_result || !delta_result->get_object()) {
        return false;
      }
      auto delta = *delta_result;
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
      auto calls_result    = delta.at_pointer("/tool_calls");
      bool calls_not_found = !calls_result && calls_result.error().code() == etc::json::error_code::not_found;
      if (!calls_not_found) {
        if (!calls_result) {
          return false;
        }
        auto calls_type = calls_result->type();
        if (calls_type != etc::json::value_type::null && calls_type != etc::json::value_type::array) {
          return false;
        }
        if (calls_type == etc::json::value_type::array) {
          auto calls_arr = calls_result->get_array();
          if (!calls_arr) {
            return false;
          }
          for (auto call : *calls_arr) {
            if (!call.get_object() || !process_tool_call(call)) {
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

  auto doc_result = etc::json::document::parse(value.data_);
  if (!doc_result) {
    return _state->fail(decode_error_code::malformed_json, "Chat stream event was not valid JSON");
  }
  auto doc_root = doc_result->root();
  if (!doc_root.get_object()) {
    return _state->fail(decode_error_code::invalid_shape, "Chat stream event must be a JSON object");
  }

  bool       invalid{};
  const auto type         = optional_string(doc_root, "type", invalid);
  auto       error_field  = doc_root.at_pointer("/error");
  if (error_field.has_value() || (type && *type == "error")) {
    auto failure = classify_provider_error(200L, {}, value.data_);
    return _state->fail(decode_error_code::provider_failure, "Provider reported an in-stream failure", std::move(failure));
  }
  if (invalid) {
    return _state->fail(decode_error_code::invalid_shape, "Chat stream event type must be a string");
  }

  if (!_state->set_identity(_state->request_id_, optional_string(doc_root, "id", invalid)) ||
      !_state->set_identity(_state->model_, optional_string(doc_root, "model", invalid)) || invalid) {
    return _state->fail(decode_error_code::invalid_shape, "Chat stream identity changed or had an invalid type");
  }
  if (!_state->process_usage(doc_root)) {
    return _state->fail(decode_error_code::invalid_shape, "Chat stream usage had an invalid shape");
  }

  auto choices_result = doc_root.at_pointer("/choices");
  if (!choices_result) {
    return _state->fail(decode_error_code::invalid_shape, "Chat stream event requires a choices array");
  }
  auto choices_arr = choices_result->get_array();
  if (!choices_arr) {
    return _state->fail(decode_error_code::invalid_shape, "Chat stream event requires a choices array");
  }
  std::size_t choice_count{};
  for (auto choice : *choices_arr) {
    ++choice_count;
    if (choice_count > 1U || !choice.get_object() || !_state->process_choice(choice)) {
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
    auto args_doc = etc::json::document::parse(tool.arguments_);
    if (!args_doc || !args_doc->root().get_object()) {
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
