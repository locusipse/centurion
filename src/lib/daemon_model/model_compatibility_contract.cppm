/**
 * @file
 * @brief Defines and verifies model-adapter compatibility fixtures.
 *
 * Reviewed provider identities and capabilities are exercised against bounded request, stream, usage, tool-call, and
 * error fixtures before qualification can publish a route generation.
 * @see centurion.daemon.model:reviewed_manifest
 * @see centurion.daemon.model:adapter_profiles
 */
export module centurion.daemon.model:compatibility_contract;

import :tool_protocol;
import :reviewed_manifest;
import centurion.http.sse;
import centurion.model;
import centurion.model.openai_chat;
import centurion.store;
import std;

namespace centurion::daemon {

/** @brief Result observed while executing one credential-free compatibility dimension. */
export enum class compatibility_fixture_result {
  missing, /**< The corpus omitted an input or expected normalized outcome. */
  passed,  /**< Existing provider-neutral code produced the expected normalized outcome. */
  failed   /**< Existing provider-neutral code disagreed with the corpus expectation. */
};

/** @brief Classification of a provider-reported identity against one exact fixture contract. */
export enum class reported_identity_match {
  exact,           /**< The provider reported the exact requested identity. */
  immutable_alias, /**< The provider reported an explicitly enumerated immutable form. */
  mismatch         /**< The provider reported no accepted identity form. */
};

/** @brief One independent raw reported-identity input and its expected contract classification. */
export struct reported_identity_observation {
  std::string_view        reported_identity_; /**< Raw provider-reported identity. */
  reported_identity_match expected_match_;    /**< Independently reviewed expected classification. */
};

/** @brief Outcomes observed by executing all pre-M3 provider-neutral compatibility seams. */
export struct compatibility_fixture_evidence {
  compatibility_fixture_result request_encoding_;       /**< Canonical request-renderer outcome. */
  compatibility_fixture_result streaming_completion_;   /**< Fragmented terminal stream-normalizer outcome. */
  compatibility_fixture_result tool_calls_;             /**< Fragmented tool-call and canonicalization outcome. */
  compatibility_fixture_result structured_output_;      /**< Structured JSON content-preservation outcome. */
  compatibility_fixture_result limits_;                 /**< Manifest and decoder limit-enforcement outcome. */
  compatibility_fixture_result failure_classification_; /**< Provider-neutral failure-classifier outcome. */
  compatibility_fixture_result reported_identity_;      /**< Exact response-identity validation outcome. */
};

/** @brief Raw fixture inputs paired with independent expected provider-neutral outcomes. */
export struct compatibility_fixture_corpus {
  std::string_view                             request_context_json_;       /**< Provider-neutral request context input. */
  std::string_view                             completion_fragment_one_;    /**< First assistant-content fragment. */
  std::string_view                             completion_fragment_two_;    /**< Second assistant-content fragment. */
  std::string_view                             expected_content_;           /**< Expected normalized assistant content. */
  std::string_view                             structured_fragment_one_;    /**< First structured-output fragment. */
  std::string_view                             structured_fragment_two_;    /**< Second structured-output fragment. */
  std::string_view                             expected_structured_output_; /**< Expected preserved structured output. */
  std::string_view                             tool_argument_one_;          /**< First fragmented tool-argument bytes. */
  std::string_view                             tool_argument_two_;          /**< Second fragmented tool-argument bytes. */
  std::string_view                             expected_tool_path_;         /**< Expected normalized tool path. */
  std::string_view                             expected_tool_arguments_;    /**< Expected canonical tool arguments JSON. */
  std::string_view                             overflow_content_; /**< Content expected to exceed the fixture decoder bound. */
  std::size_t                                  maximum_content_bytes_;          /**< Fixture decoder content ceiling. */
  std::string_view                             provider_error_json_;            /**< Credential-free provider failure event. */
  model::failure_class                         expected_failure_;               /**< Expected provider-neutral failure class. */
  std::uint32_t                                reviewed_context_limit_;         /**< Expected reviewed manifest context bound. */
  std::uint32_t                                reviewed_output_limit_;          /**< Expected reviewed manifest output bound. */
  std::array<reported_identity_observation, 4> reported_identity_observations_; /**< Raw identity contract cases. */
  std::size_t reported_identity_observation_count_; /**< Used prefix of raw identity contract cases. */
};

/** @brief Credential-free executable contract for one exact manifest identity and compiled adapter. */
export struct model_compatibility_fixture {
  std::string_view                provider_;                      /**< Case-sensitive reviewed provider. */
  std::string_view                model_;                         /**< Case-sensitive reviewed model. */
  std::string_view                adapter_profile_;               /**< Allowlisted compiled adapter represented by the corpus. */
  std::string_view                fixture_set_;                   /**< Stable version of this executable corpus. */
  compatibility_fixture_corpus    corpus_;                        /**< Inputs and independent expected outcomes. */
  std::array<std::string_view, 2> immutable_response_identities_; /**< Explicit fixture-proven immutable forms. */
  std::size_t                     immutable_response_identity_count_; /**< Used prefix of immutable response identities. */
};

/** @brief Stable reason that the compiled compatibility release gate failed. */
export enum class compatibility_release_error {
  duplicate_manifest_identity,     /**< The reviewed manifest repeated an exact identity. */
  duplicate_fixture_identity,      /**< The fixture matrix repeated an exact identity. */
  fixture_without_supported_entry, /**< A fixture attempted to qualify a non-supported or unknown row. */
  supported_fixture_missing,       /**< A supported manifest row had no exact fixture. */
  adapter_mismatch,                /**< Manifest and fixture named different compiled adapters. */
  incomplete_evidence,             /**< Executed evidence was missing or disagreed with expected outcomes. */
  incomplete_manifest_facts,       /**< Supported manifest capability, limit, family, version, or generation was incomplete. */
  invalid_identity_rule,           /**< Immutable response forms were empty, repeated, exact, or out of bounds. */
  invalid_priority_order,          /**< Supported Auto priorities were duplicate or violated the accepted initial order. */
  insufficient_openai_coverage,    /**< Fewer than three exact OpenAI identities passed. */
  missing_anthropic_route,         /**< No exact Anthropic identity passed. */
  missing_antigravity_route        /**< No exact Antigravity identity passed. */
};

namespace detail {

/**
 * @brief Compare two provider/model identities exactly.
 * @tparam left_type Type carrying provider and model identity fields.
 * @tparam right_type Type carrying provider and model identity fields.
 * @param left First identity.
 * @param right Second identity.
 * @return True when both provider and model fields match.
 */
constexpr auto exact_identity(const auto& left, const auto& right) -> bool {
  return left.provider_ == right.provider_ && left.model_ == right.model_;
}

/**
 * @brief Determine whether every compatibility dimension passed.
 * @param evidence Outcomes from the fixture execution.
 * @return True when all dimensions passed.
 */
constexpr auto complete(const compatibility_fixture_evidence& evidence) -> bool {
  using enum compatibility_fixture_result;
  return evidence.request_encoding_ == passed && evidence.streaming_completion_ == passed && evidence.tool_calls_ == passed &&
         evidence.structured_output_ == passed && evidence.limits_ == passed && evidence.failure_classification_ == passed &&
         evidence.reported_identity_ == passed;
}

/**
 * @brief Build the shared provider-neutral fixture corpus.
 * @param observations Reviewed response-identity observations.
 * @param observation_count Number of populated observations.
 * @return Corpus with common decoder and tool-contract inputs.
 */
constexpr auto common_corpus(std::array<reported_identity_observation, 4> observations, std::size_t observation_count)
    -> compatibility_fixture_corpus {
  return {
      .request_context_json_       = R"json([{"role":"user","content":{"text":"hello"}}])json",
      .completion_fragment_one_    = "hel",
      .completion_fragment_two_    = "lo",
      .expected_content_           = "hello",
      .structured_fragment_one_    = R"json({"accepted":)json",
      .structured_fragment_two_    = R"json(true})json",
      .expected_structured_output_ = R"json({"accepted":true})json",
      .tool_argument_one_          = R"json({"path":"src/.)json",
      .tool_argument_two_          = R"json(/main.cpp","length":64})json",
      .expected_tool_path_         = "src/main.cpp",
      .expected_tool_arguments_    = R"json({"length":64,"offset":0,"path":"src/main.cpp"})json",
      .overflow_content_           = "overflow",
      .maximum_content_bytes_      = 4U,
      .provider_error_json_ =
          R"json({"type":"error","error":{"type":"rate_limit_error","code":"rate_limit_exceeded","message":"slow down"}})json",
      .expected_failure_                    = model::failure_class::rate_limited,
      .reviewed_context_limit_              = 128U * 1024U,
      .reviewed_output_limit_               = 8U * 1024U,
      .reported_identity_observations_      = observations,
      .reported_identity_observation_count_ = observation_count};
}

