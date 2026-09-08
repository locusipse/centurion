/**
 * @file
 * @brief Verifies reference-aware reclamation of runtime-owned extension-evidence staging.
 *
 * The store answers only the reference question; this layer owns the deletion. The suite therefore
 * proves the part the store cannot: that the files a committed record names survive a sweep, that
 * the files nothing names do not, and that deletion stays inside the confined root.
 */
#include "evidence_staging.hpp"

#include <catch2/catch_test_macros.hpp>

import centurion.crypto;
import centurion.store;
import std;

namespace {

namespace st = centurion::store;

constexpr auto at(std::int64_t offset) -> st::timestamp {
  return st::timestamp(std::chrono::milliseconds(1'794'000'000'000 + offset));
}

auto uuid(std::uint64_t value) -> std::string {
  return std::format("019f3000-0000-7000-8000-{:012x}", value);
}

class staging_workspace {
  std::filesystem::path _path;

public:
  explicit staging_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() / std::format("centurion-evidence-staging-{}-{}", name,
                                                                   std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path / "evidence");
  }

  ~staging_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  staging_workspace(const staging_workspace&)                    = delete;
  auto operator=(const staging_workspace&) -> staging_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }

  [[nodiscard]] auto evidence_root() const -> std::filesystem::path {
    return _path / "evidence";
  }

  auto stage(std::string_view key, std::string_view contents) const -> void {
    std::ofstream file(evidence_root() / key);
    REQUIRE(file.is_open());
    file << contents;
  }
};

