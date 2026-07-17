#include <catch2/catch_test_macros.hpp>

import centurion.daemon.model_qualification;
import centurion.daemon.model_compatibility_contract;
import centurion.daemon.reviewed_model_manifest;
import centurion.store;
import std;

namespace {

class qualification_workspace {
  std::filesystem::path _path;

public:
  qualification_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-model-qualification-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~qualification_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

auto at(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp{std::chrono::milliseconds{1'800'000'000'000LL + offset}};
}

auto open_migrated(const std::filesystem::path& path) -> centurion::store::database {
  auto database = centurion::store::database::open({.path_ = path});
  REQUIRE(database.has_value());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  REQUIRE(migrations->run(*database).has_value());
  return std::move(*database);
}

auto context(std::string suffix = "1") -> centurion::daemon::model_qualification_context {
  return {.snapshot_id_   = std::format("019d0000-0000-7000-8000-00000000091{}", suffix),
          .generation_id_ = std::format("019d0000-0000-7000-8000-00000000092{}", suffix),
          .started_at_    = at(1),
          .completed_at_  = at(2)};
}

} // namespace

TEST_CASE("reviewed manifest freezes all exact discoveries without inferred trust", "[daemon][model][manifest][exact-identity]") {
  using centurion::daemon::reviewed_capability_fact;
  using centurion::daemon::reviewed_model_classification;
  using centurion::daemon::reviewed_model_manifest;
  using centurion::daemon::reviewed_model_manifest_provenance;
  using centurion::daemon::reviewed_model_modality;

  REQUIRE(reviewed_model_manifest.size() == 34U);
  const auto provider_count = [](std::string_view provider) {
    return std::ranges::count(reviewed_model_manifest, provider, &centurion::daemon::reviewed_model_manifest_entry::provider_);
  };
  CHECK(provider_count("openai") == 10);
  CHECK(provider_count("anthropic") == 13);
  CHECK(provider_count("antigravity") == 11);

  std::set<std::pair<std::string_view, std::string_view>> identities;
  for (const auto& entry : reviewed_model_manifest) {
    CAPTURE(entry.provider_, entry.model_);
    CHECK_FALSE(entry.provider_.contains('*'));
    CHECK_FALSE(entry.model_.contains('*'));
    CHECK(identities.emplace(entry.provider_, entry.model_).second);
    CHECK(entry.provenance_ == reviewed_model_manifest_provenance);
    CHECK(entry.classification_ != reviewed_model_classification::retired);
    CHECK_FALSE(entry.family_.empty());
    CHECK(entry.priority_ > 0U);
    CHECK(entry.entry_version_ == 1U);
    CHECK(entry.registry_generation_ == centurion::daemon::reviewed_model_registry_generation);
    if (entry.classification_ == reviewed_model_classification::inventory_only) {
      CHECK(entry.adapter_profile_.empty());
      CHECK(entry.modality_ == reviewed_model_modality::text_chat);
      CHECK(entry.reason_ == "compatibility_fixtures_pending");
      CHECK(entry.streaming_ == reviewed_capability_fact::not_reviewed);
      CHECK(entry.tool_calls_ == reviewed_capability_fact::not_reviewed);
      CHECK(entry.structured_output_ == reviewed_capability_fact::not_reviewed);
      CHECK(entry.context_limit_ == 0U);
      CHECK(entry.output_limit_ == 0U);
    } else if (entry.classification_ == reviewed_model_classification::supported) {
      CHECK(entry.modality_ == reviewed_model_modality::text_chat);
      CHECK_FALSE(entry.adapter_profile_.empty());
      CHECK(entry.reason_ == "compatibility_contract_passed");
      CHECK(entry.streaming_ == reviewed_capability_fact::supported);
      CHECK(entry.tool_calls_ == reviewed_capability_fact::supported);
      CHECK(entry.structured_output_ == reviewed_capability_fact::supported);
      CHECK(entry.context_limit_ == 128U * 1024U);
      CHECK(entry.output_limit_ == 8U * 1024U);
    }
  }
  CHECK(identities.size() == reviewed_model_manifest.size());

  auto supported =
      reviewed_model_manifest |
      std::views::filter([](const auto& entry) { return entry.classification_ == reviewed_model_classification::supported; }) |
      std::ranges::to<std::vector>();
  std::ranges::sort(supported, {}, &centurion::daemon::reviewed_model_manifest_entry::priority_);
  REQUIRE(supported.size() == 5U);
  CHECK(supported[0].model_ == "gpt-5.4-mini");
  CHECK(supported[1].model_ == "gpt-5.4");
}

TEST_CASE("supported manifest identities pass the complete credential-free release contract",
          "[daemon][model][compatibility][release-gate]") {
  using centurion::daemon::compatibility_release_gate;
  using centurion::daemon::execute_compatibility_fixture;
  using centurion::daemon::model_can_be_supported;
  using centurion::daemon::model_compatibility_fixtures;
  using centurion::daemon::reviewed_model_manifest;

  CHECK(compatibility_release_gate(reviewed_model_manifest, model_compatibility_fixtures).has_value());
  for (const auto& fixture : model_compatibility_fixtures) {
    CAPTURE(fixture.provider_, fixture.model_, fixture.fixture_set_);
    const auto entry = std::ranges::find_if(reviewed_model_manifest, [&](const auto& candidate) {
      return candidate.provider_ == fixture.provider_ && candidate.model_ == fixture.model_;
    });
    REQUIRE(entry != reviewed_model_manifest.end());
    const auto observed = execute_compatibility_fixture(*entry, fixture);
    CHECK(observed.request_encoding_ == centurion::daemon::compatibility_fixture_result::passed);
    CHECK(observed.streaming_completion_ == centurion::daemon::compatibility_fixture_result::passed);
    CHECK(observed.tool_calls_ == centurion::daemon::compatibility_fixture_result::passed);
    CHECK(observed.structured_output_ == centurion::daemon::compatibility_fixture_result::passed);
    CHECK(observed.limits_ == centurion::daemon::compatibility_fixture_result::passed);
    CHECK(observed.failure_classification_ == centurion::daemon::compatibility_fixture_result::passed);
    CHECK(observed.reported_identity_ == centurion::daemon::compatibility_fixture_result::passed);
    CHECK(model_can_be_supported(*entry, fixture));
  }
}

TEST_CASE("support fails closed when any exact fixture evidence is missing or failed",
          "[daemon][model][compatibility][evidence][error]") {
  using centurion::daemon::compatibility_release_error;
  using centurion::daemon::compatibility_release_gate;
  using centurion::daemon::model_can_be_supported;
  using centurion::daemon::model_compatibility_fixtures;
  using centurion::daemon::reviewed_model_manifest;

  auto missing                                     = model_compatibility_fixtures;
  missing.front().corpus_.structured_fragment_one_ = {};
  CHECK_FALSE(model_can_be_supported(reviewed_model_manifest[3], missing.front()));
  auto missing_result = compatibility_release_gate(reviewed_model_manifest, missing);
  REQUIRE_FALSE(missing_result.has_value());
  CHECK(missing_result.error() == compatibility_release_error::incomplete_evidence);

  auto failed                               = model_compatibility_fixtures;
  failed.back().corpus_.expected_tool_path_ = "different/path";
  auto failed_result                        = compatibility_release_gate(reviewed_model_manifest, failed);
  REQUIRE_FALSE(failed_result.has_value());
  CHECK(failed_result.error() == compatibility_release_error::incomplete_evidence);

  auto absent                 = model_compatibility_fixtures;
  absent.front().fixture_set_ = {};
  auto absent_result          = compatibility_release_gate(reviewed_model_manifest, absent);
  REQUIRE_FALSE(absent_result.has_value());
  CHECK(absent_result.error() == compatibility_release_error::incomplete_evidence);

  auto wrong_outcome                              = model_compatibility_fixtures;
  wrong_outcome.front().corpus_.expected_content_ = "goodbye";
  auto wrong_result                               = compatibility_release_gate(reviewed_model_manifest, wrong_outcome);
  REQUIRE_FALSE(wrong_result.has_value());
  CHECK(wrong_result.error() == compatibility_release_error::incomplete_evidence);
}

TEST_CASE("reported identities accept exact or enumerated immutable forms and reject every inferred alias",
          "[daemon][model][compatibility][identity][security-gate]") {
  using centurion::daemon::compatibility_release_error;
  using centurion::daemon::compatibility_release_gate;
  using centurion::daemon::match_reported_identity;
  using centurion::daemon::model_compatibility_fixtures;
  using centurion::daemon::reported_identity_match;
  using centurion::daemon::reviewed_model_manifest;

  auto fixture = model_compatibility_fixtures.front();
  CHECK(match_reported_identity(fixture, fixture.model_) == reported_identity_match::exact);
  CHECK(match_reported_identity(fixture, "gpt-5.4") == reported_identity_match::mismatch);
  CHECK(match_reported_identity(fixture, "gpt-5") == reported_identity_match::mismatch);
  CHECK(match_reported_identity(fixture, "gpt-5.4-mini-latest") == reported_identity_match::mismatch);

  fixture.immutable_response_identities_[0]  = "gpt-5.4-mini-2026-07-17";
  fixture.immutable_response_identity_count_ = 1U;
  CHECK(match_reported_identity(fixture, "gpt-5.4-mini-2026-07-17") == reported_identity_match::immutable_alias);
  CHECK(fixture.model_ == "gpt-5.4-mini");

  auto invalid                                       = model_compatibility_fixtures;
  invalid.front().immutable_response_identities_[0]  = invalid.front().model_;
  invalid.front().immutable_response_identity_count_ = 1U;
  auto invalid_result                                = compatibility_release_gate(reviewed_model_manifest, invalid);
  REQUIRE_FALSE(invalid_result.has_value());
  CHECK(invalid_result.error() == compatibility_release_error::invalid_identity_rule);

  auto mismatched           = model_compatibility_fixtures;
  mismatched.front().model_ = "gpt-5.4-mini-unreviewed";
  CHECK(match_reported_identity(mismatched.front(), "gpt-5.4-mini") == reported_identity_match::mismatch);

  auto raw_mismatch                                                                  = model_compatibility_fixtures;
  raw_mismatch.front().corpus_.reported_identity_observations_[0].reported_identity_ = "gpt-5.4-mini-unreviewed";
  auto raw_mismatch_result = compatibility_release_gate(reviewed_model_manifest, raw_mismatch);
  REQUIRE_FALSE(raw_mismatch_result.has_value());
  CHECK(raw_mismatch_result.error() == compatibility_release_error::incomplete_evidence);

  auto expected_disagreement                                                               = model_compatibility_fixtures;
  expected_disagreement.front().corpus_.reported_identity_observations_[0].expected_match_ = reported_identity_match::mismatch;
  auto expected_disagreement_result = compatibility_release_gate(reviewed_model_manifest, expected_disagreement);
  REQUIRE_FALSE(expected_disagreement_result.has_value());
  CHECK(expected_disagreement_result.error() == compatibility_release_error::incomplete_evidence);

  auto unproven_alias                                  = model_compatibility_fixtures;
  unproven_alias[3].immutable_response_identities_[0]  = "claude-opus-4-6-2026-07-17";
  unproven_alias[3].immutable_response_identity_count_ = 1U;
  auto unproven_alias_result                           = compatibility_release_gate(reviewed_model_manifest, unproven_alias);
  REQUIRE_FALSE(unproven_alias_result.has_value());
  CHECK(unproven_alias_result.error() == compatibility_release_error::invalid_identity_rule);
}

TEST_CASE("manifest gate rejects incomplete reviewed facts and nondeterministic Auto priority",
          "[daemon][model][manifest][facts][priority][error]") {
  using centurion::daemon::compatibility_release_error;
  using centurion::daemon::compatibility_release_gate;
  using centurion::daemon::model_compatibility_fixtures;
  using centurion::daemon::reviewed_model_manifest;

  auto incomplete        = reviewed_model_manifest;
  incomplete[3].family_  = {};
  auto incomplete_result = compatibility_release_gate(incomplete, model_compatibility_fixtures);
  REQUIRE_FALSE(incomplete_result.has_value());
  CHECK(incomplete_result.error() == compatibility_release_error::incomplete_manifest_facts);

  auto duplicate_priority         = reviewed_model_manifest;
  duplicate_priority[2].priority_ = duplicate_priority[3].priority_;
  auto duplicate_result           = compatibility_release_gate(duplicate_priority, model_compatibility_fixtures);
  REQUIRE_FALSE(duplicate_result.has_value());
  CHECK(duplicate_result.error() == compatibility_release_error::invalid_priority_order);
}

TEST_CASE("release gate requires additional OpenAI and exact Anthropic and Antigravity coverage",
          "[daemon][model][compatibility][provider-coverage][error]") {
  using centurion::daemon::compatibility_release_error;
  using centurion::daemon::compatibility_release_gate;
  using centurion::daemon::model_compatibility_fixtures;
  using centurion::daemon::reviewed_model_manifest;

  auto       manifest = reviewed_model_manifest;
  std::array without_additional_openai{model_compatibility_fixtures[0], model_compatibility_fixtures[1],
                                       model_compatibility_fixtures[3], model_compatibility_fixtures[4]};
  manifest[4].classification_ = centurion::daemon::reviewed_model_classification::inventory_only;
  auto openai_result          = compatibility_release_gate(manifest, without_additional_openai);
  REQUIRE_FALSE(openai_result.has_value());
  CHECK(openai_result.error() == compatibility_release_error::insufficient_openai_coverage);

  manifest                     = reviewed_model_manifest;
  manifest[17].classification_ = centurion::daemon::reviewed_model_classification::inventory_only;
  std::array without_anthropic{model_compatibility_fixtures[0], model_compatibility_fixtures[1], model_compatibility_fixtures[2],
                               model_compatibility_fixtures[4]};
  auto       anthropic_result = compatibility_release_gate(manifest, without_anthropic);
  REQUIRE_FALSE(anthropic_result.has_value());
  CHECK(anthropic_result.error() == compatibility_release_error::missing_anthropic_route);

  manifest                     = reviewed_model_manifest;
  manifest[25].classification_ = centurion::daemon::reviewed_model_classification::inventory_only;
  std::array without_antigravity{model_compatibility_fixtures[0], model_compatibility_fixtures[1],
                                 model_compatibility_fixtures[2], model_compatibility_fixtures[3]};
  auto       antigravity_result = compatibility_release_gate(manifest, without_antigravity);
  REQUIRE_FALSE(antigravity_result.has_value());
  CHECK(antigravity_result.error() == compatibility_release_error::missing_antigravity_route);
}

TEST_CASE("reviewed manifest classifies only the three exact image identities as unsupported",
          "[daemon][model][manifest][image][unsupported]") {
  using centurion::daemon::reviewed_capability_fact;
  using centurion::daemon::reviewed_model_classification;
  using centurion::daemon::reviewed_model_manifest;
  using centurion::daemon::reviewed_model_modality;

  const std::set<std::pair<std::string_view, std::string_view>> expected_images{
      {"openai", "gpt-image-2"},
      {"openai", "gpt-image-1.5"},
      {"antigravity", "gemini-3.1-flash-image"},
  };
  std::set<std::pair<std::string_view, std::string_view>> actual_images;
  for (const auto& entry : reviewed_model_manifest) {
    if (entry.modality_ != reviewed_model_modality::image)
      continue;
    actual_images.emplace(entry.provider_, entry.model_);
    CHECK(entry.classification_ == reviewed_model_classification::unsupported);
    CHECK(entry.reason_ == "unsupported_image_modality");
    CHECK(entry.streaming_ == reviewed_capability_fact::unsupported);
    CHECK(entry.tool_calls_ == reviewed_capability_fact::unsupported);
    CHECK(entry.structured_output_ == reviewed_capability_fact::unsupported);
    CHECK(entry.context_limit_ == 0U);
    CHECK(entry.output_limit_ == 0U);
  }
  CHECK(actual_images == expected_images);
}

TEST_CASE("compiled model seeds reconcile idempotently with exact preferred and fallback identities",
          "[daemon][model][registry][seed]") {
  qualification_workspace                     workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);