/**
 * @brief Build one exact provider/model fixture.
 * @param provider Case-sensitive reviewed provider.
 * @param model Case-sensitive reviewed model.
 * @param adapter Compiled adapter profile under test.
 * @param fixture_set Stable fixture corpus version.
 * @param observations Reviewed response-identity observations.
 * @param observation_count Number of populated observations.
 * @param immutable_identities Enumerated immutable response aliases.
 * @param immutable_identity_count Number of populated immutable aliases.
 * @return Complete fixture bound to the shared corpus.
 */
constexpr auto fixture(std::string_view provider, std::string_view model, std::string_view adapter, std::string_view fixture_set,
                       std::array<reported_identity_observation, 4> observations, std::size_t observation_count,
                       std::array<std::string_view, 2> immutable_identities = {}, std::size_t immutable_identity_count = 0U)
    -> model_compatibility_fixture {
  return {.provider_                          = provider,
          .model_                             = model,
          .adapter_profile_                   = adapter,
          .fixture_set_                       = fixture_set,
          .corpus_                            = common_corpus(observations, observation_count),
          .immutable_response_identities_     = immutable_identities,
          .immutable_response_identity_count_ = immutable_identity_count};
}

/**
 * @brief Wrap fixture bytes as a server-sent event.
 * @param data Event payload bytes.
 * @return Message event carrying the supplied payload.
 */
