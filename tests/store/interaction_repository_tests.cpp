/**
 * @file
 * @brief Verifies durable interaction creation, answering, and ownership rules.
 *
 * The suite covers schema validation, pending queries, single-assignment, request replay, expiry/conflict behavior, run
 * linkage, and event sequencing consumed by the interaction service.
 */
#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

class interaction_workspace {
  std::filesystem::path _path;

public:
  interaction_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-interactions-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~interaction_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto at(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'760'000'000'000 + offset));
}

auto open_database(const std::filesystem::path& path) -> centurion::store::database {
  auto opened = centurion::store::database::open({.path_ = path, .create_ = true});
  INFO((opened ? std::string_view{} : opened.error().message()));
  REQUIRE(opened.has_value());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  REQUIRE(migrations->run(*opened).has_value());
  return std::move(*opened);
}

auto execute(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* raw{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto result = sqlite3_exec(raw, std::string(sql).c_str(), nullptr, nullptr, &message);
  INFO((message == nullptr ? "" : message));
  sqlite3_free(message);
  REQUIRE(result == SQLITE_OK);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
}

auto definition() -> centurion::store::workflow_definition {
  return {.id_                    = "019b0000-0000-7000-8000-000000000001",
          .name_                  = "interaction-test",
          .version_               = 1,
          .source_                = "return true\n",
          .source_sha256_         = std::string(64, 'a'),
          .lua_version_           = "5.5",
          .engine_version_        = "1",
          .capabilities_json_     = "{}",
          .default_policy_json_   = "{}",
          .origin_                = centurion::store::workflow_origin::builtin,
          .created_by_session_id_ = std::nullopt,
          .created_at_            = at()};
}

auto new_run() -> centurion::store::new_workflow_run {
  return {
      .id_                    = "019b0000-0000-7000-8000-000000000010",
      .definition_id_         = "019b0000-0000-7000-8000-000000000001",
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_ =
          R"json({"fingerprint":"d24089224555ab949ed213a246b50c55b29d3ebbd1a08bd7d70a84049abf5496","force_stop_grace_ms":5000,"graceful_shutdown_ms":30000,"idle_grace_ms":60000,"provenance":{"activity_concurrency":"defaults","attempt_ceiling":"defaults","evidence_bytes":"defaults","force_stop_grace":"defaults","graceful_shutdown":"defaults","idle_grace":"defaults","input_bytes":"defaults","result_bytes":"defaults","run_deadline":"defaults","startup_timeout":"defaults","token_limit":"defaults"},"startup_timeout_ms":30000,"version":1})json",
      .budget_snapshot_json_ =
          R"json({"activity_concurrency":4,"attempt_ceiling":16,"evidence_bytes":1048576,"input_bytes":1048576,"result_bytes":1048576,"run_deadline_ms":1800000})json",
      .auto_resume_          = true,
      .event_id_             = "019b0000-0000-7000-8000-000000000011",
      .correlation_id_       = "019b0000-0000-7000-8000-000000000012",
      .started_payload_json_ = "{}",
      .created_at_           = at(1)};
}

auto transition(centurion::store::run_status expected, centurion::store::run_status target, std::uint64_t sequence,
                std::string event_id, std::string event_type, std::int64_t offset) -> centurion::store::run_transition {
  return {.run_id_             = "019b0000-0000-7000-8000-000000000010",
          .expected_status_    = expected,
          .expected_sequence_  = sequence,
          .target_status_      = target,
          .result_json_        = std::nullopt,
          .error_json_         = std::nullopt,
          .event_id_           = std::move(event_id),
          .event_type_         = std::move(event_type),
          .command_key_        = std::nullopt,
          .activity_id_        = std::nullopt,
          .causation_event_id_ = std::nullopt,
          .correlation_id_     = "019b0000-0000-7000-8000-000000000012",
          .payload_json_       = "{}",
          .created_at_         = at(offset)};
}

auto approval(std::string id, std::string command, std::uint64_t sequence, std::int64_t offset) -> centurion::store::interaction {
  return {.id_                       = std::move(id),
          .run_id_                   = "019b0000-0000-7000-8000-000000000010",
          .command_key_              = std::move(command),
          .activity_id_              = std::nullopt,
          .session_id_               = std::nullopt,
          .interaction_version_      = 1,
          .type_                     = centurion::store::interaction_type::approval,
          .status_                   = centurion::store::interaction_status::pending,
          .prompt_                   = "Proceed?",
          .options_json_             = std::nullopt,
          .spec_json_                = R"json({"prompt":"Proceed?","type":"approval","version":1})json",
          .spec_sha256_              = "2bfad897a33d14f581146a66b1da6dd4a187255a5b95e2a19bd5a606b258b21d",
          .response_json_            = std::nullopt,
          .response_sha256_          = std::nullopt,
          .requested_event_sequence_ = sequence,
          .terminal_event_sequence_  = std::nullopt,
          .requested_at_             = at(offset),
          .resolved_at_              = std::nullopt,
          .expires_at_               = std::nullopt};
}

auto rpc(std::string request_id, char hash) -> centurion::store::rpc_request_identity {
  return {.principal_      = "principal:operator",
          .request_id_     = std::move(request_id),
          .api_version_    = "centurion.v1",
          .service_        = "centurion.v1.InteractionService",
          .method_         = "AnswerInteraction",
          .request_sha256_ = std::string(64, hash)};
}

} // namespace