  REQUIRE(centurion::daemon::reconcile_interactive_chat_seeds(repository, at()).has_value());
  REQUIRE(centurion::daemon::reconcile_interactive_chat_seeds(repository, at(100)).has_value());
  auto entries = repository.registry_entries(centurion::daemon::interactive_chat_registry_generation);
  REQUIRE(entries.has_value());
  REQUIRE(entries->size() == 2U);
  CHECK(entries->at(0).provider_ == "openai");
  CHECK(entries->at(0).model_ == "gpt-5.4-mini");
  CHECK(entries->at(1).model_ == "gpt-5.4");
  CHECK(std::ranges::all_of(*entries, [](const auto& entry) {
    return entry.streaming_chat_ && entry.tool_calls_ && centurion::daemon::compiled_model_adapter(entry.endpoint_adapter_);
  }));
}

TEST_CASE("capability-free inventory qualifies trusted matches and persists unknown models unqualified",
          "[daemon][model][qualification][inventory]") {
  qualification_workspace                     workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);
  REQUIRE(centurion::daemon::reconcile_interactive_chat_seeds(repository, at()).has_value());
  auto entries = repository.registry_entries(centurion::daemon::interactive_chat_registry_generation);
  REQUIRE(entries.has_value());

  const auto catalog   = R"json({"object":"list","data":[
    {"id":"untrusted-model","object":"model","owned_by":"other","capabilities":{"chat_completions":true}},
    {"id":"gpt-5.4-mini","object":"model","owned_by":"openai"}
  ]})json";
  auto       qualified = centurion::daemon::qualify_model_catalog(catalog, *entries, context());
  REQUIRE(qualified.has_value());
  REQUIRE(qualified->entries_.size() == 2U);
  REQUIRE(qualified->routes_.size() == 1U);
  CHECK(qualified->routes_.front().model_ == "gpt-5.4-mini");
  CHECK(qualified->entries_.front().qualification_status_ == centurion::store::model_qualification_status::qualified);
  CHECK(qualified->entries_.back().qualification_status_ == centurion::store::model_qualification_status::unqualified);
  CHECK(qualified->entries_.back().qualification_reason_ == "unknown_model");
  CHECK(qualified->snapshot_.unqualified_count_ == 1U);
  REQUIRE(repository.activate_refresh(*qualified).has_value());
  auto active = repository.active_generation();
  REQUIRE(active.has_value());
  REQUIRE(active->has_value());
  CHECK((*active)->qualification_set_digest_ == qualified->generation_.qualification_set_digest_);
}