auto open_migrated(const std::filesystem::path& path) -> st::database {
  auto connection = st::database::open(st::options{.path_ = path});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  auto migrations = st::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(*connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
  return std::move(*connection);
}

/** @brief Drive a run to `running`, schedule an activity, claim it, and publish referencing evidence. */
auto publish_referencing_evidence(st::workflow_repository& workflows, st::activity_repository& activities,
                                  std::string_view staged_key) -> void {
  const auto run_id = uuid(0x50);
  REQUIRE(workflows
              .insert_definition(st::workflow_definition{
                  .id_                    = uuid(0x40),
                  .name_                  = "evidence-staging-tests",
                  .version_               = 1,
                  .source_                = "return activity.run()\n",
                  .source_sha256_         = std::string(64, 'c'),
                  .lua_version_           = "5.5",
                  .engine_version_        = "1",
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = st::workflow_origin::builtin,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = at(0),
              })
              .has_value());
  REQUIRE(workflows
              .create_run(st::new_workflow_run{
                  .id_                    = run_id,
                  .definition_id_         = uuid(0x40),
                  .parent_run_id_         = std::nullopt,
                  .root_run_id_           = std::nullopt,
                  .continued_from_run_id_ = std::nullopt,
                  .history_generation_    = 0,
                  .parent_command_key_    = std::nullopt,
                  .input_json_            = "{}",
                  .policy_snapshot_json_  = "{}",
                  .budget_snapshot_json_  = "{}",
                  .auto_resume_           = true,
                  .event_id_              = uuid(0x41),
                  .correlation_id_        = run_id,
                  .started_payload_json_  = "{}",
                  .created_at_            = at(1),
              })
              .has_value());
  const auto advance = [&](st::run_status from, st::run_status to, std::uint64_t sequence, std::uint64_t event) {
    REQUIRE(workflows
                .transition_run(st::run_transition{
                    .run_id_             = run_id,
                    .expected_status_    = from,
                    .expected_sequence_  = sequence,
                    .target_status_      = to,
                    .result_json_        = std::nullopt,
                    .error_json_         = std::nullopt,
                    .event_id_           = uuid(event),
                    .event_type_         = "workflow.status_changed",
                    .command_key_        = std::nullopt,
                    .activity_id_        = std::nullopt,
                    .causation_event_id_ = std::nullopt,
                    .correlation_id_     = run_id,
                    .payload_json_       = "{}",
                    .created_at_         = at(2),
                })
                .has_value());
  };
  advance(st::run_status::pending, st::run_status::runnable, 1, 0x42);
  advance(st::run_status::runnable, st::run_status::running, 2, 0x43);
  REQUIRE(activities
              .schedule(st::schedule_activity_request{
                  .id_                         = uuid(0x10),
                  .run_id_                     = run_id,
                  .command_key_                = "command-1",
                  .activity_type_              = "acme.spawn",
                  .effect_                     = st::activity_effect::at_most_once,
                  .idempotency_key_            = std::nullopt,
                  .reconciliation_policy_json_ = "{}",
                  .late_result_policy_json_    = "{}",
                  .input_json_                 = R"json({"value":1})json",
                  .input_sha256_               = std::string(64, 'd'),
                  .retry_policy_json_          = R"json({"max_attempts":1})json",
                  .timeout_at_                 = std::nullopt,
                  .expected_run_status_        = st::run_status::running,
                  .expected_run_sequence_      = 3,
                  .event_id_                   = uuid(0x44),
                  .correlation_id_             = run_id,
                  .event_payload_json_         = R"json({"schema_version":1})json",
                  .created_at_                 = at(3),
                  .contract_id_                = std::nullopt,
              })
              .has_value());
  auto claimed = activities.claim_next(st::claim_activity_request{
      .worker_id_ = "spawner", .attempt_id_ = uuid(0x30), .now_ = at(10), .lease_expires_at_ = at(100'000)});
  REQUIRE(claimed.has_value());
  REQUIRE(claimed->has_value());

  const auto publish = [&](std::uint64_t id, std::string_view key, st::effect_record_kind kind, bool terminal,
                           std::optional<std::string> staged) {
    const std::string content   = std::format(R"json({{"key":"{}"}})json", key);
    auto              published = activities.publish_effect_record(st::publish_effect_record_request{
        .id_                               = uuid(id),
        .activity_id_                      = uuid(0x10),
        .attempt_id_                       = uuid(0x30),
        .operation_key_                    = std::string(key),
        .kind_                             = kind,
        .content_json_                     = content,
        .content_sha256_                   = centurion::crypto::sha256_hex(content),
        .expected_cancellation_generation_ = (**claimed).activity_.cancellation_generation_,
        .expected_lease_generation_        = (**claimed).attempt_.lease_generation_,
        .terminal_                         = terminal,
        .process_identity_                 = std::nullopt,
        .staged_object_key_                = std::move(staged),
        .published_at_                     = at(20),
    });
    INFO((published.has_value() ? std::string_view{} : published.error().message()));
    REQUIRE(published.has_value());
  };
  publish(0x70, "spawn:build", st::effect_record_kind::intent, false, std::nullopt);
  publish(0x71, "spawn:build/exit", st::effect_record_kind::evidence, true, std::string(staged_key));
}

} // namespace

TEST_CASE("evidence staging is reclaimed by reference, retaining every object a committed record names",
          "[daemon][evidence][SCN-2676]") {
  staging_workspace       workspace("reference");
  auto                    connection = open_migrated(workspace.database_path());
  st::workflow_repository workflows(connection);
  st::activity_repository activities(connection);

  workspace.stage("referenced-build-log", "the output a committed record proves");
  workspace.stage("abandoned-partial-output", "written by an attempt that never published");
  workspace.stage("another-orphan", "also unreferenced");
  publish_referencing_evidence(workflows, activities, "referenced-build-log");

  auto swept = centurion::service::reclaim_evidence_staging(activities, workspace.evidence_root());
  INFO((swept.has_value() ? std::string{} : swept.error()));
  REQUIRE(swept.has_value());
  CHECK(swept->scanned_ == 3U);
  CHECK(swept->reclaimed_ == 2U);
  CHECK(swept->retained_ == 1U);

  // The proof of a completed effect remains readable; only staging nothing references is gone.
  CHECK(std::filesystem::exists(workspace.evidence_root() / "referenced-build-log"));
  CHECK_FALSE(std::filesystem::exists(workspace.evidence_root() / "abandoned-partial-output"));
  CHECK_FALSE(std::filesystem::exists(workspace.evidence_root() / "another-orphan"));

  // The sweep is idempotent, and repeating it never erodes what is still referenced.
  auto again = centurion::service::reclaim_evidence_staging(activities, workspace.evidence_root());
  REQUIRE(again.has_value());
  CHECK(again->scanned_ == 1U);
  CHECK(again->reclaimed_ == 0U);
  CHECK(again->retained_ == 1U);
  CHECK(std::filesystem::exists(workspace.evidence_root() / "referenced-build-log"));
}

TEST_CASE("evidence staging reclamation stays inside its confined root", "[daemon][evidence][SCN-2676]") {
  staging_workspace       workspace("confinement");
  auto                    connection = open_migrated(workspace.database_path());
  st::activity_repository activities(connection);

  // A file outside the root, and a directory and symlink inside it, are all left alone: only
  // regular files named by a single component directly under the root are ever candidates.
  const auto outside = workspace.evidence_root().parent_path() / "not-staging";
  {
    std::ofstream file(outside);
    REQUIRE(file.is_open());
    file << "must survive";
  }
  std::filesystem::create_directory(workspace.evidence_root() / "a-directory");
  std::error_code link_error;
  std::filesystem::create_symlink(outside, workspace.evidence_root() / "an-escape", link_error);
  workspace.stage("a-real-orphan", "unreferenced regular file");

  auto swept = centurion::service::reclaim_evidence_staging(activities, workspace.evidence_root());
  INFO((swept.has_value() ? std::string{} : swept.error()));
  REQUIRE(swept.has_value());
  CHECK(swept->scanned_ == 1U);
  CHECK(swept->reclaimed_ == 1U);
  CHECK(swept->skipped_ == 2U);
  CHECK_FALSE(std::filesystem::exists(workspace.evidence_root() / "a-real-orphan"));
  CHECK(std::filesystem::exists(outside));
  CHECK(std::filesystem::is_directory(workspace.evidence_root() / "a-directory"));
  // The symlink is skipped rather than resolved, so nothing a link points at is ever a candidate.
  CHECK(std::filesystem::is_symlink(workspace.evidence_root() / "an-escape"));

  // A missing root is a clean sweep, not a failure.
  auto absent = centurion::service::reclaim_evidence_staging(activities, workspace.evidence_root() / "never-created");
  REQUIRE(absent.has_value());
  CHECK(absent->scanned_ == 0U);
}