auto event(std::string data) -> http::sse::event {
  return {.type_ = "message", .data_ = std::move(data), .last_event_id_ = {}};
}

// Deliberately independent of `etc::json::writer`, unlike every other
// serializer in this codebase (ADR-0028). Two reasons, both about keeping
// this contract's evidence trustworthy:
//
//   * The expected request document below is the *expectation* in a
//     byte-equality check against `render_openai_chat_request`, whose message
//     array the writer now builds. An expectation built by the machinery it
//     verifies checks only that the machinery agrees with itself.
//   * The event builders synthesize what a *provider* puts on the wire. That
//     shape is the foreign system's, not ours, and should not silently track
//     changes to our own emitter.
//
// The corpus is reviewed literal text, so the minimal quote/backslash
// escaping here is sufficient for it. Do not "deduplicate" this into the
// shared writer.
/**
 * @brief Encode reviewed literal text as a JSON string.
 * @param value Literal fixture text to encode.
 * @return JSON string literal for the fixture event.
 */
auto json_string(std::string_view value) -> std::string {
  std::string encoded{"\""};
  for (const auto character : value) {
    if (character == '\\' || character == '"')
      encoded.push_back('\\');
    encoded.push_back(character);
  }
  encoded.push_back('"');
  return encoded;
}

/**
 * @brief Build one fixture content event.
 * @param model_name Provider-reported model identity.
 * @param content Assistant content fragment.
 * @param finish Optional terminal finish reason.
 * @return Synthetic provider stream event.
 */
auto content_event(std::string_view model_name, std::string_view content, std::string_view finish) -> http::sse::event {
  const auto finish_json = finish.empty() ? std::string{"null"} : json_string(finish);
  return event(std::format(
      R"json({{"id":"fixture-request","model":{},"choices":[{{"index":0,"delta":{{"content":{}}},"finish_reason":{}}}]}})json",
      json_string(model_name), json_string(content), finish_json));
}

/**
 * @brief Build one fixture tool-call event.
 * @param model_name Provider-reported model identity.
 * @param arguments Tool argument fragment.
 * @param first Whether this is the opening tool-call fragment.
 * @return Synthetic provider stream event.
 */
auto tool_event(std::string_view model_name, std::string_view arguments, bool first) -> http::sse::event {
  if (first) {
    return event(std::format(
        R"json({{"id":"fixture-request","model":{},"choices":[{{"index":0,"delta":{{"tool_calls":[{{"index":0,"id":"fixture-call","type":"function","function":{{"name":"workspace.read_file.v1","arguments":{}}}}}]}},"finish_reason":null}}]}})json",
        json_string(model_name), json_string(arguments)));
  }
  return event(std::format(
      R"json({{"id":"fixture-request","model":{},"choices":[{{"index":0,"delta":{{"tool_calls":[{{"index":0,"function":{{"arguments":{}}}}}]}},"finish_reason":"tool_calls"}}]}})json",
      json_string(model_name), json_string(arguments)));
}

