/**
 * @file
 * @brief Implements durable model turns with bounded workspace tool continuations.
 *
 * The loop validates frozen adapter and tool snapshots, dispatches model requests, admits ordered tool calls, executes
 * authorized reads, persists terminal evidence, and reconstructs provider-neutral continuation after restart.
 * @see centurion.daemon.model:tool_protocol
 * @see centurion.daemon.workspace_read
 */
module centurion.daemon.model;

import centurion.daemon.workspace_read;
import centurion.model.openai_chat;
import centurion.store;
import etc.json;
import std;

namespace centurion::daemon {
namespace {

auto valid_limits(const store::workspace_read_tool_limits& limits, const store::workspace_read_tool_limits& ceiling) -> bool {
  return limits.maximum_path_bytes_ > 0U && limits.maximum_path_bytes_ <= ceiling.maximum_path_bytes_ &&
         limits.maximum_read_bytes_ > 0U && limits.maximum_read_bytes_ <= ceiling.maximum_read_bytes_ &&
         limits.maximum_result_bytes_ > 0U && limits.maximum_result_bytes_ <= ceiling.maximum_result_bytes_ &&
         limits.maximum_sequential_calls_per_turn_ > 0U &&
         limits.maximum_sequential_calls_per_turn_ <= ceiling.maximum_sequential_calls_per_turn_ &&
         limits.maximum_continuations_per_turn_ > 0U &&
         limits.maximum_continuations_per_turn_ <= ceiling.maximum_continuations_per_turn_ &&
         limits.read_deadline_ > std::chrono::milliseconds::zero() && limits.read_deadline_ <= ceiling.read_deadline_ &&
         limits.blocking_queue_admission_ > std::chrono::milliseconds::zero() &&
         limits.blocking_queue_admission_ <= ceiling.blocking_queue_admission_;
}

auto valid_definition(const store::tool_definition& definition) -> bool {
  const auto compiled = store::compiled_tool_definition(definition.id_, definition.created_at_);
  return compiled && definition.name_ == compiled->name_ && definition.version_ == compiled->version_ &&
         definition.effect_class_ == compiled->effect_class_ && definition.capability_ == compiled->capability_ &&
         definition.arguments_schema_json_ == compiled->arguments_schema_json_ &&
         definition.result_schema_json_ == compiled->result_schema_json_ &&
         definition.implementation_version_ == compiled->implementation_version_ &&
         definition.definition_sha256_ == compiled->definition_sha256_ && definition.limits_ == compiled->limits_;
}

// The surface is the snapshot's ordered entries resolved to compiled definitions, so index
// `i` here is the definition frozen at ordinal `i + 1`. Everything downstream matches a call
// to an element of this span by identity or name and validates under that element alone.
auto valid_snapshot(const store::agent_tool_snapshot& snapshot, std::span<const store::tool_definition> surface) -> bool {
  if (snapshot.entries_.size() != surface.size())
    return false;
  if (snapshot.entries_.empty())
    return !snapshot.authority_.has_value();
  if (!snapshot.authority_.has_value())
    return false;
  for (std::size_t index = 0; index < surface.size(); ++index) {
    const auto& definition = surface[index];
    const auto& entry      = snapshot.entries_[index];
    const auto  repeated   = std::ranges::any_of(surface.first(index), [&](const store::tool_definition& earlier) {
      return earlier.id_ == definition.id_ || earlier.name_ == definition.name_;
    });
    if (repeated || !valid_definition(definition) || !valid_limits(snapshot.limits_, definition.limits_) ||
        entry.ordinal_ != index + 1U || entry.tool_definition_id_ != definition.id_ ||
        entry.definition_sha256_ != definition.definition_sha256_)
      return false;
  }
  return true;
}

// A name is only a lookup key here; the identity it resolves to is what authorizes. Names are
// proven unique across the surface by `valid_snapshot`, so this cannot be ambiguous.
auto surface_entry(std::span<const store::tool_definition> surface, std::string_view tool_name)
    -> const store::tool_definition* {
  const auto found = std::ranges::find(surface, tool_name, &store::tool_definition::name_);
  return found == surface.end() ? nullptr : std::addressof(*found);
}

auto surface_entry_by_id(std::span<const store::tool_definition> surface, std::string_view definition_id)
    -> const store::tool_definition* {
  const auto found = std::ranges::find(surface, definition_id, &store::tool_definition::id_);
  return found == surface.end() ? nullptr : std::addressof(*found);
}

/** @brief One admitted call's canonical arguments, with the typed form only the read tool has. */
struct parsed_tool_arguments {
  std::optional<store::workspace_read_arguments> read_;      /**< Typed read arguments, empty for other capabilities. */
  std::string                                    canonical_; /**< Canonical bounded arguments for durable admission. */
};

// Per-definition, derived from the shared snapshot-wide ceilings rather than read off one of
// them. A read's whole body is a path plus two small integers; a write's body also carries
// the file content, whose *decoded* size is bounded by `maximum_read_bytes_` below, so the
// raw-body allowance here must leave room for JSON's worst-case six-byte `\u00xx` escape per
// content byte. Sharing `maximum_path_bytes_ + 128` across both — the read tool's bound — is
// exactly the mistake a snapshot-wide limit set invites.
auto maximum_arguments_bytes(const store::tool_definition& definition, const store::workspace_read_tool_limits& limits)
    -> std::uint64_t {
  if (definition.id_ == store::workspace_write_file_definition_id)
    return limits.maximum_path_bytes_ + (6U * limits.maximum_read_bytes_) + 256U;
  return limits.maximum_path_bytes_ + 128U;
}

auto parse_read_arguments(std::string_view value, const store::workspace_read_tool_limits& limits)
    -> std::expected<std::pair<store::workspace_read_arguments, std::string>, model_tool_protocol_error> {
  if (value.empty())
    return std::unexpected(model_tool_protocol_error::invalid_arguments);
  auto doc_result = etc::json::document::parse(value);
  if (!doc_result)
    return std::unexpected(model_tool_protocol_error::invalid_arguments);
  auto obj_result = doc_result->root().get_object();
  if (!obj_result)
    return std::unexpected(model_tool_protocol_error::invalid_arguments);
  std::optional<std::string>   path;
  std::uint64_t                offset{};
  std::optional<std::uint64_t> length;
  bool                         saw_offset{};
  bool                         saw_length{};
  for (const auto member : *obj_result) {
    const std::string_view key = member.key_;
    if (key == "path") {
      auto parsed = member.value_.get<std::string_view>();
      if (path || !parsed)
        return std::unexpected(model_tool_protocol_error::invalid_arguments);
      path = std::string(*parsed);
    } else if (key == "offset") {
      auto parsed = member.value_.get<std::uint64_t>();
      if (saw_offset || !parsed)
        return std::unexpected(model_tool_protocol_error::invalid_arguments);
      offset     = *parsed;
      saw_offset = true;
    } else if (key == "length") {
      auto parsed = member.value_.get<std::uint64_t>();
      if (saw_length || !parsed)
        return std::unexpected(model_tool_protocol_error::invalid_arguments);
      saw_length = true;
      length     = *parsed;
    } else {
      return std::unexpected(model_tool_protocol_error::invalid_arguments);
    }
  }
  if (!path)
    return std::unexpected(model_tool_protocol_error::invalid_arguments);
  auto normalized = normalize_workspace_read_request(
      workspace_read_request{.path_ = std::move(*path), .offset_ = offset, .length_ = length}, limits);
  if (!normalized)
    return std::unexpected(model_tool_protocol_error::invalid_arguments);
  // The writer's sticky error is unreachable for this fixed-shape body; the
  // same holds for every converted body in this file.
  etc::json::writer out;
  out.begin_object();
  if (normalized->length_) {
    out.key("length").value(*normalized->length_);
  }
  out.key("offset").value(normalized->offset_);
  out.key("path").value(normalized->normalized_path_);
  out.end_object();
  const auto canonical = out.finish().value_or(std::string{});
  return std::pair{std::move(*normalized), canonical};
}

auto hexadecimal_digest(std::string_view value) -> bool {
  return value.size() == 64U && std::ranges::all_of(value, [](char character) {
           return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
         });
}

// The ADR-0040 mutation argument surface. All four members are required, so a body that omits
// one is refused rather than defaulted, and the preimage/operation pairing is admitted here
// rather than left to the executor: `create` asserts absence and must carry a null preimage,
// `replace` asserts content and must carry one. Path normalization is the workspace reader's,
// so a mutation cannot reach a path a read could not.
auto parse_write_arguments(std::string_view value, const store::workspace_read_tool_limits& limits)
    -> std::expected<std::string, model_tool_protocol_error> {
  if (value.empty())
    return std::unexpected(model_tool_protocol_error::invalid_arguments);
  auto doc_result = etc::json::document::parse(value);
  if (!doc_result)
    return std::unexpected(model_tool_protocol_error::invalid_arguments);
  auto obj_result = doc_result->root().get_object();
  if (!obj_result)
    return std::unexpected(model_tool_protocol_error::invalid_arguments);
  std::optional<std::string> path;
  std::optional<std::string> operation;
  std::optional<std::string> content;
  std::optional<std::string> expected;
  bool                       saw_expected{};
  for (const auto member : *obj_result) {
    const std::string_view key = member.key_;
    if (key == "path" || key == "operation" || key == "content") {
      auto  parsed = member.value_.get<std::string_view>();
      auto& slot   = key == "path" ? path : key == "operation" ? operation : content;
      if (slot || !parsed)
        return std::unexpected(model_tool_protocol_error::invalid_arguments);
      slot = std::string(*parsed);
    } else if (key == "expected_sha256") {
      if (saw_expected)
        return std::unexpected(model_tool_protocol_error::invalid_arguments);
      saw_expected = true;
      if (member.value_.type() != etc::json::value_type::null) {
        auto parsed = member.value_.get<std::string_view>();
        if (!parsed || !hexadecimal_digest(*parsed))
          return std::unexpected(model_tool_protocol_error::invalid_arguments);
        expected = std::string(*parsed);
      }
    } else {
      return std::unexpected(model_tool_protocol_error::invalid_arguments);
    }
  }
  if (!path || !operation || !content || !saw_expected)
    return std::unexpected(model_tool_protocol_error::invalid_arguments);
  if ((*operation == "create") != !expected.has_value() || (*operation != "create" && *operation != "replace"))
    return std::unexpected(model_tool_protocol_error::invalid_arguments);
  if (content->size() > limits.maximum_read_bytes_)
    return std::unexpected(model_tool_protocol_error::invalid_arguments);
  auto normalized =
      normalize_workspace_read_request(workspace_read_request{.path_ = std::move(*path), .offset_ = 0U, .length_ = {}}, limits);
  if (!normalized)
    return std::unexpected(model_tool_protocol_error::invalid_arguments);
  etc::json::writer out;
  out.begin_object();
  out.key("content").value(*content);
  if (expected)
    out.key("expected_sha256").value(*expected);
  else
    out.key("expected_sha256").null();
  out.key("operation").value(*operation);
  out.key("path").value(normalized->normalized_path_);
  out.end_object();
  return out.finish().value_or(std::string{});
}

// The one place a call's arguments are interpreted, and it interprets them under the exact
// definition the call was matched to. There is no fall-through: a definition with no compiled
// codec is refused, so a future compiled tool cannot silently borrow the read tool's parser.
auto parse_arguments(std::string_view value, const store::tool_definition& definition,
                     const store::workspace_read_tool_limits& limits)
    -> std::expected<parsed_tool_arguments, model_tool_protocol_error> {
  if (value.size() > maximum_arguments_bytes(definition, limits))
    return std::unexpected(model_tool_protocol_error::invalid_arguments);
  if (definition.id_ == store::workspace_read_file_definition_id) {
    auto parsed = parse_read_arguments(value, limits);
    if (!parsed)
      return std::unexpected(parsed.error());
    return parsed_tool_arguments{.read_ = std::move(parsed->first), .canonical_ = std::move(parsed->second)};
  }
  if (definition.id_ == store::workspace_write_file_definition_id) {
    auto parsed = parse_write_arguments(value, limits);
    if (!parsed)
      return std::unexpected(parsed.error());
    return parsed_tool_arguments{.read_ = std::nullopt, .canonical_ = std::move(*parsed)};
  }
  return std::unexpected(model_tool_protocol_error::invalid_arguments);
}

auto valid_json(std::string_view value, std::uint64_t maximum_bytes) -> bool {
  if (value.empty() || value.size() > maximum_bytes)
    return false;
  return etc::json::document::parse(value).has_value();
}

auto append_context(std::string& messages, std::string_view context_json, bool& first) -> bool {
  auto doc_result = etc::json::document::parse(context_json);
  if (!doc_result)
    return false;
  auto arr_result = doc_result->root().get_array();
  if (!arr_result)
    return false;
  for (const auto item : *arr_result) {
    auto role_val = item.at_pointer("/role");
    if (!role_val)
      return false;
    auto role_sv = role_val->get<std::string_view>();
    if (!role_sv || (*role_sv != "user" && *role_sv != "assistant"))
      return false;
    auto text_val = item.at_pointer("/content/text");
    if (!text_val)
      return false;
    auto text_sv = text_val->get<std::string_view>();
    if (!text_sv)
      return false;
    if (!first)
      messages.push_back(',');
    first = false;
    etc::json::writer frag;
    frag.begin_object();
    frag.key("content").value(*text_sv);
    frag.key("role").value(*role_sv);
    frag.end_object();
    messages += frag.finish().value_or(std::string{});
  }
  return true;
}

auto append_continuation(std::string& messages, std::span<const model_tool_continuation_message> continuation,
                         const store::agent_tool_snapshot& snapshot, std::span<const store::tool_definition> surface,
                         bool& first) -> bool {
  if (continuation.empty())
    return true;
  if (snapshot.entries_.empty() || continuation.size() % 2U != 0U)
    return false;
  std::size_t index{};
  std::size_t batch_count{};
  while (index < continuation.size()) {
    const auto  batch             = continuation[index].batch_ordinal_;
    const auto  begin             = index;
    std::size_t expected_position = 1U;
    do {
      const auto& assistant = continuation[index];
      const auto& result    = continuation[index + 1U];
      // Replayed history is re-validated against the frozen surface exactly as a fresh call
      // is: the name must resolve to an entry, and the recorded arguments must re-canonicalize
      // identically under that entry's codec.
      const auto*                                                     definition = surface_entry(surface, assistant.tool_name_);
      std::expected<parsed_tool_arguments, model_tool_protocol_error> arguments =
          std::unexpected(model_tool_protocol_error::unknown_tool);
      if (definition != nullptr)
        arguments = parse_arguments(assistant.canonical_payload_json_, *definition, snapshot.limits_);
      if (assistant.role_ != model_tool_continuation_message::role::assistant_tool_call ||
          result.role_ != model_tool_continuation_message::role::tool_result || assistant.call_id_.empty() ||
          assistant.call_id_ != result.call_id_ || assistant.tool_name_ != result.tool_name_ ||
          assistant.batch_ordinal_ != result.batch_ordinal_ || assistant.batch_position_ != result.batch_position_ ||
          (batch && assistant.batch_position_ != expected_position) ||
          (!batch && assistant.batch_position_.has_value()) || !arguments ||
          arguments->canonical_ != assistant.canonical_payload_json_ ||
          !valid_json(result.canonical_payload_json_, snapshot.limits_.maximum_result_bytes_))
        return false;
      ++expected_position;
      index += 2U;
    } while (batch && index < continuation.size() && continuation[index].batch_ordinal_ == batch);
    if (++batch_count > snapshot.limits_.maximum_continuations_per_turn_)
      return false;
    if (!first)
      messages.push_back(',');
    first = false;
    // Epic batch shape (one assistant message carrying every tool call in the
    // batch, then a tool-result message per call) ported onto main's etc.json
    // writer surface. `.value()` string-encodes each already-canonical payload,
    // matching the prior json_string() output byte-for-byte.
    etc::json::writer asst;
    asst.begin_object();
    asst.key("content").null();
    asst.key("role").value("assistant");
    asst.key("tool_calls").begin_array();
    for (auto call_index = begin; call_index < index; call_index += 2U) {
      const auto& assistant = continuation[call_index];
      asst.begin_object();
      asst.key("function").begin_object();
      asst.key("arguments").value(assistant.canonical_payload_json_);
      asst.key("name").value(assistant.tool_name_);
      asst.end_object();
      asst.key("id").value(assistant.call_id_);
      asst.key("type").value("function");
      asst.end_object();
    }
    asst.end_array();
    asst.end_object();
    messages += asst.finish().value_or(std::string{});
    for (auto call_index = begin; call_index < index; call_index += 2U) {
      const auto& result = continuation[call_index + 1U];
      messages.push_back(',');
      etc::json::writer res;
      res.begin_object();
      res.key("content").value(result.canonical_payload_json_);
      res.key("role").value("tool");
      res.key("tool_call_id").value(result.call_id_);
      res.end_object();
      messages += res.finish().value_or(std::string{});
    }
  }
  return true;
}

auto render_request(std::string_view model_name, std::string_view context_json, const store::agent_tool_snapshot* snapshot,
                    std::span<const store::tool_definition> surface, std::span<const model_tool_continuation_message> continuation)
    -> std::expected<std::string, model_tool_protocol_error> {
  if (model_name.empty())
    return std::unexpected(model_tool_protocol_error::invalid_context);
  if (snapshot == nullptr ? !surface.empty() : !valid_snapshot(*snapshot, surface))
    return std::unexpected(model_tool_protocol_error::invalid_snapshot);
  std::string messages{"["};
  bool        first = true;
  if (!append_context(messages, context_json, first))
    return std::unexpected(model_tool_protocol_error::invalid_context);
  if (snapshot && !append_continuation(messages, continuation, *snapshot, surface, first))
    return std::unexpected(model_tool_protocol_error::invalid_continuation);
  if (!snapshot && !continuation.empty())
    return std::unexpected(model_tool_protocol_error::invalid_continuation);
  messages.push_back(']');
  std::string tools{"[]"};
  if (snapshot && !snapshot->entries_.empty()) {
    // One advertised tool per frozen entry, in snapshot ordinal order — that order is what
    // `ordinal_` means and the only thing it decides. Each tool's parameters are a stored
    // JSON Schema document; splice each in as a fragment rather than re-serializing it.
    etc::json::writer tools_out;
    tools_out.begin_array();
    for (const auto& definition : surface) {
      tools_out.begin_object();
      tools_out.key("function").begin_object();
      tools_out.key("name").value(definition.name_);
      tools_out.key("parameters").raw_fragment(definition.arguments_schema_json_);
      tools_out.end_object();
      tools_out.key("type").value("function");
      tools_out.end_object();
    }
    tools_out.end_array();
    tools = tools_out.finish().value_or(std::string{});
  }
  // `messages` and `tools` are already-serialized arrays; the writer splices
  // them verbatim, so this whole request is one owned document.
  etc::json::writer out;
  out.begin_object();
  out.key("messages").raw_fragment(messages);
  out.key("model").value(model_name);
  out.key("stream").value(true);
  out.key("stream_options").begin_object().key("include_usage").value(true).end_object();
  out.key("tools").raw_fragment(tools);
  out.end_object();
  return out.finish().value_or(std::string{});
}

} // namespace

auto model_tool_protocol_error_name(model_tool_protocol_error value) noexcept -> std::string_view {
  switch (value) {
  case model_tool_protocol_error::invalid_context:
    return "invalid_context";
  case model_tool_protocol_error::invalid_snapshot:
    return "invalid_snapshot";
  case model_tool_protocol_error::unauthorized_tool_call:
    return "unauthorized_tool_call";
  case model_tool_protocol_error::unknown_tool:
    return "unknown_tool";
  case model_tool_protocol_error::multiple_tool_calls:
    return "multiple_tool_calls";
  case model_tool_protocol_error::excess_tool_calls:
    return "excess_tool_calls";
  case model_tool_protocol_error::duplicate_tool_call:
    return "duplicate_tool_call";
  case model_tool_protocol_error::mixed_terminal_output:
    return "mixed_terminal_output";
  case model_tool_protocol_error::invalid_arguments:
    return "invalid_arguments";
  case model_tool_protocol_error::invalid_continuation:
    return "invalid_continuation";
  }
  std::unreachable();
}

auto render_openai_chat_request(std::string_view model_name, std::string_view context_json)
    -> std::expected<std::string, model_tool_protocol_error> {
  return render_request(model_name, context_json, nullptr, {}, {});
}

auto render_openai_chat_request(std::string_view model_name, std::string_view context_json,
                                const store::agent_tool_snapshot&               snapshot,
                                std::span<const store::tool_definition>         surface,
                                std::span<const model_tool_continuation_message> continuation)
    -> std::expected<std::string, model_tool_protocol_error> {
  return render_request(model_name, context_json, &snapshot, surface, continuation);
}

auto render_openai_chat_handoff_request(std::string_view model_name, std::string_view checkpoint_json,
                                        const store::agent_tool_snapshot&               snapshot,
                                        std::span<const store::tool_definition>         surface,
                                        std::span<const model_tool_continuation_message> continuation)
    -> std::expected<std::string, model_tool_protocol_error> {
  if (checkpoint_json.empty() || checkpoint_json.size() > 1024U * 1024U)
    return std::unexpected(model_tool_protocol_error::invalid_continuation);
  auto document = etc::json::document::parse(checkpoint_json);
  if (!document || !document->root().get_object())
    return std::unexpected(model_tool_protocol_error::invalid_continuation);
  auto record_version_v = document->at_pointer("/record_version");
  auto payload_v        = document->at_pointer("/context/payload");
  auto tool_calls_v     = document->at_pointer("/tool_calls");
  if (!record_version_v || !payload_v || !tool_calls_v)
    return std::unexpected(model_tool_protocol_error::invalid_continuation);
  auto record_version = record_version_v->get<std::uint64_t>();
  auto payload_array  = payload_v->get_array();
  auto tool_calls     = tool_calls_v->get_array();
  if (!record_version || *record_version != 2U || !payload_array || !tool_calls ||
      tool_calls->size() * 2U != continuation.size())
    return std::unexpected(model_tool_protocol_error::invalid_continuation);

  std::size_t index{};
  for (const auto call : *tool_calls) {
    if (!call.get_object() || index + 1U >= continuation.size())
      return std::unexpected(model_tool_protocol_error::invalid_continuation);
    auto id_v        = call.at_pointer("/id");
    auto name_v      = call.at_pointer("/name");
    auto batch_v     = call.at_pointer("/batch");
    auto position_v  = call.at_pointer("/position");
    auto arguments_v = call.at_pointer("/arguments");
    auto terminal_v  = call.at_pointer("/terminal");
    if (!id_v || !name_v || !batch_v || !position_v || !arguments_v || !terminal_v)
      return std::unexpected(model_tool_protocol_error::invalid_continuation);
    auto id        = id_v->get<std::string_view>();
    auto name      = name_v->get<std::string_view>();
    auto batch     = batch_v->get<std::uint64_t>();
    auto position  = position_v->get<std::uint64_t>();
    if (!id || !name || !batch || !position || !arguments_v->get_object() || !terminal_v->get_object())
      return std::unexpected(model_tool_protocol_error::invalid_continuation);
    auto arguments = etc::json::minify(*arguments_v);
    auto terminal  = etc::json::minify(*terminal_v);
    if (!arguments || !terminal)
      return std::unexpected(model_tool_protocol_error::invalid_continuation);
    const auto& accepted = continuation[index];
    const auto& result   = continuation[index + 1U];
    if (accepted.role_ != model_tool_continuation_message::role::assistant_tool_call ||
        result.role_ != model_tool_continuation_message::role::tool_result || accepted.call_id_ != *id ||
        result.call_id_ != *id || accepted.tool_name_ != *name || result.tool_name_ != *name ||
        accepted.batch_ordinal_ != *batch || result.batch_ordinal_ != *batch || accepted.batch_position_ != *position ||
        result.batch_position_ != *position || accepted.canonical_payload_json_ != *arguments ||
        result.canonical_payload_json_ != *terminal)
      return std::unexpected(model_tool_protocol_error::invalid_continuation);
    index += 2U;
  }
  auto payload_json = etc::json::minify(*payload_v);
  if (!payload_json)
    return std::unexpected(model_tool_protocol_error::invalid_continuation);
  return render_request(model_name, *payload_json, &snapshot, surface, continuation);
}

auto normalize_openai_model_response(const model::openai_chat::response& response, const store::agent_tool_snapshot& snapshot,
                                     std::span<const store::tool_definition> surface)
    -> std::expected<normalized_model_response, model_tool_protocol_error> {
  if (!valid_snapshot(snapshot, surface))
    return std::unexpected(model_tool_protocol_error::invalid_snapshot);
  normalized_model_response result{
      .provider_request_id_ = response.provider_request_id_,
      .model_               = response.model_,
      .content_             = response.content_,
      .finish_reason_       = response.finish_reason_,
      .usage_               = response.usage_,
      .tool_calls_          = {},
  };
  if (response.tool_calls_.empty()) {
    if (response.finish_reason_ == model::openai_chat::finish_reason::tool_calls)
      return std::unexpected(model_tool_protocol_error::mixed_terminal_output);
    return result;
  }
  if (response.finish_reason_ != model::openai_chat::finish_reason::tool_calls)
    return std::unexpected(model_tool_protocol_error::mixed_terminal_output);
  if (snapshot.entries_.empty())
    return std::unexpected(model_tool_protocol_error::unauthorized_tool_call);
  if (response.tool_calls_.size() > snapshot.limits_.maximum_sequential_calls_per_turn_)
    return std::unexpected(model_tool_protocol_error::excess_tool_calls);
  if (!response.content_.empty())
    return std::unexpected(model_tool_protocol_error::mixed_terminal_output);
  std::unordered_set<std::string_view> call_keys;
  result.tool_calls_.reserve(response.tool_calls_.size());
  for (std::size_t index = 0; index < response.tool_calls_.size(); ++index) {
    const auto& call = response.tool_calls_[index];
    if (call.index_ != index)
      return std::unexpected(model_tool_protocol_error::multiple_tool_calls);
    if (call.id_.empty())
      return std::unexpected(model_tool_protocol_error::invalid_arguments);
    if (!call_keys.emplace(call.id_).second)
      return std::unexpected(model_tool_protocol_error::duplicate_tool_call);
    // Match the call to the frozen entry whose definition carries the name it used, then
    // validate it under that entry alone. A name outside the frozen surface is the ADR-0039
    // authority violation and terminates the turn; it is never repaired by falling back to
    // some other entry's schema.
    const auto* definition = surface_entry(surface, call.name_);
    if (definition == nullptr)
      return std::unexpected(model_tool_protocol_error::unknown_tool);
    auto arguments = parse_arguments(call.arguments_json_, *definition, snapshot.limits_);
    if (!arguments)
      return std::unexpected(arguments.error());
    result.tool_calls_.push_back(accepted_model_tool_call{
        .provider_call_id_         = call.id_,
        .tool_definition_id_       = definition->id_,
        .tool_name_                = call.name_,
        .arguments_                = std::move(arguments->read_),
        .canonical_arguments_json_ = std::move(arguments->canonical_),
    });
  }
  return result;
}

auto model_tool_continuation(const store::agent_tool_snapshot& snapshot, std::span<const store::tool_definition> surface,
                             const store::tool_call& call)
    -> std::expected<std::array<model_tool_continuation_message, 2>, model_tool_protocol_error> {
  if (!valid_snapshot(snapshot, surface) || !snapshot.authority_)
    return std::unexpected(model_tool_protocol_error::invalid_continuation);
  // The match is a lookup on the identity the call itself names, so the entry validated
  // against is always the entry the call claims. A call naming a definition the snapshot
  // never froze finds nothing and is refused; it is never silently checked against whatever
  // happens to sit at ordinal one.
  const auto* definition = surface_entry_by_id(surface, call.tool_definition_id_);
  if (definition == nullptr)
    return std::unexpected(model_tool_protocol_error::invalid_continuation);
  const auto& entry = snapshot.entries_[static_cast<std::size_t>(definition - surface.data())];
  if (entry.tool_definition_id_ != call.tool_definition_id_ || entry.definition_sha256_ != definition->definition_sha256_ ||
      call.tool_snapshot_id_ != snapshot.id_ || call.tool_name_ != definition->name_ ||
      call.workspace_id_ != snapshot.authority_->workspace_id_ ||
      call.workspace_revision_ != snapshot.authority_->workspace_revision_ ||
      call.workspace_grant_id_ != snapshot.authority_->workspace_grant_id_ ||
      call.grant_revision_ != snapshot.authority_->grant_revision_)
    return std::unexpected(model_tool_protocol_error::invalid_continuation);
  auto arguments = parse_arguments(call.arguments_json_, *definition, snapshot.limits_);
  if (!arguments || arguments->canonical_ != call.arguments_json_)
    return std::unexpected(model_tool_protocol_error::invalid_continuation);
  const std::string* terminal{};
  if (call.status_ == store::tool_call_status::succeeded && call.result_json_ && !call.error_json_)
    terminal = std::addressof(*call.result_json_);
  else if (call.status_ == store::tool_call_status::failed && call.error_json_ && !call.result_json_)
    terminal = std::addressof(*call.error_json_);
  if (!terminal || !valid_json(*terminal, snapshot.limits_.maximum_result_bytes_))
    return std::unexpected(model_tool_protocol_error::invalid_continuation);
  const auto call_id = call.provider_call_id_.value_or(call.id_);
  if (call_id.empty())
    return std::unexpected(model_tool_protocol_error::invalid_continuation);
  return std::array{
      model_tool_continuation_message{.role_                   = model_tool_continuation_message::role::assistant_tool_call,
                                      .call_id_                = call_id,
                                      .tool_name_              = call.tool_name_,
                                      .canonical_payload_json_ = call.arguments_json_,
                                      .batch_ordinal_          = call.batch_ordinal_,
                                      .batch_position_         = call.batch_position_},
      model_tool_continuation_message{.role_                   = model_tool_continuation_message::role::tool_result,
                                      .call_id_                = call_id,
                                      .tool_name_              = call.tool_name_,
                                      .canonical_payload_json_ = *terminal,
                                      .batch_ordinal_          = call.batch_ordinal_,
                                      .batch_position_         = call.batch_position_},
  };
}

} // namespace centurion::daemon