TEST_CASE("preferred route and seeded fallback ordering remain deterministic for tool-capable models",
          "[daemon][model][qualification][order][zero-tool]") {
  qualification_workspace                     workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);
  REQUIRE(centurion::daemon::reconcile_interactive_chat_seeds(repository, at()).has_value());
  auto entries = repository.registry_entries(centurion::daemon::interactive_chat_registry_generation);
  REQUIRE(entries.has_value());

  auto provider_tie      = entries->at(1);
  provider_tie.id_       = "019d0000-0000-7000-8000-000000000904";
  provider_tie.provider_ = "another-openai-compatible";
  provider_tie.model_    = "provider-tie";
  auto model_tie         = entries->at(1);
  model_tie.id_          = "019d0000-0000-7000-8000-000000000905";
  model_tie.model_       = "gpt-5.4-z";
  entries->push_back(provider_tie);
  entries->push_back(model_tie);

  const auto all_catalog = R"json({"data":[
    {"id":"gpt-5.4-z","owned_by":"openai"},
    {"id":"provider-tie","owned_by":"another-openai-compatible"},
    {"id":"gpt-5.4-mini","owned_by":"openai","capabilities":{"tool_calls":false}},
    {"id":"gpt-5.4","owned_by":"openai"}
  ]})json";
  auto       all         = centurion::daemon::qualify_model_catalog(all_catalog, *entries, context("2"));
  REQUIRE(all.has_value());
  REQUIRE(all->routes_.size() == 4U);
  CHECK(all->routes_.at(0).model_ == "gpt-5.4-mini");
  CHECK(all->routes_.at(1).provider_ == "another-openai-compatible");
  CHECK(all->routes_.at(2).model_ == "gpt-5.4");
  CHECK(all->routes_.at(3).model_ == "gpt-5.4-z");

  const auto fallback_catalog =
      R"json({"data":[{"id":"gpt-5.4-z","owned_by":"openai"},{"id":"provider-tie","owned_by":"another-openai-compatible"},{"id":"gpt-5.4","owned_by":"openai"}]})json";
  auto fallback = centurion::daemon::qualify_model_catalog(fallback_catalog, *entries, context("3"));
  REQUIRE(fallback.has_value());
  REQUIRE(fallback->routes_.size() == 3U);
  CHECK(fallback->routes_.at(0).provider_ == "another-openai-compatible");
  CHECK(fallback->routes_.at(1).model_ == "gpt-5.4");
  CHECK(fallback->routes_.at(2).model_ == "gpt-5.4-z");
  CHECK(fallback->generation_.qualification_set_digest_.size() == 64U);

  auto empty = centurion::daemon::qualify_model_catalog(R"json({"data":[]})json", *entries, context("6"));
  REQUIRE(empty.has_value());
  CHECK(empty->snapshot_.catalog_digest_ == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(empty->generation_.qualification_set_digest_ == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

TEST_CASE("unknown compiled adapter and duplicate discovery identity fail closed",
          "[daemon][model][qualification][allowlist][error]") {
  qualification_workspace                     workspace;
  auto                                        database = open_migrated(workspace.database_path());
  centurion::store::model_registry_repository repository(database);
  REQUIRE(centurion::daemon::reconcile_interactive_chat_seeds(repository, at()).has_value());
  auto entries = repository.registry_entries(centurion::daemon::interactive_chat_registry_generation);
  REQUIRE(entries.has_value());

  entries->front().endpoint_adapter_ = "stored-url-or-code";
  auto unsupported = centurion::daemon::qualify_model_catalog(R"json({"data":[{"id":"gpt-5.4-mini","owned_by":"openai"}]})json",
                                                              *entries, context("4"));
  REQUIRE_FALSE(unsupported.has_value());
  CHECK(unsupported.error().find("unsupported compiled adapter") != std::string::npos);

  entries = repository.registry_entries(centurion::daemon::interactive_chat_registry_generation);
  REQUIRE(entries.has_value());
  auto duplicate = centurion::daemon::qualify_model_catalog(
      R"json({"data":[{"id":"gpt-5.4-mini","owned_by":"openai"},{"id":"gpt-5.4-mini","owned_by":"openai"}]})json", *entries,
      context("5"));
  REQUIRE_FALSE(duplicate.has_value());
  CHECK(duplicate.error().find("duplicate identity") != std::string::npos);
}