/**
 * @brief Create the fixture workspace-read tool definition.
 * @return Compiled fixture tool definition.
 */
auto definition() -> store::tool_definition {
  return store::compiled_workspace_read_file_definition({});
}

/**
 * @brief Create the fixture's authorized tool snapshot.
 * @return Immutable tool snapshot used by fixture request rendering.
 */
auto snapshot() -> store::agent_tool_snapshot {
  return {.id_              = "compatibility-snapshot",
          .session_id_      = "compatibility-session",
          .authority_       = store::tool_snapshot_authority{.workspace_id_       = "fixture-workspace",
                                                             .workspace_revision_ = 1U,
                                                             .workspace_grant_id_ = "fixture-grant",
                                                             .grant_revision_     = 1U},
          .limits_          = {},
          .snapshot_sha256_ = std::string(64U, 'a'),
          .created_at_      = {},
          .entries_         = {{.ordinal_            = 1U,
                                .tool_definition_id_ = std::string(store::workspace_read_file_definition_id),
                                .definition_sha256_  = std::string(store::workspace_read_file_definition_sha256)}}};
}

/**
 * @brief Decode two fixture content fragments and their terminal marker.
 * @param fixture Exact fixture providing the expected model identity.
 * @param first First content fragment.
 * @param second Second content fragment.
 * @return Decoded response, or the decoder failure.
 */
auto decode_content(const model_compatibility_fixture& fixture, std::string_view first, std::string_view second)
    -> std::expected<model::openai_chat::response, model::openai_chat::decode_error> {
  model::openai_chat::decoder decoder;
  if (auto pushed = decoder.push(content_event(fixture.model_, first, {})); !pushed)
    return std::unexpected(pushed.error());
  if (auto pushed = decoder.push(content_event(fixture.model_, second, "stop")); !pushed)
    return std::unexpected(pushed.error());
  if (auto pushed = decoder.push(event("[DONE]")); !pushed)
    return std::unexpected(pushed.error());
  return decoder.finish();
}

} // namespace detail

/**
 * @brief Credential-free corpora accepted for the first multi-provider release gate.
 * @note These profiles reuse the existing OpenAI-compatible provider-neutral seam; provider-specific runtime adapters remain M3.
 */
export inline constexpr std::array model_compatibility_fixtures{
    detail::fixture("openai", "gpt-5.4-mini", "openai-chat-completions-v1", "openai-gpt-5.4-mini-v3",
                    {{{"gpt-5.4-mini", reported_identity_match::exact},
                      {"gpt-5.4-mini-2026-07-17", reported_identity_match::immutable_alias},
                      {"gpt-5.4-mini-latest", reported_identity_match::mismatch}}},
                    3U, {{"gpt-5.4-mini-2026-07-17"}}, 1U),
    detail::fixture("openai", "gpt-5.4", "openai-chat-completions-v1", "openai-gpt-5.4-v3",
                    {{{"gpt-5.4", reported_identity_match::exact},
                      {"gpt-5.4-2026-07-17", reported_identity_match::immutable_alias},
                      {"gpt-5-latest", reported_identity_match::mismatch}}},
                    3U, {{"gpt-5.4-2026-07-17"}}, 1U),
    detail::fixture("openai", "gpt-5.5", "openai-chat-completions-v1", "openai-gpt-5.5-v3",
                    {{{"gpt-5.5", reported_identity_match::exact},
                      {"gpt-5.5-2026-07-17", reported_identity_match::immutable_alias},
                      {"gpt-5.5-latest", reported_identity_match::mismatch}}},
                    3U, {{"gpt-5.5-2026-07-17"}}, 1U),
    detail::fixture(
        "anthropic", "claude-opus-4-6", "anthropic-via-openai-chat-completions-v1", "anthropic-claude-opus-4-6-v3",
        {{{"claude-opus-4-6", reported_identity_match::exact}, {"claude-opus-latest", reported_identity_match::mismatch}}}, 2U),
    detail::fixture(
        "antigravity", "gemini-3-flash", "antigravity-via-openai-chat-completions-v1", "antigravity-gemini-3-flash-v3",
        {{{"gemini-3-flash", reported_identity_match::exact}, {"gemini-3-flash-latest", reported_identity_match::mismatch}}}, 2U),
};

