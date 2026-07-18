#include <catch2/catch_test_macros.hpp>
#include <sqlite3.h>

import centurion.store;
import std;

namespace {

using namespace std::chrono_literals;

constexpr std::string_view owner               = "centurion:test:turn-owner";
constexpr std::string_view console_turn_id     = "019f1000-0000-7000-8000-000000000005";
constexpr std::string_view context_id          = "019f1000-0000-7000-8000-000000000006";
constexpr std::string_view session_id          = "019f1000-0000-7000-8000-000000000007";
constexpr std::string_view turn_id             = "019f1000-0000-7000-8000-000000000008";
constexpr std::string_view input_checkpoint_id = "019f1000-0000-7000-8000-000000000009";
constexpr std::string_view empty_object_sha256 = "44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a";

class test_workspace {
  std::filesystem::path _path;

public:
  explicit test_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-turn-repository-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~test_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

auto open_database(const std::filesystem::path& path) -> centurion::store::database {
  auto database = centurion::store::database::open({.path_ = path});
  INFO((database ? std::string_view{} : database.error().message()));
  REQUIRE(database.has_value());
  return std::move(*database);
}

auto migrate(centurion::store::database& database) -> void {
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(database);
  INFO((applied ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
}

auto execute_raw(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto result = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  INFO((message == nullptr ? std::string_view{} : std::string_view(message)));
  sqlite3_free(message);
  REQUIRE(result == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
}

auto scalar(const std::filesystem::path& path, std::string_view sql) -> std::int64_t {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement{};
  REQUIRE(sqlite3_prepare_v2(connection, std::string(sql).c_str(), -1, &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto result = sqlite3_column_int64(statement, 0);
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return result;
}

auto seed_lineage(const std::filesystem::path& path) -> void {
  execute_raw(path, R"sql(
INSERT INTO workflow_definitions (
 id,name,version,source,source_sha256,lua_version,engine_version,
 capabilities_json,default_policy_json,origin,created_at)
VALUES ('019f1000-0000-7000-8000-000000000010','turn.repository.test',1,'return true',
 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa','5.5','1','{}','{}','builtin',1);
INSERT INTO console_sessions (id,owner_principal,status,created_at,updated_at)
VALUES ('019f1000-0000-7000-8000-000000000001','centurion:test:turn-owner','open',1,1);
INSERT INTO console_entries (id,console_session_id,sequence,kind,content_json,created_at)
VALUES ('019f1000-0000-7000-8000-000000000002','019f1000-0000-7000-8000-000000000001',1,'user_input','{}',2);
INSERT INTO workflow_runs (
 id,definition_id,root_run_id,status,input_json,policy_snapshot_json,budget_snapshot_json,auto_resume,created_at,updated_at)
VALUES ('019f1000-0000-7000-8000-000000000003','019f1000-0000-7000-8000-000000000010',
 '019f1000-0000-7000-8000-000000000003','running','{}','{}','{}',1,3,3);
INSERT INTO console_run_links (console_session_id,run_id,source_entry_id,relationship,created_at)
VALUES ('019f1000-0000-7000-8000-000000000001','019f1000-0000-7000-8000-000000000003',
 '019f1000-0000-7000-8000-000000000002','chat_turn',3);
INSERT INTO console_turns (
 id,console_session_id,input_entry_id,run_id,response_commit_key,terminal_notice_commit_key,status,created_at,updated_at)
VALUES ('019f1000-0000-7000-8000-000000000005','019f1000-0000-7000-8000-000000000001',
 '019f1000-0000-7000-8000-000000000002','019f1000-0000-7000-8000-000000000003','response','notice','running',3,3);
INSERT INTO activities (
 id,run_id,command_key,activity_type,effect_class,reconciliation_policy_json,late_result_policy_json,
 status,input_json,input_sha256,retry_policy_json,created_at)
VALUES ('019f1000-0000-7000-8000-000000000004','019f1000-0000-7000-8000-000000000003',
 'interactive.chat.turn.agent','agent.run','reconcilable','{}','{}','running','{}',
 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa','{}',4);
INSERT INTO agent_context_snapshots (
 id,context_kind,console_session_id,turn_id,run_id,activity_id,workflow_input_sha256,
 model_profile,compiler_name,compiler_version,tokenizer_version,maximum_entries,maximum_bytes,maximum_tokens,
 selected_entry_count,selected_bytes,selected_tokens,truncated,snapshot_sha256,created_at)
VALUES ('019f1000-0000-7000-8000-000000000006','interactive_turn','019f1000-0000-7000-8000-000000000001',
 '019f1000-0000-7000-8000-000000000005','019f1000-0000-7000-8000-000000000003',
 '019f1000-0000-7000-8000-000000000004',null,'test','compiler','1','1',8,4096,1024,1,2,1,0,
 'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb',5);
INSERT INTO agent_context_snapshot_entries (snapshot_id,ordinal,entry_id,sequence,kind,content_sha256)
VALUES ('019f1000-0000-7000-8000-000000000006',1,'019f1000-0000-7000-8000-000000000002',1,'user_input',
 '44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a');
INSERT INTO agent_sessions (
 id,run_id,activity_id,context_snapshot_id,model_profile,status,maximum_model_attempts,maximum_model_tokens,started_at)
VALUES ('019f1000-0000-7000-8000-000000000007','019f1000-0000-7000-8000-000000000003',
 '019f1000-0000-7000-8000-000000000004','019f1000-0000-7000-8000-000000000006','test','running',4,8192,6);
)sql");
}

auto seed_route(const std::filesystem::path& path) -> void {
  execute_raw(path, R"sql(
INSERT INTO model_registry_entries (
 id,provider,model,registry_generation,entry_version,endpoint_adapter,streaming_chat,tool_calls,structured_output,
 streaming_review,tool_calls_review,structured_output_review,context_limit,output_limit,priority,status,
 chat_support_status,interaction_mode,model_family,support_reason,seed_digest,created_at)
VALUES ('019f1000-0000-7000-8000-000000000020','provider','model','registry-1','entry-1','openai',1,0,0,
 'supported','not_reviewed','not_reviewed',8192,1024,1,'active','supported','text_chat','model','reviewed',
 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa',7);
INSERT INTO model_discovery_snapshots (
 id,source,status,catalog_digest,discovered_count,qualified_count,unqualified_count,started_at,completed_at)
VALUES ('019f1000-0000-7000-8000-000000000021','startup','succeeded',
 'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb',1,1,0,7,7);
INSERT INTO model_discovery_entries (snapshot_id,ordinal,provider,model,qualification_status,qualification_reason)
VALUES ('019f1000-0000-7000-8000-000000000021',1,'provider','model','qualified','qualified');
INSERT INTO model_route_generations (
 id,snapshot_id,registry_generation,qualification_version,qualification_set_digest,active,created_at,activated_at)
VALUES ('019f1000-0000-7000-8000-000000000022','019f1000-0000-7000-8000-000000000021','registry-1','1',
 'cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc',1,7,7);
INSERT INTO model_qualified_routes (
 generation_id,ordinal,registry_entry_id,discovery_entry_ordinal,provider,model,endpoint_adapter,qualification_hash)
VALUES ('019f1000-0000-7000-8000-000000000022',1,'019f1000-0000-7000-8000-000000000020',1,
 'provider','model','openai','dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd');
INSERT INTO console_model_selections (id,console_session_id,revision,mode,principal,created_at)
VALUES ('019f1000-0000-7000-8000-000000000023','019f1000-0000-7000-8000-000000000001',1,'auto',
 'centurion:test:turn-owner',7);
INSERT INTO console_turn_routing_snapshots (
 id,turn_id,selection_id,selection_revision,selection_mode,route_generation_id,routing_policy_version,
 candidate_set_digest,candidate_count,created_at)
VALUES ('019f1000-0000-7000-8000-000000000024','019f1000-0000-7000-8000-000000000005',
 '019f1000-0000-7000-8000-000000000023',1,'auto','019f1000-0000-7000-8000-000000000022','1',
 'eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee',1,7);
INSERT INTO console_turn_route_candidates (
 routing_snapshot_id,ordinal,qualified_route_generation_id,qualified_route_ordinal,registry_entry_id,provider,model,
 endpoint_adapter,registry_entry_version,registry_generation,discovery_snapshot_id,qualification_hash)
VALUES ('019f1000-0000-7000-8000-000000000024',1,'019f1000-0000-7000-8000-000000000022',1,
 '019f1000-0000-7000-8000-000000000020','provider','model','openai','entry-1','registry-1',
 '019f1000-0000-7000-8000-000000000021','dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd');
)sql");
}

auto checkpoint(std::string id, centurion::store::agent_turn_checkpoint_kind kind, std::vector<std::string> contexts = {})
    -> centurion::store::new_agent_turn_checkpoint {
  const std::vector<std::string> empty;
  return {.id_                      = std::move(id),
          .kind_                    = kind,
          .checkpoint_json_         = "{}",
          .content_sha256_          = std::string(empty_object_sha256),
          .source_reference_sha256_ = centurion::store::agent_turn_checkpoint_source_digest(contexts, empty, empty, empty),
          .context_references_      = std::move(contexts),
          .entry_references_        = {},
          .tool_call_references_    = {},
          .artifact_references_     = {},
          .remaining_budget_json_   = "{}",
          .created_at_              = centurion::store::timestamp(10ms)};
}

auto admission() -> centurion::store::new_agent_turn_admission {
  return {.id_                      = std::string(turn_id),
          .session_id_              = std::string(session_id),
          .console_turn_id_         = std::string(console_turn_id),
          .budget_json_             = "{}",
          .budget_sha256_           = std::string(empty_object_sha256),
          .run_control_generation_  = 0,
          .cancellation_generation_ = 0,
          .deadline_at_             = std::nullopt,
          .initial_checkpoint_ = checkpoint(std::string(input_checkpoint_id), centurion::store::agent_turn_checkpoint_kind::input,
                                            {std::string(context_id)}),
          .created_at_         = centurion::store::timestamp(10ms)};
}

} // namespace

TEST_CASE("generalized turn repository freezes one restart-safe aggregate", "[store][turn][SCN-1938]") {
  test_workspace workspace("aggregate");
  {
    auto database = open_database(workspace.database_path());
    migrate(database);
    seed_lineage(workspace.database_path());
    seed_route(workspace.database_path());
    centurion::store::agent_turn_repository turns(database);

    auto admitted = turns.admit(admission());
    INFO((admitted ? std::string_view{} : admitted.error().message()));
    REQUIRE(admitted.has_value());
    CHECK(admitted->ordinal_ == 1);
    CHECK(admitted->generation_ == 1);

    auto bad = checkpoint("019f1000-0000-7000-8000-000000000030", centurion::store::agent_turn_checkpoint_kind::handoff);
    bad.content_sha256_ = std::string(64, 'f');
    auto rejected       = turns.append_checkpoint(turn_id, 1, bad);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code() == centurion::store::error_code::invalid_data);
    CHECK(scalar(workspace.database_path(), "select count(*) from agent_turn_checkpoints") == 1);

    auto frozen = turns.freeze_model_attempt({
        .attempt_id_                       = "019f1000-0000-7000-8000-000000000031",
        .snapshot_id_                      = "019f1000-0000-7000-8000-000000000032",
        .turn_id_                          = std::string(turn_id),
        .expected_generation_              = 1,
        .expected_run_control_generation_  = 0,
        .expected_cancellation_generation_ = 0,
        .continuation_ordinal_             = 1,
        .provider_                         = "provider",
        .model_                            = "model",
        .endpoint_adapter_                 = "openai",
        .routing_reason_                   = centurion::store::model_routing_reason::initial,
        .provenance_                       = {.registry_entry_version_ = "entry-1",
                                              .registry_generation_    = "registry-1",
                                              .discovery_snapshot_id_  = "019f1000-0000-7000-8000-000000000021",
                                              .qualification_hash_     = std::string(64, 'd')},
        .routing_snapshot_id_              = "019f1000-0000-7000-8000-000000000024",
        .route_candidate_ordinal_          = 1,
        .input_checkpoint_id_              = std::string(input_checkpoint_id),
        .adapter_profile_                  = "openai-chat",
        .adapter_version_                  = "1",
        .adapter_sha256_                   = std::string(64, 'a'),
        .capabilities_json_                = "{}",
        .capabilities_sha256_              = std::string(empty_object_sha256),
        .prompt_compiler_version_          = "1",
        .tokenizer_version_                = "1",
        .tool_presentation_sha256_         = std::string(64, 'b'),
        .response_schema_sha256_           = std::string(64, 'c'),
        .identity_rules_json_              = "{}",
        .input_checkpoint_sha256_          = std::string(empty_object_sha256),
        .created_at_                       = centurion::store::timestamp(11ms),
    });
    INFO((frozen ? std::string_view{} : frozen.error().message()));
    REQUIRE(frozen.has_value());
    CHECK(frozen->adapter_snapshot_.attempt_id_ == frozen->attempt_.id_);

    auto next        = checkpoint("019f1000-0000-7000-8000-000000000033", centurion::store::agent_turn_checkpoint_kind::handoff,
                                  {std::string(context_id)});
    next.created_at_ = centurion::store::timestamp(12ms);
    auto appended    = turns.append_checkpoint(turn_id, 1, next);
    INFO((appended ? std::string_view{} : appended.error().message()));
    REQUIRE(appended.has_value());
    CHECK(appended->ordinal_ == 2);
  }

  auto                                    reopened = open_database(workspace.database_path());
  centurion::store::agent_turn_repository turns(reopened);
  auto                                    hidden = turns.inspect("centurion:test:foreign", turn_id);
  REQUIRE(hidden.has_value());
  CHECK_FALSE(hidden->has_value());
  auto aggregate = turns.inspect(owner, turn_id);
  INFO((aggregate ? std::string_view{} : aggregate.error().message()));
  REQUIRE(aggregate.has_value());
  REQUIRE(aggregate->has_value());
  CHECK((**aggregate).turn_.generation_ == 2);
  CHECK((**aggregate).checkpoints_.size() == 2);
  CHECK((**aggregate).attempts_.size() == 1);
}

TEST_CASE("concurrent terminal writers accept one generation-valid outcome", "[store][turn][SCN-1941]") {
  test_workspace workspace("terminal-race");
  {
    auto database = open_database(workspace.database_path());
    migrate(database);
    seed_lineage(workspace.database_path());
    centurion::store::agent_turn_repository turns(database);
    REQUIRE(turns.admit(admission()).has_value());
    auto pending = turns.transition({.turn_id_                          = std::string(turn_id),
                                     .expected_status_                  = centurion::store::agent_turn_status::prepared,
                                     .target_status_                    = centurion::store::agent_turn_status::model_pending,
                                     .expected_generation_              = 1,
                                     .expected_run_control_generation_  = 0,
                                     .expected_cancellation_generation_ = 0,
                                     .transitioned_at_                  = centurion::store::timestamp(11ms)});
    REQUIRE(pending.has_value());
  }

  std::atomic_int successes{};
  std::atomic_int conflicts{};
  auto            database_one = open_database(workspace.database_path());
  auto            database_two = open_database(workspace.database_path());
  const auto race = [&](centurion::store::database& database, centurion::store::agent_turn_status status, std::string failure) {
    centurion::store::agent_turn_repository      turns(database);
    centurion::store::agent_turn_terminal_commit request{
        .turn_id_                          = std::string(turn_id),
        .expected_status_                  = centurion::store::agent_turn_status::model_pending,
        .status_                           = status,
        .expected_generation_              = 2,
        .expected_run_control_generation_  = 0,
        .expected_cancellation_generation_ = 0,
        .accepted_response_sha256_         = status == centurion::store::agent_turn_status::response_complete
                                                 ? std::optional{std::string(empty_object_sha256)}
                                                 : std::nullopt,
        .accepted_response_ref_            = status == centurion::store::agent_turn_status::response_complete
                                                 ? std::optional{std::string("console-entry:response")}
                                                 : std::nullopt,
        .failure_class_                    = failure.empty() ? std::nullopt : std::optional{std::move(failure)},
        .completed_at_                     = centurion::store::timestamp(12ms),
    };
    auto result = turns.commit_terminal(request);
    if (result)
      ++successes;
    else if (result.error().code() == centurion::store::error_code::conflict)
      ++conflicts;
  };
  std::jthread complete([&] { race(database_one, centurion::store::agent_turn_status::response_complete, {}); });
  std::jthread cancel([&] { race(database_two, centurion::store::agent_turn_status::cancelled, "cancelled"); });
  complete.join();
  cancel.join();
  CHECK(successes.load() == 1);
  CHECK(conflicts.load() == 1);

  auto                                    database = open_database(workspace.database_path());
  centurion::store::agent_turn_repository turns(database);
  auto                                    aggregate = turns.inspect(owner, turn_id);
  REQUIRE(aggregate.has_value());
  REQUIRE(aggregate->has_value());
  CHECK((**aggregate).turn_.completed_at_.has_value());
  CHECK((**aggregate).turn_.generation_ == 3);
  auto stale = turns.transition({.turn_id_                          = std::string(turn_id),
                                 .expected_status_                  = centurion::store::agent_turn_status::model_pending,
                                 .target_status_                    = centurion::store::agent_turn_status::model_streaming,
                                 .expected_generation_              = 2,
                                 .expected_run_control_generation_  = 0,
                                 .expected_cancellation_generation_ = 0,
                                 .transitioned_at_                  = centurion::store::timestamp(13ms)});
  REQUIRE_FALSE(stale.has_value());
}