TEST_CASE("interactions admit replay recover page answer and expire atomically", "[interaction][recovery][store][transaction]") {
  interaction_workspace                 workspace;
  auto                                  database = open_database(workspace.database_path());
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  REQUIRE(workflows.create_run(new_run()).has_value());
  REQUIRE(workflows
              .transition_run(transition(centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                                         "019b0000-0000-7000-8000-000000000020", "workflow.resumed", 2))
              .has_value());
  REQUIRE(workflows
              .transition_run(transition(centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                                         "019b0000-0000-7000-8000-000000000021", "workflow.running", 3))
              .has_value());
  execute(workspace.database_path(), R"sql(
INSERT INTO console_sessions (id, owner_principal, status, created_at, updated_at)
VALUES ('019b0000-0000-7000-8000-000000000080', 'principal:operator', 'open', 1, 1);
INSERT INTO console_entries (id, console_session_id, sequence, kind, content_json, created_at)
VALUES ('019b0000-0000-7000-8000-000000000081',
        '019b0000-0000-7000-8000-000000000080', 1, 'command_request', '{}', 1);
INSERT INTO console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
VALUES ('019b0000-0000-7000-8000-000000000080',
        '019b0000-0000-7000-8000-000000000010',
        '019b0000-0000-7000-8000-000000000081', 'workflow_command', 1);
)sql");

  centurion::store::interaction_repository interactions(database);
  auto                                     first = approval("019b0000-0000-7000-8000-000000000030", "approval-one", 4, 4);
  auto admitted = interactions.admit({.value_                       = first,
                                      .expected_event_sequence_     = 3,
                                      .expected_control_generation_ = 0,
                                      .event_id_                    = "019b0000-0000-7000-8000-000000000031",
                                      .correlation_id_              = "019b0000-0000-7000-8000-000000000012"});
  REQUIRE(admitted.has_value());
  CHECK_FALSE(admitted->replayed_);

  auto replay_value          = first;
  replay_value.id_           = "019b0000-0000-7000-8000-000000000039";
  replay_value.requested_at_ = at(99);
  auto replayed              = interactions.admit({.value_                       = replay_value,
                                                   .expected_event_sequence_     = 99,
                                                   .expected_control_generation_ = 99,
                                                   .event_id_                    = "019b0000-0000-7000-8000-000000000038",
                                                   .correlation_id_              = "019b0000-0000-7000-8000-000000000012"});
  REQUIRE(replayed.has_value());
  CHECK(replayed->replayed_);
  CHECK(replayed->value_.id_ == first.id_);

  auto recovered = interactions.pending_for_recovery(10);
  REQUIRE(recovered.has_value());
  REQUIRE(recovered->size() == 1U);
  CHECK(recovered->front().id_ == first.id_);
  auto page = interactions.page({.principal_          = "principal:operator",
                                 .console_session_id_ = "019b0000-0000-7000-8000-000000000080",
                                 .status_             = centurion::store::interaction_status::pending,
                                 .after_              = std::nullopt,
                                 .limit_              = 10});
  REQUIRE(page.has_value());
  REQUIRE(page->size() == 1U);
  CHECK(page->front().prompt_ == "Proceed?");
  auto beyond_end =
      interactions.page({.principal_          = "principal:operator",
                         .console_session_id_ = "019b0000-0000-7000-8000-000000000080",
                         .status_             = centurion::store::interaction_status::pending,
                         .after_ = centurion::store::interaction_cursor{.requested_at_ = first.requested_at_, .id_ = first.id_},
                         .limit_ = 10});
  REQUIRE_FALSE(beyond_end.has_value());
  CHECK(beyond_end.error().code() == centurion::store::error_code::invalid_data);
  auto hidden = interactions.page({.principal_          = "principal:other",
                                   .console_session_id_ = "019b0000-0000-7000-8000-000000000080",
                                   .status_             = centurion::store::interaction_status::pending,
                                   .after_              = std::nullopt,
                                   .limit_              = 10});
  REQUIRE(hidden.has_value());
  CHECK(hidden->empty());

  auto answered = interactions.answer({.console_session_id_ = "019b0000-0000-7000-8000-000000000080",
                                       .interaction_id_     = first.id_,
                                       .response_json_      = R"json("approve")json",
                                       .response_sha256_    = "6ef4cbc4f3f0a1af3187e96c208a6b7737cfa1cdfe40d84822a94d8d5eea0ac3",
                                       .expected_run_sequence_ = 4,
                                       .event_id_              = "019b0000-0000-7000-8000-000000000032",
                                       .correlation_id_        = "019b0000-0000-7000-8000-000000000012",
                                       .answered_at_           = at(4),
                                       .rpc_request_           = rpc("019b0000-0000-7000-8000-000000000090", 'b')});
  INFO((answered ? std::string_view{} : answered.error().message()));
  REQUIRE(answered.has_value());
  CHECK(answered->released_);
  CHECK(answered->run_event_sequence_ == 5U);

  auto achieved = interactions.answer({.console_session_id_ = "019b0000-0000-7000-8000-000000000080",
                                       .interaction_id_     = first.id_,
                                       .response_json_      = R"json("approve")json",
                                       .response_sha256_    = "6ef4cbc4f3f0a1af3187e96c208a6b7737cfa1cdfe40d84822a94d8d5eea0ac3",
                                       .expected_run_sequence_ = std::nullopt,
                                       .event_id_              = "019b0000-0000-7000-8000-000000000033",
                                       .correlation_id_        = "019b0000-0000-7000-8000-000000000012",
                                       .answered_at_           = at(5),
                                       .rpc_request_           = rpc("019b0000-0000-7000-8000-000000000091", 'c')});
  REQUIRE(achieved.has_value());
  CHECK(achieved->achieved_state_);

  REQUIRE(workflows
              .transition_run(transition(centurion::store::run_status::runnable, centurion::store::run_status::running, 5,
                                         "019b0000-0000-7000-8000-000000000040", "workflow.running", 6))
              .has_value());
  auto expiring           = approval("019b0000-0000-7000-8000-000000000041", "approval-two", 7, 7);
  expiring.expires_at_    = at(8);
  expiring.spec_json_     = R"json({"expires_at":1760000000008,"prompt":"Proceed?","type":"approval","version":1})json";
  expiring.spec_sha256_   = "5d111867c07ef8394ecd232e22aea66eb495cdf78f57be7841bd3cd0ee77f2ce";
  auto expiring_admission = interactions.admit({.value_                       = expiring,
                                                .expected_event_sequence_     = 6,
                                                .expected_control_generation_ = 0,
                                                .event_id_                    = "019b0000-0000-7000-8000-000000000042",
                                                .correlation_id_              = "019b0000-0000-7000-8000-000000000012"});
  REQUIRE(expiring_admission.has_value());
  auto expired = interactions.expire_due(at(8), 10, [](const centurion::store::interaction&, std::string_view) {
    return std::expected<std::string, centurion::store::error>{"019b0000-0000-7000-8000-000000000043"};
  });
  REQUIRE(expired.has_value());
  REQUIRE(expired->size() == 1U);
  CHECK(expired->front().status_ == centurion::store::interaction_status::expired);
  REQUIRE(interactions
              .expire_due(at(9), 10,
                          [](const centurion::store::interaction&, std::string_view) {
                            return std::expected<std::string, centurion::store::error>{"019b0000-0000-7000-8000-000000000044"};
                          })
              .value()
              .empty());

  REQUIRE(workflows
              .transition_run(transition(centurion::store::run_status::runnable, centurion::store::run_status::running, 8,
                                         "019b0000-0000-7000-8000-000000000050", "workflow.running", 10))
              .has_value());
  auto cancellable = approval("019b0000-0000-7000-8000-000000000051", "approval-three", 10, 11);
  REQUIRE(interactions
              .admit({.value_                       = cancellable,
                      .expected_event_sequence_     = 9,
                      .expected_control_generation_ = 0,
                      .event_id_                    = "019b0000-0000-7000-8000-000000000052",
                      .correlation_id_              = "019b0000-0000-7000-8000-000000000012"})
              .has_value());
  std::uint64_t                            event_counter = 60;
  centurion::store::run_control_repository controls(database);
  auto                                     cancelled =
      controls.control({.operation_               = centurion::store::run_control_operation::cancel,
                        .console_session_id_      = "019b0000-0000-7000-8000-000000000080",
                        .run_id_                  = "019b0000-0000-7000-8000-000000000010",
                        .expected_event_sequence_ = 10,
                        .correlation_id_          = "019b0000-0000-7000-8000-000000000012",
                        .reason_                  = "operator cancelled",
                        .requested_at_            = at(12),
                        .rpc_request_             = {.principal_      = "principal:operator",
                                                     .request_id_     = "019b0000-0000-7000-8000-000000000092",
                                                     .api_version_    = "centurion.v1",
                                                     .service_        = "centurion.v1.RunService",
                                                     .method_         = "CancelRun",
                                                     .request_sha256_ = std::string(64, 'e')},
                        .event_factory_ = [&event_counter](std::string_view, std::string_view, std::optional<std::string_view>,
                                                           std::uint64_t, std::uint64_t) {
                          ++event_counter;
                          return std::expected<centurion::store::run_control_event_values, centurion::store::error>{
                              {.id_ = std::format("019b0000-0000-7000-8000-{:012x}", event_counter), .payload_json_ = "{}"}};
                        }});
  INFO((cancelled ? std::string_view{} : cancelled.error().message()));
  REQUIRE(cancelled.has_value());
  auto cancelled_interaction = interactions.get(cancellable.id_);
  REQUIRE(cancelled_interaction.has_value());
  REQUIRE(cancelled_interaction->has_value());
  CHECK((**cancelled_interaction).status_ == centurion::store::interaction_status::cancelled);
  CHECK((**cancelled_interaction).terminal_event_sequence_ == 12U);
  CHECK(cancelled->run_.last_event_sequence_ == 13U);
}