/**
 * @brief Validate a provider-reported identity without altering frozen route identity.
 * @param fixture Exact requested identity and its enumerated immutable forms.
 * @param reported_identity Provider-reported terminal identity.
 * @return Exact, explicitly fixture-proven immutable alias, or fail-closed mismatch.
 */
export constexpr auto match_reported_identity(const model_compatibility_fixture& fixture, std::string_view reported_identity)
    -> reported_identity_match {
  if (reported_identity == fixture.model_)
    return reported_identity_match::exact;
  const auto count = std::min(fixture.immutable_response_identity_count_, fixture.immutable_response_identities_.size());
  for (std::size_t index = 0; index < count; ++index) {
    if (reported_identity == fixture.immutable_response_identities_[index])
      return reported_identity_match::immutable_alias;
  }
  return reported_identity_match::mismatch;
}

/**
 * @brief Execute one corpus through the strongest existing pre-M3 provider-neutral adapter seams.
 * @param entry Reviewed manifest facts expected by the corpus.
 * @param fixture Raw credential-free inputs and independent normalized expectations.
 * @return Per-dimension observed evidence; no dimension is predeclared as passed.
 */
export auto execute_compatibility_fixture(const reviewed_model_manifest_entry& entry, const model_compatibility_fixture& fixture)
    -> compatibility_fixture_evidence {
  using enum compatibility_fixture_result;
  const auto& corpus   = fixture.corpus_;
  auto        evidence = compatibility_fixture_evidence{.request_encoding_       = failed,
                                                        .streaming_completion_   = failed,
                                                        .tool_calls_             = failed,
                                                        .structured_output_      = failed,
                                                        .limits_                 = failed,
                                                        .failure_classification_ = failed,
                                                        .reported_identity_      = failed};

  if (fixture.fixture_set_.empty() || corpus.request_context_json_.empty()) {
    evidence.request_encoding_ = missing;
  } else {
    const auto request  = render_openai_chat_request(fixture.model_, corpus.request_context_json_);
    const auto expected = std::format(
        R"json({{"messages":[{{"content":"hello","role":"user"}}],"model":{},"stream":true,"stream_options":{{"include_usage":true}},"tools":[]}})json",
        detail::json_string(fixture.model_));
    evidence.request_encoding_ = request && *request == expected ? passed : failed;
  }

  if (corpus.completion_fragment_one_.empty() || corpus.completion_fragment_two_.empty() || corpus.expected_content_.empty()) {
    evidence.streaming_completion_ = missing;
  } else {
    const auto response = detail::decode_content(fixture, corpus.completion_fragment_one_, corpus.completion_fragment_two_);
    evidence.streaming_completion_ = response && response->model_ == fixture.model_ &&
                                             response->content_ == corpus.expected_content_ &&
                                             response->finish_reason_ == model::openai_chat::finish_reason::stop
                                         ? passed
                                         : failed;
  }

  if (corpus.structured_fragment_one_.empty() || corpus.structured_fragment_two_.empty() ||
      corpus.expected_structured_output_.empty()) {
    evidence.structured_output_ = missing;
  } else {
    const auto response = detail::decode_content(fixture, corpus.structured_fragment_one_, corpus.structured_fragment_two_);
    evidence.structured_output_ = response && response->content_ == corpus.expected_structured_output_ ? passed : failed;
  }

  if (corpus.tool_argument_one_.empty() || corpus.tool_argument_two_.empty() || corpus.expected_tool_path_.empty() ||
      corpus.expected_tool_arguments_.empty()) {
    evidence.tool_calls_ = missing;
  } else {
    model::openai_chat::decoder decoder;
    auto                        first = decoder.push(detail::tool_event(fixture.model_, corpus.tool_argument_one_, true));
    auto second = first ? decoder.push(detail::tool_event(fixture.model_, corpus.tool_argument_two_, false))
                        : std::expected<void, model::openai_chat::decode_error>{std::unexpected(first.error())};
    auto done   = second ? decoder.push(detail::event("[DONE]"))
                         : std::expected<void, model::openai_chat::decode_error>{std::unexpected(second.error())};
    auto response =
        done ? decoder.finish()
             : std::expected<model::openai_chat::response, model::openai_chat::decode_error>{std::unexpected(done.error())};
    if (response) {
      const auto normalized = normalize_openai_model_response(*response, detail::snapshot(), detail::definition());
      evidence.tool_calls_  = normalized && normalized->tool_calls_.size() == 1U &&
                                      normalized->tool_calls_.front().arguments_.normalized_path_ == corpus.expected_tool_path_ &&
                                      normalized->tool_calls_.front().canonical_arguments_json_ == corpus.expected_tool_arguments_
                                  ? passed
                                  : failed;
    }
  }

  if (corpus.maximum_content_bytes_ == 0U || corpus.overflow_content_.empty()) {
    evidence.limits_ = missing;
  } else {
    model::openai_chat::decoder decoder({.max_content_bytes_       = corpus.maximum_content_bytes_,
                                         .max_reasoning_bytes_     = 16U,
                                         .max_tool_argument_bytes_ = 16U,
                                         .max_tool_calls_          = 1U});
    const auto                  overflow = decoder.push(detail::content_event(fixture.model_, corpus.overflow_content_, {}));
    evidence.limits_ = !overflow && overflow.error().code_ == model::openai_chat::decode_error_code::response_too_large &&
                               entry.context_limit_ == corpus.reviewed_context_limit_ &&
                               entry.output_limit_ == corpus.reviewed_output_limit_
                           ? passed
                           : failed;
  }

  if (corpus.provider_error_json_.empty()) {
    evidence.failure_classification_ = missing;
  } else {
    model::openai_chat::decoder decoder;
    const auto                  failure = decoder.push(detail::event(std::string(corpus.provider_error_json_)));
    evidence.failure_classification_ =
        !failure && failure.error().code_ == model::openai_chat::decode_error_code::provider_failure &&
                failure.error().provider_failure_ && failure.error().provider_failure_->class_ == corpus.expected_failure_
            ? passed
            : failed;
  }

  if (corpus.reported_identity_observation_count_ == 0U ||
      corpus.reported_identity_observation_count_ > corpus.reported_identity_observations_.size()) {
    evidence.reported_identity_ = missing;
  } else {
    evidence.reported_identity_ = passed;
    for (std::size_t index = 0; index < corpus.reported_identity_observation_count_; ++index) {
      const auto& observation = corpus.reported_identity_observations_[index];
      if (observation.reported_identity_.empty()) {
        evidence.reported_identity_ = missing;
        break;
      }
      if (match_reported_identity(fixture, observation.reported_identity_) != observation.expected_match_) {
        evidence.reported_identity_ = failed;
        break;
      }
    }
  }
  return evidence;
}

/**
 * @brief Decide whether one manifest row passes its executable exact compatibility corpus.
 * @param entry Reviewed exact manifest entry.
 * @param fixture Credential-free executable corpus for the exact identity.
 * @return True only when manifest facts agree and every observed outcome passes.
 */
export auto model_can_be_supported(const reviewed_model_manifest_entry& entry, const model_compatibility_fixture& fixture)
    -> bool {
  using enum reviewed_capability_fact;
  return detail::exact_identity(entry, fixture) && entry.classification_ == reviewed_model_classification::supported &&
         entry.modality_ == reviewed_model_modality::text_chat && entry.streaming_ == supported &&
         entry.tool_calls_ == supported && entry.structured_output_ == supported && !entry.adapter_profile_.empty() &&
         entry.adapter_profile_ == fixture.adapter_profile_ && !entry.family_.empty() && entry.entry_version_ > 0U &&
         entry.registry_generation_ > 0U && detail::complete(execute_compatibility_fixture(entry, fixture));
}

/**
 * @brief Apply the deterministic manifest, executable-corpus, identity, priority, and provider-coverage release gate.
 * @param manifest Reviewed exact-identity manifest to validate.
 * @param fixtures Credential-free executable corpora to validate.
 * @return Success or the first stable fail-closed gate reason.
 */
export auto compatibility_release_gate(std::span<const reviewed_model_manifest_entry> manifest,
                                       std::span<const model_compatibility_fixture>   fixtures)
    -> std::expected<void, compatibility_release_error> {
  for (std::size_t index = 0; index < manifest.size(); ++index) {
    for (std::size_t other = index + 1U; other < manifest.size(); ++other) {
      if (detail::exact_identity(manifest[index], manifest[other]))
        return std::unexpected(compatibility_release_error::duplicate_manifest_identity);
    }
  }
  for (std::size_t index = 0; index < fixtures.size(); ++index) {
    for (std::size_t other = index + 1U; other < fixtures.size(); ++other) {
      if (detail::exact_identity(fixtures[index], fixtures[other]))
        return std::unexpected(compatibility_release_error::duplicate_fixture_identity);
    }
  }

  std::set<std::uint32_t> priorities;
  std::size_t             openai{};
  std::size_t             anthropic{};
  std::size_t             antigravity{};
  for (const auto& fixture_value : fixtures) {
    const auto entry =
        std::ranges::find_if(manifest, [&](const auto& candidate) { return detail::exact_identity(candidate, fixture_value); });
    if (entry == manifest.end() || entry->classification_ != reviewed_model_classification::supported)
      return std::unexpected(compatibility_release_error::fixture_without_supported_entry);
    if (entry->adapter_profile_ != fixture_value.adapter_profile_)
      return std::unexpected(compatibility_release_error::adapter_mismatch);
    if (entry->family_.empty() || entry->context_limit_ == 0U || entry->output_limit_ == 0U || entry->entry_version_ == 0U ||
        entry->registry_generation_ == 0U)
      return std::unexpected(compatibility_release_error::incomplete_manifest_facts);
    if (!priorities.insert(entry->priority_).second)
      return std::unexpected(compatibility_release_error::invalid_priority_order);
    if (fixture_value.immutable_response_identity_count_ > fixture_value.immutable_response_identities_.size())
      return std::unexpected(compatibility_release_error::invalid_identity_rule);
    for (std::size_t index = 0; index < fixture_value.immutable_response_identity_count_; ++index) {
      const auto identity = fixture_value.immutable_response_identities_[index];
      if (identity.empty() || identity == fixture_value.model_)
        return std::unexpected(compatibility_release_error::invalid_identity_rule);
      for (std::size_t other = index + 1U; other < fixture_value.immutable_response_identity_count_; ++other) {
        if (identity == fixture_value.immutable_response_identities_[other])
          return std::unexpected(compatibility_release_error::invalid_identity_rule);
      }
      const auto proof = std::ranges::find_if(fixture_value.corpus_.reported_identity_observations_ |
                                                  std::views::take(fixture_value.corpus_.reported_identity_observation_count_),
                                              [&](const auto& observation) {
                                                return observation.reported_identity_ == identity &&
                                                       observation.expected_match_ == reported_identity_match::immutable_alias;
                                              });
      if (proof == std::ranges::end(fixture_value.corpus_.reported_identity_observations_ |
                                    std::views::take(fixture_value.corpus_.reported_identity_observation_count_)))
        return std::unexpected(compatibility_release_error::invalid_identity_rule);
    }
    if (!model_can_be_supported(*entry, fixture_value))
      return std::unexpected(compatibility_release_error::incomplete_evidence);
    openai += fixture_value.provider_ == "openai" ? 1U : 0U;
    anthropic += fixture_value.provider_ == "anthropic" ? 1U : 0U;
    antigravity += fixture_value.provider_ == "antigravity" ? 1U : 0U;
  }

  for (const auto& entry : manifest) {
    if (entry.classification_ != reviewed_model_classification::supported)
      continue;
    if (std::ranges::find_if(fixtures, [&](const auto& fixture_value) { return detail::exact_identity(entry, fixture_value); }) ==
        fixtures.end())
      return std::unexpected(compatibility_release_error::supported_fixture_missing);
  }
  const auto mini = std::ranges::find_if(
      manifest, [](const auto& entry) { return entry.provider_ == "openai" && entry.model_ == "gpt-5.4-mini"; });
  const auto full =
      std::ranges::find_if(manifest, [](const auto& entry) { return entry.provider_ == "openai" && entry.model_ == "gpt-5.4"; });
  if (mini == manifest.end() || full == manifest.end() || mini->priority_ >= full->priority_)
    return std::unexpected(compatibility_release_error::invalid_priority_order);
  if (openai < 3U)
    return std::unexpected(compatibility_release_error::insufficient_openai_coverage);
  if (anthropic == 0U)
    return std::unexpected(compatibility_release_error::missing_anthropic_route);
  if (antigravity == 0U)
    return std::unexpected(compatibility_release_error::missing_antigravity_route);
  return {};
}

} // namespace centurion::daemon
