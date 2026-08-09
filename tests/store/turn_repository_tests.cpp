/**
 * @file
 * @brief Verifies generalized turn, checkpoint, adapter, tool, and budget persistence.
 *
 * The suite exercises admission, immutable snapshots, lineage, dispatch evidence, ordered tool batches, terminal
 * single-assignment, recovery queries, authority revisions, and retention constraints.
 */
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <sqlite3.h>

import centurion.store;
import centurion.crypto;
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

class sqlite_trigger_fault {
  std::filesystem::path _path;
  std::string           _name;
  bool                  _armed{true};

public:
  sqlite_trigger_fault(std::filesystem::path path, std::string name, std::string_view trigger_sql)
      : _path(std::move(path)), _name(std::move(name)) {
    execute_raw(_path, trigger_sql);
  }

  ~sqlite_trigger_fault() {
    if (_armed) {
      execute_raw(_path, std::format("DROP TRIGGER {}", _name));
    }
  }

  sqlite_trigger_fault(const sqlite_trigger_fault&)                    = delete;
  auto operator=(const sqlite_trigger_fault&) -> sqlite_trigger_fault& = delete;

  auto disarm() -> void {
    execute_raw(_path, std::format("DROP TRIGGER {}", _name));
    _armed = false;
  }
};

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
INSERT INTO console_entries (id,console_session_id,sequence,kind,commit_key,content_json,created_at)
VALUES ('019f1000-0000-7000-8000-000000000060','019f1000-0000-7000-8000-000000000001',2,
 'assistant_output','response','{"answer":"accepted"}',4);
UPDATE console_turns
SET response_entry_id='019f1000-0000-7000-8000-000000000060',status='completed',updated_at=4,completed_at=4
WHERE id='019f1000-0000-7000-8000-000000000005';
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
 '019f1000-0000-7000-8000-000000000004',null,'test','compiler','1','1',8,4096,1024,1,93,24,0,
 '7f40ca82bcd23a2a8367d82debd45409dd254e11183afa926b625dba46fd57b9',5);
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
  const auto references      = std::format(R"json({{"artifacts":[],"context":["{}"],"entries":[],"tool_calls":[]}})json",
                                           contexts.empty() ? std::string_view(context_id) : std::string_view(contexts.front()));
  const auto predecessor_sha = kind == centurion::store::agent_turn_checkpoint_kind::input
                                   ? std::string{}
                                   : checkpoint(std::string(input_checkpoint_id),
                                                centurion::store::agent_turn_checkpoint_kind::input, {std::string(context_id)})
                                         .content_sha256_;
  const auto source_digest   = centurion::store::agent_turn_checkpoint_source_digest(contexts, empty, empty, empty);
  const auto checkpoint_json = [&] {
    switch (kind) {
    case centurion::store::agent_turn_checkpoint_kind::input:
      return std::format(
          R"json({{"context":{{"kind":"interactive_turn","snapshot_id":"{}","snapshot_sha256":"{}"}},"definition":{{"id":"019f1000-0000-7000-8000-000000000010","policy_sha256":"{}","version":1}},"record_version":2,"references":{},"remaining_budget":{{}},"routing":{{}},"tool":{{"snapshot_id":"019f1000-0000-7000-8000-000000000011","snapshot_sha256":"{}"}}}})json",
          context_id, "7f40ca82bcd23a2a8367d82debd45409dd254e11183afa926b625dba46fd57b9", empty_object_sha256, references,
          std::string(64, 'c'));
    case centurion::store::agent_turn_checkpoint_kind::tool_results:
      return std::format(
          R"json({{"predecessor":{{"content_sha256":"{}","id":"{}"}},"record_version":2,"references":{},"remaining_budget":{{}},"source_reference_sha256":"{}","tool_calls":[{{"arguments":{{}},"arguments_sha256":"{}","batch":1,"id":"019f1000-0000-7000-8000-000000000070","name":"workspace.read_file.v1","position":1,"status":"tool_succeeded","terminal":{{}},"terminal_sha256":"{}"}}]}})json",
          predecessor_sha, input_checkpoint_id, references, source_digest, empty_object_sha256, empty_object_sha256);
    case centurion::store::agent_turn_checkpoint_kind::handoff:
      return std::format(
          R"json({{"artifacts":[],"context":{{"payload":{{}},"snapshot_id":"{}","snapshot_sha256":"{}"}},"decisions":[],"entries":[],"predecessor":{{"content_sha256":"{}","id":"{}"}},"record_version":2,"references":{},"remaining_budget":{{}},"response_schema":null,"tool_calls":[]}})json",
          context_id, "7f40ca82bcd23a2a8367d82debd45409dd254e11183afa926b625dba46fd57b9", predecessor_sha, input_checkpoint_id,
          references);
    case centurion::store::agent_turn_checkpoint_kind::response:
      return std::format(
          R"json({{"predecessor":{{"content_sha256":"{}","id":"{}"}},"record_version":2,"references":{},"remaining_budget":{{}},"response":{{"content_sha256":"{}","reference":"console-entry:019f1000-0000-7000-8000-000000000060"}}}})json",
          predecessor_sha, input_checkpoint_id, references, empty_object_sha256);
    }
    std::unreachable();
  }();
  return {.id_                      = std::move(id),
          .kind_                    = kind,
          .checkpoint_json_         = checkpoint_json,
          .content_sha256_          = centurion::crypto::sha256_hex(checkpoint_json),
          .source_reference_sha256_ = source_digest,
          .context_references_      = std::move(contexts),
          .entry_references_        = {},
          .tool_call_references_    = {},
          .artifact_references_     = {},
          .remaining_budget_json_   = "{}",
          .created_at_              = centurion::store::timestamp(10ms)};
}

auto cited_checkpoint(std::string id, centurion::store::agent_turn_checkpoint_kind kind, std::vector<std::string> artifacts = {},
                      std::vector<std::string> tools = {}) -> centurion::store::new_agent_turn_checkpoint {
  const std::vector<std::string> contexts{std::string(context_id)};
  const std::vector<std::string> entries{"019f1000-0000-7000-8000-000000000002"};
  auto                           result = checkpoint(std::move(id), kind, contexts);
  result.source_reference_sha256_ = centurion::store::agent_turn_checkpoint_source_digest(contexts, entries, tools, artifacts);
  result.entry_references_        = entries;
  result.tool_call_references_    = std::move(tools);
  result.artifact_references_     = std::move(artifacts);
  if (kind == centurion::store::agent_turn_checkpoint_kind::tool_results) {
    std::string tool_references{"["};
    std::string tool_payload{"["};
    for (std::size_t index = 0; index < result.tool_call_references_.size(); ++index) {
      if (index != 0U) {
        tool_references += ',';
        tool_payload += ',';
      }
      tool_references += std::format("\"{}\"", result.tool_call_references_[index]);
      tool_payload += std::format(
          R"json({{"arguments":{{"offset":0,"path":"README.md"}},"arguments_sha256":"2cbedfd179cca92485fba6bfbda73ca801d6014f4bcd15b82a5dd50d315949a5","batch":1,"id":"{}","name":"workspace.read_file.v1","position":{},"status":"tool_succeeded","terminal":{{"value":"accepted"}},"terminal_sha256":"668546e4807ba8f45b1f863a9ad662351165d97fdc759262936206be6a5933e2"}})json",
          result.tool_call_references_[index], index + 1U);
    }
    tool_references += ']';
    tool_payload += ']';
    std::string artifact_references{"["};
    for (std::size_t index = 0; index < result.artifact_references_.size(); ++index) {
      if (index != 0U)
        artifact_references += ',';
      artifact_references += std::format("\"{}\"", result.artifact_references_[index]);
    }
    artifact_references += ']';
    result.checkpoint_json_ = std::format(
        R"json({{"predecessor":{{"content_sha256":"{}","id":"{}"}},"record_version":2,"references":{{"artifacts":{},"context":["{}"],"entries":["{}"],"tool_calls":{}}},"remaining_budget":{{}},"source_reference_sha256":"{}","tool_calls":{}}})json",
        checkpoint(std::string(input_checkpoint_id), centurion::store::agent_turn_checkpoint_kind::input,
                   {std::string(context_id)})
            .content_sha256_,
        input_checkpoint_id, artifact_references, context_id, entries.front(), tool_references, result.source_reference_sha256_,
        tool_payload);
    result.content_sha256_ = centurion::crypto::sha256_hex(result.checkpoint_json_);
  }
  return result;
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

auto freeze_request() -> centurion::store::freeze_model_attempt_adapter_request {
  return {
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
      .adapter_manifest_json_            = "{}",
      .adapter_sha256_                   = std::string(empty_object_sha256),
      .capabilities_json_                = "{}",
      .capabilities_sha256_              = std::string(empty_object_sha256),
      .prompt_compiler_version_          = "1",
      .tokenizer_version_                = "1",
      .tool_presentation_json_           = "{}",
      .tool_presentation_sha256_         = std::string(empty_object_sha256),
      .response_schema_json_             = R"json({"type":"object"})json",
      .response_schema_sha256_           = "a2c799262a3ce3c19ef5cdd983bf3d12b43ab3c426227091b909dcb7054738c0",
      .identity_rules_json_              = "{}",
      .identity_rules_sha256_            = std::string(empty_object_sha256),
      .input_checkpoint_sha256_          = admission().initial_checkpoint_.content_sha256_,
      .created_at_                       = centurion::store::timestamp(11ms),
  };
}

auto freeze_test_attempt(centurion::store::agent_turn_repository& turns)
    -> std::expected<centurion::store::frozen_model_attempt, centurion::store::error> {
  return turns.freeze_model_attempt(freeze_request());
}

} // namespace

TEST_CASE("portable handoff contains only cited accepted authority", "[store][turn][handoff][SCN-1942][SCN-1943]") {
  test_workspace workspace("portable-handoff");
  auto           database = open_database(workspace.database_path());
  migrate(database);
  seed_lineage(workspace.database_path());
  seed_route(workspace.database_path());
  centurion::store::agent_turn_repository turns(database);
  REQUIRE(turns.admit(admission()).has_value());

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
      .adapter_manifest_json_            = "{}",
      .adapter_sha256_                   = std::string(empty_object_sha256),
      .capabilities_json_                = "{}",
      .capabilities_sha256_              = std::string(empty_object_sha256),
      .prompt_compiler_version_          = "1",
      .tokenizer_version_                = "1",
      .tool_presentation_json_           = "{}",
      .tool_presentation_sha256_         = std::string(empty_object_sha256),
      .response_schema_json_             = R"json({"type":"object"})json",
      .response_schema_sha256_           = "a2c799262a3ce3c19ef5cdd983bf3d12b43ab3c426227091b909dcb7054738c0",
      .identity_rules_json_              = "{}",
      .identity_rules_sha256_            = std::string(empty_object_sha256),
      .input_checkpoint_sha256_          = admission().initial_checkpoint_.content_sha256_,
      .created_at_                       = centurion::store::timestamp(11ms),
  });
  REQUIRE(frozen.has_value());

  execute_raw(workspace.database_path(), R"sql(
INSERT INTO workspaces (
 id,kind,workspace_key,canonical_host_path,canonical_daemon_path,mount_mode,registration_mode,status,created_at,updated_at)
VALUES ('019f1000-0000-7000-8000-000000000050','registered_root','handoff-workspace','/tmp/handoff','/tmp/handoff',
 'read_only','host_native','active',8,8);
INSERT INTO workspace_grants (id,workspace_id,principal,scopes_json,status,created_at)
VALUES ('019f1000-0000-7000-8000-000000000051','019f1000-0000-7000-8000-000000000050',
 'centurion:test:turn-owner','["filesystem.workspace.read"]','active',8);
INSERT INTO tool_definitions (
 id,name,version,effect_class,capability,arguments_schema_json,result_schema_json,
 implementation_version,definition_sha256,limits_json,created_at)
VALUES ('019e0000-0000-7000-8000-000000000001','workspace.read_file.v1',1,'idempotent_read',
 'filesystem.workspace.read','{}','{}','1',
 '0f8c2b74f6bf751b40a81c8e1251b30004fe17d0c06f0fadcb671cbc28099874','{}',8);
INSERT INTO agent_tool_snapshots (
 id,session_id,workspace_id,workspace_revision,workspace_grant_id,grant_revision,limits_json,snapshot_sha256,created_at)
VALUES ('019f1000-0000-7000-8000-000000000052','019f1000-0000-7000-8000-000000000007',
 '019f1000-0000-7000-8000-000000000050',1,'019f1000-0000-7000-8000-000000000051',1,'{}',
 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa',9);
INSERT INTO agent_tool_snapshot_entries (snapshot_id,ordinal,tool_definition_id,definition_sha256)
VALUES ('019f1000-0000-7000-8000-000000000052',1,'019e0000-0000-7000-8000-000000000001',
 '0f8c2b74f6bf751b40a81c8e1251b30004fe17d0c06f0fadcb671cbc28099874');
INSERT INTO tool_calls (
 id,session_id,model_attempt_id,call_key,tool_definition_id,tool_snapshot_id,tool_name,
 workspace_id,workspace_revision,workspace_grant_id,grant_revision,effect_class,capability,status,
 arguments_json,arguments_sha256,generation,provider_call_id,dispatch_evidence_json,result_json,result_sha256,
 authorization_json,reconciliation_policy_json,started_at,completed_at,
 record_version,turn_id,input_checkpoint_id,batch_ordinal,batch_position)
VALUES ('019f1000-0000-7000-8000-000000000053','019f1000-0000-7000-8000-000000000007',
 '019f1000-0000-7000-8000-000000000031','portable-call','019e0000-0000-7000-8000-000000000001',
 '019f1000-0000-7000-8000-000000000052','workspace.read_file.v1',
 '019f1000-0000-7000-8000-000000000050',1,'019f1000-0000-7000-8000-000000000051',1,
 'idempotent_read','filesystem.workspace.read','tool_succeeded','{"offset":0,"path":"README.md"}',
 '2cbedfd179cca92485fba6bfbda73ca801d6014f4bcd15b82a5dd50d315949a5',1,'provider-private-call',
 '{"raw_provider_error":"must-not-port"}','{"value":"accepted"}',
 '668546e4807ba8f45b1f863a9ad662351165d97fdc759262936206be6a5933e2',
 '{"capability":"filesystem.workspace.read"}','{}',10,11,2,'019f1000-0000-7000-8000-000000000008',
 '019f1000-0000-7000-8000-000000000009',1,1);
INSERT INTO tool_calls (
 id,session_id,model_attempt_id,call_key,tool_definition_id,tool_snapshot_id,tool_name,
 workspace_id,workspace_revision,workspace_grant_id,grant_revision,effect_class,capability,status,
 arguments_json,arguments_sha256,generation,provider_call_id,dispatch_evidence_json,result_json,result_sha256,
 authorization_json,reconciliation_policy_json,started_at,completed_at,
 record_version,turn_id,input_checkpoint_id,batch_ordinal,batch_position)
VALUES ('019f1000-0000-7000-8000-000000000054','019f1000-0000-7000-8000-000000000007',
 '019f1000-0000-7000-8000-000000000031','portable-allow-call','019e0000-0000-7000-8000-000000000001',
 '019f1000-0000-7000-8000-000000000052','workspace.read_file.v1',
 '019f1000-0000-7000-8000-000000000050',1,'019f1000-0000-7000-8000-000000000051',1,
 'idempotent_read','filesystem.workspace.read','tool_succeeded','{"offset":0,"path":"README.md"}',
 '2cbedfd179cca92485fba6bfbda73ca801d6014f4bcd15b82a5dd50d315949a5',1,'provider-private-allow-call',
 '{"raw_provider_error":"must-not-port"}','{"value":"accepted"}',
 '668546e4807ba8f45b1f863a9ad662351165d97fdc759262936206be6a5933e2',
 '{"decision":"allow"}','{}',10,11,2,'019f1000-0000-7000-8000-000000000008',
 '019f1000-0000-7000-8000-000000000009',1,2);
INSERT INTO artifacts (
 id,run_id,session_id,kind,title,storage_uri,content_sha256,byte_size,media_type,
 storage_class,chunk_size,inline_content,metadata_json,created_at)
VALUES (
 '019f1000-0000-7000-8000-000000000040','019f1000-0000-7000-8000-000000000003',
 '019f1000-0000-7000-8000-000000000007','text','accepted artifact','secret://never-port',
 '2689367b205c16ce32ed4200942b8b8b1e262dfc70d9bc9fbc77c49699a4f1df',2,'text/plain',
 'inline',1024,'ok','{"secret":"never-port"}',11);
)sql");
  auto accepted = cited_checkpoint(
      "019f1000-0000-7000-8000-000000000041", centurion::store::agent_turn_checkpoint_kind::tool_results,
      {"019f1000-0000-7000-8000-000000000040"}, {"019f1000-0000-7000-8000-000000000053", "019f1000-0000-7000-8000-000000000054"});
  accepted.created_at_ = centurion::store::timestamp(11ms);
  REQUIRE(turns
              .append_checkpoint({.turn_id_                          = std::string(turn_id),
                                  .expected_generation_              = 1,
                                  .expected_run_control_generation_  = 0,
                                  .expected_cancellation_generation_ = 0,
                                  .checkpoint_                       = accepted})
              .has_value());

  const auto request = centurion::store::compile_agent_turn_handoff_request{
      .principal_           = std::string(owner),
      .turn_id_             = std::string(turn_id),
      .input_checkpoint_id_ = accepted.id_,
      .checkpoint_id_       = "019f1000-0000-7000-8000-000000000042",
      .expected_generation_ = 2,
      .created_at_          = centurion::store::timestamp(12ms),
  };
  auto compiled = turns.compile_handoff(request);
  INFO((compiled ? std::string_view{} : compiled.error().message()));
  REQUIRE(compiled.has_value());
  CHECK(compiled->checkpoint_json_.contains(R"json("content":{})json"));
  CHECK(compiled->checkpoint_json_.contains("accepted artifact"));
  CHECK(compiled->checkpoint_json_.contains(R"json("terminal":{"value":"accepted"})json"));
  CHECK(compiled->checkpoint_json_.contains("019f1000-0000-7000-8000-000000000053"));
  CHECK(compiled->checkpoint_json_.contains("019f1000-0000-7000-8000-000000000054"));
  CHECK(compiled->checkpoint_json_.contains("2689367b205c16ce32ed4200942b8b8b1e262dfc70d9bc9fbc77c49699a4f1df"));
  CHECK_FALSE(compiled->checkpoint_json_.contains("secret://never-port"));
  CHECK_FALSE(compiled->checkpoint_json_.contains("never-port"));
  CHECK_FALSE(compiled->checkpoint_json_.contains("raw_provider_error"));
  CHECK_FALSE(compiled->checkpoint_json_.contains("provider-private-call"));
  CHECK(compiled->remaining_budget_json_ == "{}");
  CHECK(compiled->source_reference_sha256_ == accepted.source_reference_sha256_);
  CHECK(compiled->checkpoint_json_.contains(
      R"json("response_schema":{"schema":{"type":"object"},"sha256":"a2c799262a3ce3c19ef5cdd983bf3d12b43ab3c426227091b909dcb7054738c0","snapshot_id":"019f1000-0000-7000-8000-000000000032"})json"));

  auto       detached_artifact = *compiled;
  const auto title             = detached_artifact.checkpoint_json_.find("accepted artifact");
  REQUIRE(title != std::string::npos);
  detached_artifact.checkpoint_json_.replace(title, std::string_view("accepted artifact").size(), "detached artifact");
  detached_artifact.content_sha256_ = centurion::crypto::sha256_hex(detached_artifact.checkpoint_json_);
  auto detached_result              = turns.append_checkpoint({.turn_id_                          = std::string(turn_id),
                                                               .expected_generation_              = 2,
                                                               .expected_run_control_generation_  = 0,
                                                               .expected_cancellation_generation_ = 0,
                                                               .checkpoint_                       = detached_artifact});
  REQUIRE_FALSE(detached_result.has_value());
  CHECK(detached_result.error().code() == centurion::store::error_code::conflict);

  auto       mismatched_schema = *compiled;
  const auto schema_type       = mismatched_schema.checkpoint_json_.find(R"json("type":"object")json");
  REQUIRE(schema_type != std::string::npos);
  mismatched_schema.checkpoint_json_.replace(schema_type, std::string_view(R"json("type":"object")json").size(),
                                             R"json("type":"array")json");
  mismatched_schema.content_sha256_ = centurion::crypto::sha256_hex(mismatched_schema.checkpoint_json_);
  auto schema_result                = turns.append_checkpoint({.turn_id_                          = std::string(turn_id),
                                                               .expected_generation_              = 2,
                                                               .expected_run_control_generation_  = 0,
                                                               .expected_cancellation_generation_ = 0,
                                                               .checkpoint_                       = mismatched_schema});
  REQUIRE_FALSE(schema_result.has_value());
  CHECK(schema_result.error().code() == centurion::store::error_code::conflict);

  auto replay_request           = request;
  replay_request.checkpoint_id_ = "019f1000-0000-7000-8000-000000000043";
  replay_request.created_at_    = centurion::store::timestamp(13ms);
  auto replay                   = turns.compile_handoff(replay_request);
  REQUIRE(replay.has_value());
  CHECK(replay->checkpoint_json_ == compiled->checkpoint_json_);
  CHECK(replay->content_sha256_ == compiled->content_sha256_);
  CHECK(replay->source_reference_sha256_ == compiled->source_reference_sha256_);
  REQUIRE(turns
              .append_checkpoint({.turn_id_                          = std::string(turn_id),
                                  .expected_generation_              = 2,
                                  .expected_run_control_generation_  = 0,
                                  .expected_cancellation_generation_ = 0,
                                  .checkpoint_                       = *compiled})
              .has_value());

  REQUIRE(database.close().has_value());
  auto                                    reopened = open_database(workspace.database_path());
  centurion::store::agent_turn_repository recovered(reopened);
  auto                                    after_restart = recovered.compile_handoff({
      .principal_           = std::string(owner),
      .turn_id_             = std::string(turn_id),
      .input_checkpoint_id_ = compiled->id_,
      .checkpoint_id_       = "019f1000-0000-7000-8000-000000000047",
      .expected_generation_ = 3,
      .created_at_          = centurion::store::timestamp(14ms),
  });
  INFO((after_restart ? std::string_view{} : after_restart.error().message()));
  REQUIRE(after_restart.has_value());
  CHECK(after_restart->checkpoint_json_.contains(R"json("terminal":{"value":"accepted"})json"));
  CHECK(after_restart->checkpoint_json_.contains(R"json("schema":{"type":"object"})json"));
  CHECK(after_restart->checkpoint_json_.contains("668546e4807ba8f45b1f863a9ad662351165d97fdc759262936206be6a5933e2"));
  CHECK_FALSE(after_restart->checkpoint_json_.contains("raw_provider_error"));

  execute_raw(workspace.database_path(), R"sql(
DROP TRIGGER tool_calls_frozen_fields_are_immutable;
UPDATE tool_calls
SET authorization_json = '{"capability":"filesystem.workspace.read","decision":"deny"}'
WHERE id = '019f1000-0000-7000-8000-000000000053';
)sql");
  auto denied = recovered.compile_handoff({
      .principal_           = std::string(owner),
      .turn_id_             = std::string(turn_id),
      .input_checkpoint_id_ = compiled->id_,
      .checkpoint_id_       = "019f1000-0000-7000-8000-000000000048",
      .expected_generation_ = 3,
      .created_at_          = centurion::store::timestamp(15ms),
  });
  REQUIRE_FALSE(denied.has_value());
  CHECK(denied.error().code() == centurion::store::error_code::conflict);
  CHECK(denied.error().message() == "handoff tool authority failed integrity or ordering validation");
}

TEST_CASE("portable handoff fails closed on corrupted checkpoint authority", "[store][turn][handoff][SCN-1943]") {
  test_workspace workspace("corrupt-handoff");
  auto           database = open_database(workspace.database_path());
  migrate(database);
  seed_lineage(workspace.database_path());
  centurion::store::agent_turn_repository turns(database);
  REQUIRE(turns.admit(admission()).has_value());
  execute_raw(workspace.database_path(), R"sql(
DROP TRIGGER agent_turn_checkpoints_are_immutable;
UPDATE agent_turn_checkpoints SET checkpoint_json = '{"partial_delta":"must-not-port"}'
WHERE id = '019f1000-0000-7000-8000-000000000009';
)sql");

  auto corrupted = turns.compile_handoff({
      .principal_           = std::string(owner),
      .turn_id_             = std::string(turn_id),
      .input_checkpoint_id_ = std::string(input_checkpoint_id),
      .checkpoint_id_       = "019f1000-0000-7000-8000-000000000044",
      .expected_generation_ = 1,
      .created_at_          = centurion::store::timestamp(12ms),
  });
  REQUIRE_FALSE(corrupted.has_value());
  CHECK(corrupted.error().code() == centurion::store::error_code::conflict);
  CHECK(corrupted.error().message().size() <= 128U);
  CHECK(scalar(workspace.database_path(), "select count(*) from agent_turn_checkpoints") == 1);

  auto hidden = turns.compile_handoff({
      .principal_           = "centurion:test:foreign",
      .turn_id_             = std::string(turn_id),
      .input_checkpoint_id_ = std::string(input_checkpoint_id),
      .checkpoint_id_       = "019f1000-0000-7000-8000-000000000045",
      .expected_generation_ = 1,
      .created_at_          = centurion::store::timestamp(12ms),
  });
  REQUIRE_FALSE(hidden.has_value());
  CHECK(hidden.error().message().size() <= 128U);
}

TEST_CASE("portable handoff fails closed on corrupted adapter provenance", "[store][turn][handoff][SCN-1943]") {
  test_workspace workspace("corrupt-handoff-adapter");
  auto           database = open_database(workspace.database_path());
  migrate(database);
  seed_lineage(workspace.database_path());
  seed_route(workspace.database_path());
  centurion::store::agent_turn_repository turns(database);
  REQUIRE(turns.admit(admission()).has_value());
  REQUIRE(freeze_test_attempt(turns).has_value());
  execute_raw(workspace.database_path(), R"sql(
DROP TRIGGER model_attempt_adapter_snapshots_are_immutable;
UPDATE model_attempt_adapter_snapshots SET capabilities_json = '{"changed":true}'
WHERE id = '019f1000-0000-7000-8000-000000000032';
)sql");

  auto corrupted = turns.compile_handoff({
      .principal_           = std::string(owner),
      .turn_id_             = std::string(turn_id),
      .input_checkpoint_id_ = std::string(input_checkpoint_id),
      .checkpoint_id_       = "019f1000-0000-7000-8000-000000000046",
      .expected_generation_ = 1,
      .created_at_          = centurion::store::timestamp(12ms),
  });
  REQUIRE_FALSE(corrupted.has_value());
  CHECK(corrupted.error().code() == centurion::store::error_code::conflict);
  CHECK(corrupted.error().message().size() <= 128U);
  CHECK(scalar(workspace.database_path(), "select count(*) from agent_turn_checkpoints") == 1);
}

TEST_CASE("generalized adapter freeze binds exact canonical response schema", "[store][turn][adapter][SCN-1943]") {
  test_workspace workspace("adapter-response-schema-validation");
  auto           database = open_database(workspace.database_path());
  migrate(database);
  seed_lineage(workspace.database_path());
  seed_route(workspace.database_path());
  centurion::store::agent_turn_repository turns(database);
  REQUIRE(turns.admit(admission()).has_value());

  auto arbitrary_digest                    = freeze_request();
  arbitrary_digest.response_schema_sha256_ = std::string(64, 'c');
  auto mismatched                          = turns.freeze_model_attempt(arbitrary_digest);
  REQUIRE_FALSE(mismatched.has_value());
  CHECK(mismatched.error().code() == centurion::store::error_code::invalid_data);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempt_adapter_snapshots") == 0);

  auto noncanonical                    = freeze_request();
  noncanonical.response_schema_json_   = R"json({ "type": "object" })json";
  noncanonical.response_schema_sha256_ = centurion::crypto::sha256_hex(noncanonical.response_schema_json_);
  auto malformed                       = turns.freeze_model_attempt(noncanonical);
  REQUIRE_FALSE(malformed.has_value());
  CHECK(malformed.error().code() == centurion::store::error_code::invalid_data);

  auto oversized                    = freeze_request();
  oversized.response_schema_json_   = std::format(R"json({{"value":"{}"}})json", std::string(131072U, 'x'));
  oversized.response_schema_sha256_ = centurion::crypto::sha256_hex(oversized.response_schema_json_);
  auto too_large                    = turns.freeze_model_attempt(oversized);
  REQUIRE_FALSE(too_large.has_value());
  CHECK(too_large.error().code() == centurion::store::error_code::invalid_data);
}

TEST_CASE("generalized turn repository freezes one restart-safe owner-authorized aggregate",
          "[store][turn][SCN-1938][SCN-1951]") {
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
    auto rejected       = turns.append_checkpoint({.turn_id_                          = std::string(turn_id),
                                                   .expected_generation_              = 1,
                                                   .expected_run_control_generation_  = 0,
                                                   .expected_cancellation_generation_ = 0,
                                                   .checkpoint_                       = bad});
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
        .adapter_manifest_json_            = "{}",
        .adapter_sha256_                   = std::string(empty_object_sha256),
        .capabilities_json_                = "{}",
        .capabilities_sha256_              = std::string(empty_object_sha256),
        .prompt_compiler_version_          = "1",
        .tokenizer_version_                = "1",
        .tool_presentation_json_           = "{}",
        .tool_presentation_sha256_         = std::string(empty_object_sha256),
        .response_schema_json_             = R"json({"type":"object"})json",
        .response_schema_sha256_           = "a2c799262a3ce3c19ef5cdd983bf3d12b43ab3c426227091b909dcb7054738c0",
        .identity_rules_json_              = "{}",
        .identity_rules_sha256_            = std::string(empty_object_sha256),
        .input_checkpoint_sha256_          = admission().initial_checkpoint_.content_sha256_,
        .created_at_                       = centurion::store::timestamp(11ms),
    });
    INFO((frozen ? std::string_view{} : frozen.error().message()));
    REQUIRE(frozen.has_value());
    CHECK(frozen->adapter_snapshot_.attempt_id_ == frozen->attempt_.id_);

    auto       next   = checkpoint("019f1000-0000-7000-8000-000000000033", centurion::store::agent_turn_checkpoint_kind::handoff,
                                   {std::string(context_id)});
    const auto schema = next.checkpoint_json_.find(R"json("response_schema":null)json");
    REQUIRE(schema != std::string::npos);
    next.checkpoint_json_.replace(
        schema, std::string_view{R"json("response_schema":null)json"}.size(),
        R"json("response_schema":{"schema":{"type":"object"},"sha256":"a2c799262a3ce3c19ef5cdd983bf3d12b43ab3c426227091b909dcb7054738c0","snapshot_id":"019f1000-0000-7000-8000-000000000032"})json");
    next.content_sha256_ = centurion::crypto::sha256_hex(next.checkpoint_json_);
    next.created_at_     = centurion::store::timestamp(12ms);
    auto appended        = turns.append_checkpoint({.turn_id_                          = std::string(turn_id),
                                                    .expected_generation_              = 1,
                                                    .expected_run_control_generation_  = 0,
                                                    .expected_cancellation_generation_ = 0,
                                                    .checkpoint_                       = next});
    INFO((appended ? std::string_view{} : appended.error().message()));
    REQUIRE(appended.has_value());
    CHECK(appended->ordinal_ == 2);
  }

  auto                                    reopened = open_database(workspace.database_path());
  centurion::store::agent_turn_repository turns(reopened);
  auto                                    hidden = turns.inspect("centurion:test:foreign", turn_id);
  REQUIRE(hidden.has_value());
  CHECK_FALSE(hidden->has_value());
  auto wrong_console = turns.inspect(owner, turn_id, "019f1000-0000-7000-8000-000000000099");
  REQUIRE(wrong_console.has_value());
  CHECK_FALSE(wrong_console->has_value());
  auto aggregate = turns.inspect(owner, turn_id, "019f1000-0000-7000-8000-000000000001");
  INFO((aggregate ? std::string_view{} : aggregate.error().message()));
  REQUIRE(aggregate.has_value());
  REQUIRE(aggregate->has_value());
  CHECK((**aggregate).turn_.generation_ == 2);
  CHECK((**aggregate).checkpoints_.size() == 2);
  CHECK((**aggregate).attempts_.size() == 1);
}

TEST_CASE("generalized turn commit-boundary faults roll back and retry after reopen",
          "[store][turn][transaction][fault-matrix][recovery][SCN-1940]") {
  SECTION("turn admission never exposes a turn without its input checkpoint") {
    test_workspace workspace("fault-admission");
    auto           database = open_database(workspace.database_path());
    migrate(database);
    seed_lineage(workspace.database_path());
    centurion::store::agent_turn_repository turns(database);
    sqlite_trigger_fault                    fault(workspace.database_path(), "fault_initial_checkpoint", R"sql(
CREATE TRIGGER fault_initial_checkpoint BEFORE INSERT ON agent_turn_checkpoints
BEGIN SELECT raise(abort, 'injected initial checkpoint fault'); END
)sql");

    REQUIRE_FALSE(turns.admit(admission()).has_value());
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM agent_turns") == 0);
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM agent_turn_checkpoints") == 0);
    fault.disarm();
    REQUIRE(database.close().has_value());
    auto                                    reopened = open_database(workspace.database_path());
    centurion::store::agent_turn_repository recovered(reopened);
    REQUIRE(recovered.admit(admission()).has_value());
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM agent_turns") == 1);
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM agent_turn_checkpoints") == 1);
  }

  SECTION("checkpoint append never advances only one side of the accepted boundary") {
    test_workspace workspace("fault-checkpoint");
    auto           database = open_database(workspace.database_path());
    migrate(database);
    seed_lineage(workspace.database_path());
    centurion::store::agent_turn_repository turns(database);
    REQUIRE(turns.admit(admission()).has_value());
    auto next = checkpoint("019f1000-0000-7000-8000-000000000034", centurion::store::agent_turn_checkpoint_kind::handoff,
                           {std::string(context_id)});
    sqlite_trigger_fault fault(workspace.database_path(), "fault_checkpoint_pointer", R"sql(
CREATE TRIGGER fault_checkpoint_pointer BEFORE UPDATE OF current_checkpoint_id ON agent_turns
BEGIN SELECT raise(abort, 'injected checkpoint pointer fault'); END
)sql");

    REQUIRE_FALSE(turns
                      .append_checkpoint({.turn_id_                          = std::string(turn_id),
                                          .expected_generation_              = 1,
                                          .expected_run_control_generation_  = 0,
                                          .expected_cancellation_generation_ = 0,
                                          .checkpoint_                       = next})
                      .has_value());
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM agent_turn_checkpoints") == 1);
    CHECK(scalar(workspace.database_path(),
                 "SELECT generation FROM agent_turns WHERE id = '019f1000-0000-7000-8000-000000000008'") == 1);
    fault.disarm();
    REQUIRE(database.close().has_value());
    auto                                    reopened = open_database(workspace.database_path());
    centurion::store::agent_turn_repository recovered(reopened);
    REQUIRE(recovered
                .append_checkpoint({.turn_id_                          = std::string(turn_id),
                                    .expected_generation_              = 1,
                                    .expected_run_control_generation_  = 0,
                                    .expected_cancellation_generation_ = 0,
                                    .checkpoint_                       = next})
                .has_value());
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM agent_turn_checkpoints") == 2);
  }

  SECTION("attempt freeze never exposes an attempt without its executable adapter snapshot") {
    test_workspace workspace("fault-adapter");
    auto           database = open_database(workspace.database_path());
    migrate(database);
    seed_lineage(workspace.database_path());
    seed_route(workspace.database_path());
    centurion::store::agent_turn_repository turns(database);
    REQUIRE(turns.admit(admission()).has_value());
    sqlite_trigger_fault fault(workspace.database_path(), "fault_adapter_snapshot", R"sql(
CREATE TRIGGER fault_adapter_snapshot BEFORE INSERT ON model_attempt_adapter_snapshots
BEGIN SELECT raise(abort, 'injected adapter snapshot fault'); END
)sql");

    REQUIRE_FALSE(turns.freeze_model_attempt(freeze_request()).has_value());
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempts") == 0);
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempt_adapter_snapshots") == 0);
    fault.disarm();
    REQUIRE(database.close().has_value());
    auto                                    reopened = open_database(workspace.database_path());
    centurion::store::agent_turn_repository recovered(reopened);
    REQUIRE(recovered.freeze_model_attempt(freeze_request()).has_value());
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempts") == 1);
    CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempt_adapter_snapshots") == 1);
  }
}

TEST_CASE("turn transition and terminal commit faults preserve the prior durable generation",
          "[store][turn][transaction][fault-matrix][recovery][SCN-1941]") {
  test_workspace workspace("fault-state");
  auto           database = open_database(workspace.database_path());
  migrate(database);
  seed_lineage(workspace.database_path());
  centurion::store::agent_turn_repository turns(database);
  REQUIRE(turns.admit(admission()).has_value());

  sqlite_trigger_fault transition_fault(workspace.database_path(), "fault_turn_transition", R"sql(
CREATE TRIGGER fault_turn_transition BEFORE UPDATE OF status ON agent_turns
WHEN new.status = 'model_pending'
BEGIN SELECT raise(abort, 'injected turn transition fault'); END
)sql");
  const auto           pending = centurion::store::agent_turn_transition{
      .turn_id_                          = std::string(turn_id),
      .expected_status_                  = centurion::store::agent_turn_status::prepared,
      .target_status_                    = centurion::store::agent_turn_status::model_pending,
      .expected_generation_              = 1,
      .expected_run_control_generation_  = 0,
      .expected_cancellation_generation_ = 0,
      .transitioned_at_                  = centurion::store::timestamp(11ms),
  };
  REQUIRE_FALSE(turns.transition(pending).has_value());
  CHECK(scalar(workspace.database_path(), "SELECT generation FROM agent_turns") == 1);
  transition_fault.disarm();
  REQUIRE(database.close().has_value());

  database = open_database(workspace.database_path());
  centurion::store::agent_turn_repository recovered(database);
  REQUIRE(recovered.transition(pending).has_value());
  sqlite_trigger_fault terminal_fault(workspace.database_path(), "fault_turn_terminal", R"sql(
CREATE TRIGGER fault_turn_terminal BEFORE UPDATE OF status ON agent_turns
WHEN new.status = 'deadline_exceeded'
BEGIN SELECT raise(abort, 'injected turn terminal fault'); END
)sql");
  const auto           terminal = centurion::store::agent_turn_terminal_commit{
      .turn_id_                          = std::string(turn_id),
      .expected_status_                  = centurion::store::agent_turn_status::model_pending,
      .status_                           = centurion::store::agent_turn_status::deadline_exceeded,
      .expected_generation_              = 2,
      .expected_run_control_generation_  = 0,
      .expected_cancellation_generation_ = 0,
      .accepted_response_sha256_         = std::nullopt,
      .accepted_response_ref_            = std::nullopt,
      .failure_class_                    = "deadline_exceeded",
      .completed_at_                     = centurion::store::timestamp(12ms),
  };
  REQUIRE_FALSE(recovered.commit_terminal(terminal).has_value());
  CHECK(scalar(workspace.database_path(), "SELECT generation FROM agent_turns") == 2);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM agent_turns WHERE completed_at IS NOT NULL") == 0);
  terminal_fault.disarm();
  REQUIRE(database.close().has_value());

  auto                                    final_database = open_database(workspace.database_path());
  centurion::store::agent_turn_repository final_repository(final_database);
  REQUIRE(final_repository.commit_terminal(terminal).has_value());
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM agent_turns WHERE status = 'deadline_exceeded'") == 1);
}

TEST_CASE("reopened generalized aggregates reject checkpoint and adapter evidence corruption",
          "[store][turn][corruption][recovery][SCN-1943]") {
  struct corruption_case {
    std::string_view name_;
    std::string_view mutation_;
  };
  constexpr auto corruptions = std::array{
      corruption_case{"checkpoint content digest", R"sql(
DROP TRIGGER agent_turn_checkpoints_are_immutable;
UPDATE agent_turn_checkpoints SET checkpoint_json = '{"changed":true}';
)sql"},
      corruption_case{"source-reference digest", R"sql(
DROP TRIGGER agent_turn_checkpoints_are_immutable;
UPDATE agent_turn_checkpoints SET source_reference_sha256 = 'ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff';
)sql"},
      corruption_case{"adapter capability digest", R"sql(
DROP TRIGGER model_attempt_adapter_snapshots_are_immutable;
UPDATE model_attempt_adapter_snapshots SET capabilities_json = '{"changed":true}';
)sql"},
      corruption_case{"adapter checkpoint digest", R"sql(
DROP TRIGGER model_attempt_adapter_snapshots_are_immutable;
UPDATE model_attempt_adapter_snapshots SET input_checkpoint_sha256 = 'ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff';
)sql"},
      corruption_case{"adapter route lineage", R"sql(
PRAGMA foreign_keys = OFF;
DROP TRIGGER model_attempt_adapter_snapshots_are_immutable;
UPDATE model_attempt_adapter_snapshots SET routing_snapshot_id = '019f1000-0000-7000-8000-000000000099';
)sql"},
      corruption_case{"adapter provider lineage", R"sql(
DROP TRIGGER model_attempt_adapter_snapshots_are_immutable;
UPDATE model_attempt_adapter_snapshots SET provider = 'corrupted-provider';
)sql"},
      corruption_case{"compiled adapter canonical source", R"sql(
DROP TRIGGER model_attempt_adapter_snapshots_are_immutable;
UPDATE model_attempt_adapter_snapshots SET adapter_manifest_json = '{"corrupted":true}';
)sql"},
      corruption_case{"tool-presentation canonical source", R"sql(
DROP TRIGGER model_attempt_adapter_snapshots_are_immutable;
UPDATE model_attempt_adapter_snapshots SET tool_presentation_json = '{"corrupted":true}';
)sql"},
      corruption_case{"response-schema digest", R"sql(
PRAGMA ignore_check_constraints = ON;
DROP TRIGGER model_attempt_adapter_snapshots_are_immutable;
UPDATE model_attempt_adapter_snapshots SET response_schema_sha256 = 'broken';
)sql"},
      corruption_case{"response-schema content", R"sql(
DROP TRIGGER model_attempt_adapter_snapshots_are_immutable;
UPDATE model_attempt_adapter_snapshots SET response_schema_json = '{"type":"array"}';
)sql"},
      corruption_case{"legacy digest-only response-schema record", R"sql(
DROP TRIGGER model_attempt_adapter_snapshots_are_immutable;
UPDATE model_attempt_adapter_snapshots SET record_version = 1, response_schema_json = NULL;
)sql"},
      corruption_case{"identity rules canonical authority", R"sql(
DROP TRIGGER model_attempt_adapter_snapshots_are_immutable;
UPDATE model_attempt_adapter_snapshots SET identity_rules_json = '{"corrupted":true}';
)sql"},
      corruption_case{"identity rules valid digest", R"sql(
DROP TRIGGER model_attempt_adapter_snapshots_are_immutable;
UPDATE model_attempt_adapter_snapshots
SET identity_rules_sha256 = 'ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff';
)sql"},
  };

  for (const auto& corruption : corruptions) {
    DYNAMIC_SECTION(corruption.name_) {
      test_workspace workspace("corrupt-aggregate");
      {
        auto database = open_database(workspace.database_path());
        migrate(database);
        seed_lineage(workspace.database_path());
        seed_route(workspace.database_path());
        centurion::store::agent_turn_repository turns(database);
        REQUIRE(turns.admit(admission()).has_value());
        REQUIRE(freeze_test_attempt(turns).has_value());
      }
      execute_raw(workspace.database_path(), corruption.mutation_);
      auto                                    reopened = open_database(workspace.database_path());
      centurion::store::agent_turn_repository turns(reopened);
      auto                                    inspected = turns.inspect(owner, turn_id);
      REQUIRE_FALSE(inspected.has_value());
      CHECK(inspected.error().code() == centurion::store::error_code::conflict);
      CHECK(inspected.error().message().size() <= 128U);
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM agent_turns") == 1);
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempts") == 1);
      CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempt_adapter_snapshots") == 1);
    }
  }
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
  auto            database_one   = open_database(workspace.database_path());
  auto            database_two   = open_database(workspace.database_path());
  auto            database_three = open_database(workspace.database_path());
  auto            database_four  = open_database(workspace.database_path());
  const auto race = [&](centurion::store::database& database, centurion::store::agent_turn_status status, std::string failure) {
    centurion::store::agent_turn_repository      turns(database);
    centurion::store::agent_turn_terminal_commit request{
        .turn_id_                          = std::string(turn_id),
        .expected_status_                  = centurion::store::agent_turn_status::model_pending,
        .status_                           = status,
        .expected_generation_              = 2,
        .expected_run_control_generation_  = 0,
        .expected_cancellation_generation_ = 0,
        .accepted_response_sha256_ =
            status == centurion::store::agent_turn_status::response_complete
                ? std::optional{std::string("af115e2b07cd14c0daf5d774b131082fc708e0131dc267ff805cd3397764b640")}
                : std::nullopt,
        .accepted_response_ref_ = status == centurion::store::agent_turn_status::response_complete
                                      ? std::optional{std::string("console-entry:019f1000-0000-7000-8000-000000000060")}
                                      : std::nullopt,
        .failure_class_         = failure.empty() ? std::nullopt : std::optional{std::move(failure)},
        .completed_at_          = centurion::store::timestamp(12ms),
    };
    auto result = turns.commit_terminal(request);
    if (result)
      ++successes;
    else if (result.error().code() == centurion::store::error_code::conflict)
      ++conflicts;
  };
  std::jthread complete([&] { race(database_one, centurion::store::agent_turn_status::response_complete, {}); });
  std::jthread cancel([&] { race(database_two, centurion::store::agent_turn_status::cancelled, "cancelled"); });
  std::jthread deadline(
      [&] { race(database_three, centurion::store::agent_turn_status::deadline_exceeded, "deadline_exceeded"); });
  std::jthread continuation([&] {
    centurion::store::agent_turn_repository turns(database_four);
    auto result = turns.transition({.turn_id_                          = std::string(turn_id),
                                    .expected_status_                  = centurion::store::agent_turn_status::model_pending,
                                    .target_status_                    = centurion::store::agent_turn_status::model_streaming,
                                    .expected_generation_              = 2,
                                    .expected_run_control_generation_  = 0,
                                    .expected_cancellation_generation_ = 0,
                                    .transitioned_at_                  = centurion::store::timestamp(12ms)});
    if (result)
      ++successes;
    else if (result.error().code() == centurion::store::error_code::conflict)
      ++conflicts;
  });
  complete.join();
  cancel.join();
  deadline.join();
  continuation.join();
  CHECK(successes.load() == 1);
  CHECK(conflicts.load() == 3);

  auto                                    database = open_database(workspace.database_path());
  centurion::store::agent_turn_repository turns(database);
  auto                                    aggregate = turns.inspect(owner, turn_id);
  REQUIRE(aggregate.has_value());
  REQUIRE(aggregate->has_value());
  CHECK((**aggregate).turn_.generation_ == 3);
  if (!(**aggregate).turn_.completed_at_) {
    auto terminal = turns.commit_terminal({
        .turn_id_                          = std::string(turn_id),
        .expected_status_                  = centurion::store::agent_turn_status::model_streaming,
        .status_                           = centurion::store::agent_turn_status::cancelled,
        .expected_generation_              = 3,
        .expected_run_control_generation_  = 0,
        .expected_cancellation_generation_ = 0,
        .accepted_response_sha256_         = std::nullopt,
        .accepted_response_ref_            = std::nullopt,
        .failure_class_                    = "cancelled",
        .completed_at_                     = centurion::store::timestamp(13ms),
    });
    REQUIRE(terminal.has_value());
    aggregate = turns.inspect(owner, turn_id);
    REQUIRE(aggregate.has_value());
    REQUIRE(aggregate->has_value());
  }
  CHECK((**aggregate).turn_.completed_at_.has_value());
  auto stale = turns.transition({.turn_id_                          = std::string(turn_id),
                                 .expected_status_                  = centurion::store::agent_turn_status::model_pending,
                                 .target_status_                    = centurion::store::agent_turn_status::model_streaming,
                                 .expected_generation_              = 2,
                                 .expected_run_control_generation_  = 0,
                                 .expected_cancellation_generation_ = 0,
                                 .transitioned_at_                  = centurion::store::timestamp(13ms)});
  REQUIRE_FALSE(stale.has_value());
}

TEST_CASE("retry pending boundary fences stale dispatch and attempt admission after reopen",
          "[store][turn][routing][restart][recovery][SCN-1941][SCN-1947]") {
  test_workspace workspace("retry-pending-fence");
  {
    auto database = open_database(workspace.database_path());
    migrate(database);
    seed_lineage(workspace.database_path());
    seed_route(workspace.database_path());
    centurion::store::agent_turn_repository turns(database);
    REQUIRE(turns.admit(admission()).has_value());
    auto frozen = freeze_test_attempt(turns);
    REQUIRE(frozen.has_value());
    REQUIRE(turns
                .transition({.turn_id_                          = std::string(turn_id),
                             .expected_status_                  = centurion::store::agent_turn_status::prepared,
                             .target_status_                    = centurion::store::agent_turn_status::model_pending,
                             .expected_generation_              = 1,
                             .expected_run_control_generation_  = 0,
                             .expected_cancellation_generation_ = 0,
                             .transitioned_at_                  = centurion::store::timestamp(12ms)})
                .has_value());
    REQUIRE(turns
                .dispatch_frozen_model_attempt({.attempt_id_                       = frozen->attempt_.id_,
                                                .adapter_snapshot_id_              = frozen->adapter_snapshot_.id_,
                                                .dispatch_effect_id_               = "019f1000-0000-7000-8000-000000000041",
                                                .provider_request_id_              = "provider-request-1",
                                                .expected_generation_              = 2,
                                                .expected_run_control_generation_  = 0,
                                                .expected_cancellation_generation_ = 0,
                                                .dispatched_at_                    = centurion::store::timestamp(13ms)})
                .has_value());
    REQUIRE(turns
                .transition({.turn_id_                          = std::string(turn_id),
                             .expected_status_                  = centurion::store::agent_turn_status::model_pending,
                             .target_status_                    = centurion::store::agent_turn_status::model_streaming,
                             .expected_generation_              = 2,
                             .expected_run_control_generation_  = 0,
                             .expected_cancellation_generation_ = 0,
                             .transitioned_at_                  = centurion::store::timestamp(13ms)})
                .has_value());
    execute_raw(workspace.database_path(), R"sql(
UPDATE model_attempts
SET status='failed',failure_class='rate_limited_short',completed_at=14
WHERE id='019f1000-0000-7000-8000-000000000031';
)sql");
  }

  auto                                    reopened = open_database(workspace.database_path());
  centurion::store::agent_turn_repository turns(reopened);
  REQUIRE(turns
              .transition({.turn_id_                          = std::string(turn_id),
                           .expected_status_                  = centurion::store::agent_turn_status::model_streaming,
                           .target_status_                    = centurion::store::agent_turn_status::model_pending,
                           .expected_generation_              = 3,
                           .expected_run_control_generation_  = 0,
                           .expected_cancellation_generation_ = 0,
                           .transitioned_at_                  = centurion::store::timestamp(14ms)})
              .has_value());
  auto stale_transition = turns.transition({.turn_id_             = std::string(turn_id),
                                            .expected_status_     = centurion::store::agent_turn_status::model_streaming,
                                            .target_status_       = centurion::store::agent_turn_status::model_pending,
                                            .expected_generation_ = 3,
                                            .expected_run_control_generation_  = 0,
                                            .expected_cancellation_generation_ = 0,
                                            .transitioned_at_                  = centurion::store::timestamp(14ms)});
  REQUIRE_FALSE(stale_transition.has_value());
  CHECK(stale_transition.error().code() == centurion::store::error_code::conflict);

  const auto stale_dispatch = turns.dispatch_frozen_model_attempt({
      .attempt_id_                       = "019f1000-0000-7000-8000-000000000031",
      .adapter_snapshot_id_              = "019f1000-0000-7000-8000-000000000032",
      .dispatch_effect_id_               = "019f1000-0000-7000-8000-000000000041",
      .provider_request_id_              = "provider-request-1",
      .expected_generation_              = 3,
      .expected_run_control_generation_  = 0,
      .expected_cancellation_generation_ = 0,
      .dispatched_at_                    = centurion::store::timestamp(13ms),
  });
  REQUIRE_FALSE(stale_dispatch.has_value());
  CHECK(stale_dispatch.error().code() == centurion::store::error_code::conflict);

  auto second_request                  = freeze_request();
  second_request.attempt_id_           = "019f1000-0000-7000-8000-000000000042";
  second_request.snapshot_id_          = "019f1000-0000-7000-8000-000000000043";
  second_request.expected_generation_  = 4;
  second_request.continuation_ordinal_ = 2;
  second_request.routing_reason_       = centurion::store::model_routing_reason::retry;
  second_request.created_at_           = centurion::store::timestamp(15ms);
  auto stale_freeze                    = second_request;
  stale_freeze.expected_generation_    = 3;
  const auto rejected_stale_admission  = turns.freeze_model_attempt(stale_freeze);
  REQUIRE_FALSE(rejected_stale_admission.has_value());
  CHECK(rejected_stale_admission.error().code() == centurion::store::error_code::conflict);
  const auto second = turns.freeze_model_attempt(second_request);
  INFO((second ? std::string_view{} : second.error().message()));
  REQUIRE(second.has_value());
  REQUIRE(turns
              .dispatch_frozen_model_attempt({.attempt_id_                       = second->attempt_.id_,
                                              .adapter_snapshot_id_              = second->adapter_snapshot_.id_,
                                              .dispatch_effect_id_               = "019f1000-0000-7000-8000-000000000044",
                                              .provider_request_id_              = "provider-request-2",
                                              .expected_generation_              = 4,
                                              .expected_run_control_generation_  = 0,
                                              .expected_cancellation_generation_ = 0,
                                              .dispatched_at_                    = centurion::store::timestamp(16ms)})
              .has_value());
  REQUIRE(turns
              .transition({.turn_id_                          = std::string(turn_id),
                           .expected_status_                  = centurion::store::agent_turn_status::model_pending,
                           .target_status_                    = centurion::store::agent_turn_status::model_streaming,
                           .expected_generation_              = 4,
                           .expected_run_control_generation_  = 0,
                           .expected_cancellation_generation_ = 0,
                           .transitioned_at_                  = centurion::store::timestamp(16ms)})
              .has_value());
  CHECK(scalar(workspace.database_path(), "SELECT generation FROM agent_turns") == 5);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempts") == 2);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_effects WHERE kind = 'request_dispatched'") == 2);
}

TEST_CASE("turn inspection bounds nested usage with a one-row overflow sentinel", "[store][turn][inspection][usage][boundary]") {
  test_workspace workspace("turn-inspection-usage-sentinel");
  auto           database = open_database(workspace.database_path());
  migrate(database);
  seed_lineage(workspace.database_path());
  seed_route(workspace.database_path());
  centurion::store::agent_turn_repository turns(database);
  REQUIRE(turns.admit(admission()).has_value());
  auto frozen = freeze_test_attempt(turns);
  REQUIRE(frozen.has_value());
  REQUIRE(turns
              .transition({.turn_id_                          = std::string(turn_id),
                           .expected_status_                  = centurion::store::agent_turn_status::prepared,
                           .target_status_                    = centurion::store::agent_turn_status::model_pending,
                           .expected_generation_              = 1,
                           .expected_run_control_generation_  = 0,
                           .expected_cancellation_generation_ = 0,
                           .transitioned_at_                  = centurion::store::timestamp(12ms)})
              .has_value());
  REQUIRE(turns
              .dispatch_frozen_model_attempt({.attempt_id_                       = frozen->attempt_.id_,
                                              .adapter_snapshot_id_              = frozen->adapter_snapshot_.id_,
                                              .dispatch_effect_id_               = "019f1000-0000-7000-8000-000000000041",
                                              .provider_request_id_              = "provider-request-1",
                                              .expected_generation_              = 2,
                                              .expected_run_control_generation_  = 0,
                                              .expected_cancellation_generation_ = 0,
                                              .dispatched_at_                    = centurion::store::timestamp(13ms)})
              .has_value());
  execute_raw(workspace.database_path(), R"sql(
DROP TRIGGER model_effects_require_next_ordinal;
WITH RECURSIVE ordinals(value) AS (
  SELECT 2 UNION ALL SELECT value + 1 FROM ordinals WHERE value < 601
)
INSERT INTO model_effects (id, attempt_id, ordinal, kind, failure_class, created_at)
SELECT printf('019fffff-ffff-7fff-8001-%012x', value),
       '019f1000-0000-7000-8000-000000000031', value, 'request_failed',
       'synthetic_inspection_bound', 1000 + value
FROM ordinals;
WITH RECURSIVE ordinals(value) AS (
  SELECT 2 UNION ALL SELECT value + 1 FROM ordinals WHERE value < 601
)
INSERT INTO model_usage (id, attempt_id, effect_id, input_tokens, output_tokens, cached_tokens, latency_ms, created_at)
SELECT printf('019fffff-ffff-7fff-8002-%012x', value),
       '019f1000-0000-7000-8000-000000000031',
       printf('019fffff-ffff-7fff-8001-%012x', value), 0, 0, 0, 0, 1000 + value
FROM ordinals;
)sql");
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_usage") == 600);

  auto inspected = turns.inspect(owner, turn_id);
  INFO((inspected ? std::string_view{} : inspected.error().message()));
  REQUIRE(inspected.has_value());
  REQUIRE(inspected->has_value());
  REQUIRE((**inspected).attempts_.size() == 1U);
  CHECK((**inspected).attempts_.front().dispatch_authority_ == centurion::store::model_attempt_dispatch_authority::dispatched);
  CHECK((**inspected).attempts_.front().usage_overflow_);
  CHECK((**inspected).attempts_.front().usage_.size() == 257U);
}

TEST_CASE("live workflow run fences reject stale generalized writers after pause and restart",
          "[store][turn][run-control][recovery][SCN-1938][SCN-1941][SCN-1947]") {
  test_workspace workspace("live-run-fence");
  {
    auto database = open_database(workspace.database_path());
    migrate(database);
    seed_lineage(workspace.database_path());
    seed_route(workspace.database_path());
    centurion::store::agent_turn_repository turns(database);
    REQUIRE(turns.admit(admission()).has_value());
  }
  execute_raw(workspace.database_path(), R"sql(
UPDATE workflow_runs
SET control_intent='pause',control_generation=1,control_origin_run_id=id,control_requested_at=11,updated_at=11
WHERE id='019f1000-0000-7000-8000-000000000003';
)sql");
  auto                                    reopened = open_database(workspace.database_path());
  centurion::store::agent_turn_repository turns(reopened);
  auto next = checkpoint("019f1000-0000-7000-8000-000000000071", centurion::store::agent_turn_checkpoint_kind::handoff,
                         {std::string(context_id)});
  CHECK_FALSE(turns
                  .append_checkpoint({.turn_id_                          = std::string(turn_id),
                                      .expected_generation_              = 1,
                                      .expected_run_control_generation_  = 0,
                                      .expected_cancellation_generation_ = 0,
                                      .checkpoint_                       = next})
                  .has_value());
  CHECK_FALSE(turns.freeze_model_attempt(freeze_request()).has_value());
  CHECK_FALSE(turns
                  .transition({.turn_id_                          = std::string(turn_id),
                               .expected_status_                  = centurion::store::agent_turn_status::prepared,
                               .target_status_                    = centurion::store::agent_turn_status::model_pending,
                               .expected_generation_              = 1,
                               .expected_run_control_generation_  = 0,
                               .expected_cancellation_generation_ = 0,
                               .transitioned_at_                  = centurion::store::timestamp(12ms)})
                  .has_value());
  CHECK_FALSE(turns
                  .commit_terminal({.turn_id_                          = std::string(turn_id),
                                    .expected_status_                  = centurion::store::agent_turn_status::prepared,
                                    .status_                           = centurion::store::agent_turn_status::failed,
                                    .expected_generation_              = 1,
                                    .expected_run_control_generation_  = 0,
                                    .expected_cancellation_generation_ = 0,
                                    .accepted_response_sha256_         = std::nullopt,
                                    .accepted_response_ref_            = std::nullopt,
                                    .failure_class_                    = "provider_unavailable",
                                    .completed_at_                     = centurion::store::timestamp(12ms)})
                  .has_value());
  CHECK(scalar(workspace.database_path(), "SELECT generation FROM agent_turns") == 1);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM agent_turn_checkpoints") == 1);
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM model_attempts") == 0);
}

TEST_CASE("live cancellation generation rejects stale terminal writer after restart",
          "[store][turn][cancel][recovery][SCN-1941][SCN-1947]") {
  test_workspace workspace("live-cancel-fence");
  {
    auto database = open_database(workspace.database_path());
    migrate(database);
    seed_lineage(workspace.database_path());
    centurion::store::agent_turn_repository turns(database);
    REQUIRE(turns.admit(admission()).has_value());
  }
  execute_raw(workspace.database_path(), R"sql(
UPDATE workflow_runs
SET status='cancelled',control_intent='cancel',control_generation=1,control_origin_run_id=id,
    control_requested_at=11,cancellation_generation=1,updated_at=11,completed_at=11
WHERE id='019f1000-0000-7000-8000-000000000003';
)sql");
  auto                                    reopened = open_database(workspace.database_path());
  centurion::store::agent_turn_repository turns(reopened);
  auto stale = turns.commit_terminal({.turn_id_                          = std::string(turn_id),
                                      .expected_status_                  = centurion::store::agent_turn_status::prepared,
                                      .status_                           = centurion::store::agent_turn_status::cancelled,
                                      .expected_generation_              = 1,
                                      .expected_run_control_generation_  = 0,
                                      .expected_cancellation_generation_ = 0,
                                      .accepted_response_sha256_         = std::nullopt,
                                      .accepted_response_ref_            = std::nullopt,
                                      .failure_class_                    = "cancelled",
                                      .completed_at_                     = centurion::store::timestamp(12ms)});
  REQUIRE_FALSE(stale.has_value());
  CHECK(stale.error().code() == centurion::store::error_code::conflict);
  CHECK(scalar(workspace.database_path(), "SELECT generation FROM agent_turns") == 1);
}

TEST_CASE("checkpoint admission rejects foreign, unaccepted, and forbidden authority",
          "[store][turn][checkpoint][SCN-1942][SCN-1943]") {
  test_workspace workspace("checkpoint-authority");
  auto           database = open_database(workspace.database_path());
  migrate(database);
  seed_lineage(workspace.database_path());
  centurion::store::agent_turn_repository turns(database);
  REQUIRE(turns.admit(admission()).has_value());
  execute_raw(workspace.database_path(), R"sql(
INSERT INTO console_sessions (id,owner_principal,status,created_at,updated_at)
VALUES ('019f1000-0000-7000-8000-000000000072','centurion:test:foreign','open',12,12);
INSERT INTO console_entries (id,console_session_id,sequence,kind,content_json,created_at)
VALUES ('019f1000-0000-7000-8000-000000000073','019f1000-0000-7000-8000-000000000072',1,'user_input','{}',12);
INSERT INTO console_entries (id,console_session_id,sequence,kind,content_json,created_at)
VALUES ('019f1000-0000-7000-8000-000000000074','019f1000-0000-7000-8000-000000000001',3,
        'assistant_output','{"answer":"unaccepted"}',12);
)sql");
  auto rejected_entry = [&](std::string checkpoint_id, std::string entry_id) {
    auto value =
        checkpoint(std::move(checkpoint_id), centurion::store::agent_turn_checkpoint_kind::handoff, {std::string(context_id)});
    value.entry_references_        = {std::move(entry_id)};
    value.source_reference_sha256_ = centurion::store::agent_turn_checkpoint_source_digest(
        value.context_references_, value.entry_references_, value.tool_call_references_, value.artifact_references_);
    return turns.append_checkpoint({.turn_id_                          = std::string(turn_id),
                                    .expected_generation_              = 1,
                                    .expected_run_control_generation_  = 0,
                                    .expected_cancellation_generation_ = 0,
                                    .checkpoint_                       = value});
  };
  CHECK_FALSE(rejected_entry("019f1000-0000-7000-8000-000000000075", "019f1000-0000-7000-8000-000000000073").has_value());
  CHECK_FALSE(rejected_entry("019f1000-0000-7000-8000-000000000076", "019f1000-0000-7000-8000-000000000074").has_value());
  for (const auto forbidden_key : {"partial_delta", "reasoning", "raw_error", "secret"}) {
    auto forbidden = checkpoint("019f1000-0000-7000-8000-000000000077", centurion::store::agent_turn_checkpoint_kind::handoff,
                                {std::string(context_id)});
    forbidden.checkpoint_json_.insert(forbidden.checkpoint_json_.size() - 1,
                                      std::format(",\"{}\":{{\"nested\":true}}", forbidden_key));
    forbidden.content_sha256_ = centurion::crypto::sha256_hex(forbidden.checkpoint_json_);
    auto result               = turns.append_checkpoint({.turn_id_                          = std::string(turn_id),
                                                         .expected_generation_              = 1,
                                                         .expected_run_control_generation_  = 0,
                                                         .expected_cancellation_generation_ = 0,
                                                         .checkpoint_                       = forbidden});
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code() == centurion::store::error_code::invalid_data);
  }
  CHECK(scalar(workspace.database_path(), "SELECT count(*) FROM agent_turn_checkpoints") == 1);
}

TEST_CASE("checkpoint admission accepts completed assistant history from a prior console run",
          "[store][turn][checkpoint][SCN-1942]") {
  test_workspace workspace("checkpoint-prior-assistant-authority");
  auto           database = open_database(workspace.database_path());
  migrate(database);
  seed_lineage(workspace.database_path());
  execute_raw(workspace.database_path(), R"sql(
INSERT INTO workflow_runs (
 id,definition_id,root_run_id,status,input_json,policy_snapshot_json,budget_snapshot_json,auto_resume,created_at,updated_at)
VALUES ('019f1000-0000-7000-8000-000000000011','019f1000-0000-7000-8000-000000000010',
 '019f1000-0000-7000-8000-000000000011','running','{}','{}','{}',1,3,3);
INSERT INTO console_entries (id,console_session_id,sequence,kind,content_json,created_at)
VALUES ('019f1000-0000-7000-8000-000000000012','019f1000-0000-7000-8000-000000000001',3,'user_input','{}',3);
INSERT INTO console_run_links (console_session_id,run_id,source_entry_id,relationship,created_at)
VALUES ('019f1000-0000-7000-8000-000000000001','019f1000-0000-7000-8000-000000000011',
 '019f1000-0000-7000-8000-000000000012','chat_turn',3);
INSERT INTO console_turns (
 id,console_session_id,input_entry_id,run_id,response_commit_key,terminal_notice_commit_key,status,created_at,updated_at)
VALUES ('019f1000-0000-7000-8000-000000000013','019f1000-0000-7000-8000-000000000001',
 '019f1000-0000-7000-8000-000000000012','019f1000-0000-7000-8000-000000000011','prior-response','prior-notice','running',3,3);
INSERT INTO console_entries (id,console_session_id,sequence,kind,commit_key,content_json,created_at)
VALUES ('019f1000-0000-7000-8000-000000000014','019f1000-0000-7000-8000-000000000001',4,
 'assistant_output','prior-response','{"answer":"accepted history"}',4);
UPDATE console_turns
SET response_entry_id = '019f1000-0000-7000-8000-000000000014', status = 'completed', updated_at = 4, completed_at = 4
WHERE id = '019f1000-0000-7000-8000-000000000013';
INSERT INTO agent_context_snapshot_entries (snapshot_id,ordinal,entry_id,sequence,kind,content_sha256)
VALUES ('019f1000-0000-7000-8000-000000000006',2,'019f1000-0000-7000-8000-000000000014',4,'assistant_output',
 '9aa78dc1608d82cf9f054a21ae51222bf75185770dd04b167efffaadfdcbbf64');
)sql");
  centurion::store::agent_turn_repository turns(database);
  auto                                    request         = admission();
  auto&                                   input           = request.initial_checkpoint_;
  constexpr std::string_view              assistant_entry = "019f1000-0000-7000-8000-000000000014";
  const auto                              references      = input.checkpoint_json_.find(R"json("entries":[])json");
  REQUIRE(references != std::string::npos);
  input.checkpoint_json_.replace(references, std::string_view(R"json("entries":[])json").size(),
                                 std::format(R"json("entries":["{}"])json", assistant_entry));
  input.entry_references_        = {std::string(assistant_entry)};
  input.source_reference_sha256_ = centurion::store::agent_turn_checkpoint_source_digest(
      input.context_references_, input.entry_references_, input.tool_call_references_, input.artifact_references_);
  input.content_sha256_ = centurion::crypto::sha256_hex(input.checkpoint_json_);

  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  REQUIRE(**migrations->revert(database) == 27);
  REQUIRE(**migrations->revert(database) == 26);
  REQUIRE(**migrations->revert(database) == 25);
  REQUIRE(**migrations->revert(database) == 24);
  REQUIRE(**migrations->revert(database) == 23);
  const auto reverted = migrations->revert(database);
  REQUIRE(reverted.has_value());
  REQUIRE(reverted->has_value());
  CHECK(**reverted == 22);
  auto rejected = turns.admit(request);
  REQUIRE_FALSE(rejected.has_value());

  const auto reapplied = migrations->run(database);
  REQUIRE(reapplied.has_value());
  CHECK(*reapplied == 6U);
  auto admitted = turns.admit(request);
  INFO((admitted ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
}

TEST_CASE("every checkpoint kind rejects nested unknown fields and detached durable projections",
          "[store][turn][checkpoint][schema][binding][SCN-1942][SCN-1943]") {
  const std::array kinds{
      centurion::store::agent_turn_checkpoint_kind::input,
      centurion::store::agent_turn_checkpoint_kind::tool_results,
      centurion::store::agent_turn_checkpoint_kind::handoff,
      centurion::store::agent_turn_checkpoint_kind::response,
  };
  for (std::size_t index = 0; index < kinds.size(); ++index) {
    DYNAMIC_SECTION("kind " << index) {
      test_workspace workspace(std::format("checkpoint-schema-binding-{}", index));
      auto           database = open_database(workspace.database_path());
      migrate(database);
      seed_lineage(workspace.database_path());
      centurion::store::agent_turn_repository turns(database);

      auto submit = [&](centurion::store::new_agent_turn_checkpoint value) {
        if (value.kind_ == centurion::store::agent_turn_checkpoint_kind::input) {
          auto request                = admission();
          request.initial_checkpoint_ = std::move(value);
          return turns.admit(request).transform([](const auto&) {});
        }
        REQUIRE(turns.admit(admission()).has_value());
        return turns
            .append_checkpoint({.turn_id_                          = std::string(turn_id),
                                .expected_generation_              = 1,
                                .expected_run_control_generation_  = 0,
                                .expected_cancellation_generation_ = 0,
                                .checkpoint_                       = std::move(value)})
            .transform([](const auto&) {});
      };

      auto unknown =
          checkpoint(std::format("019f1000-0000-7000-8000-00000000008{}", index), kinds[index], {std::string(context_id)});
      if (kinds[index] == centurion::store::agent_turn_checkpoint_kind::tool_results) {
        const auto empty_calls = unknown.checkpoint_json_.find(R"json("tool_calls":[])json");
        REQUIRE(empty_calls != std::string::npos);
        unknown.checkpoint_json_.replace(empty_calls, std::string_view{R"json("tool_calls":[])json"}.size(),
                                         R"json("tool_calls":["019f1000-0000-7000-8000-000000000070"])json");
        unknown.tool_call_references_    = {"019f1000-0000-7000-8000-000000000070"};
        unknown.source_reference_sha256_ = centurion::store::agent_turn_checkpoint_source_digest(
            unknown.context_references_, unknown.entry_references_, unknown.tool_call_references_, unknown.artifact_references_);
      }
      const std::array needles{
          std::string{R"json("snapshot_sha256":"7f40ca82bcd23a2a8367d82debd45409dd254e11183afa926b625dba46fd57b9")json"},
          std::string{R"json("status":"tool_succeeded")json"},
          std::string{R"json("snapshot_sha256":"7f40ca82bcd23a2a8367d82debd45409dd254e11183afa926b625dba46fd57b9")json"},
          std::format(R"json("content_sha256":"{}")json", empty_object_sha256),
      };
      const auto position = unknown.checkpoint_json_.find(needles[index]);
      REQUIRE(position != std::string::npos);
      unknown.checkpoint_json_.insert(position + needles[index].size(), R"json(,"unknown":true)json");
      unknown.content_sha256_ = centurion::crypto::sha256_hex(unknown.checkpoint_json_);
      auto unknown_result     = submit(std::move(unknown));
      REQUIRE_FALSE(unknown_result.has_value());
      CHECK(unknown_result.error().code() == centurion::store::error_code::invalid_data);
    }
  }

  for (std::size_t index = 0; index < kinds.size(); ++index) {
    DYNAMIC_SECTION("reference mismatch " << index) {
      test_workspace workspace(std::format("checkpoint-reference-binding-{}", index));
      auto           database = open_database(workspace.database_path());
      migrate(database);
      seed_lineage(workspace.database_path());
      centurion::store::agent_turn_repository turns(database);
      auto                                    value =
          checkpoint(std::format("019f1000-0000-7000-8000-00000000009{}", index), kinds[index], {std::string(context_id)});
      value.context_references_      = {"019f1000-0000-7000-8000-000000000099"};
      value.source_reference_sha256_ = centurion::store::agent_turn_checkpoint_source_digest(
          value.context_references_, value.entry_references_, value.tool_call_references_, value.artifact_references_);
      if (kinds[index] == centurion::store::agent_turn_checkpoint_kind::input) {
        auto request                = admission();
        request.initial_checkpoint_ = value;
        auto result                 = turns.admit(request);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code() == centurion::store::error_code::invalid_data);
        value.context_references_      = {std::string(context_id)};
        value.source_reference_sha256_ = centurion::store::agent_turn_checkpoint_source_digest(
            value.context_references_, value.entry_references_, value.tool_call_references_, value.artifact_references_);
        value.remaining_budget_json_ = R"json({"changed":true})json";
        request.initial_checkpoint_  = value;
        auto budget_result           = turns.admit(request);
        REQUIRE_FALSE(budget_result.has_value());
        CHECK(budget_result.error().code() == centurion::store::error_code::invalid_data);
      } else {
        REQUIRE(turns.admit(admission()).has_value());
        auto result = turns.append_checkpoint({.turn_id_                          = std::string(turn_id),
                                               .expected_generation_              = 1,
                                               .expected_run_control_generation_  = 0,
                                               .expected_cancellation_generation_ = 0,
                                               .checkpoint_                       = value});
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error().code() == centurion::store::error_code::invalid_data);
        value.context_references_      = {std::string(context_id)};
        value.source_reference_sha256_ = centurion::store::agent_turn_checkpoint_source_digest(
            value.context_references_, value.entry_references_, value.tool_call_references_, value.artifact_references_);
        value.remaining_budget_json_ = R"json({"changed":true})json";
        auto budget_result           = turns.append_checkpoint({.turn_id_                          = std::string(turn_id),
                                                                .expected_generation_              = 1,
                                                                .expected_run_control_generation_  = 0,
                                                                .expected_cancellation_generation_ = 0,
                                                                .checkpoint_                       = value});
        REQUIRE_FALSE(budget_result.has_value());
        CHECK(budget_result.error().code() == centurion::store::error_code::invalid_data);
        value.remaining_budget_json_ = "{}";
        const auto predecessor       = value.checkpoint_json_.find(std::string(input_checkpoint_id));
        REQUIRE(predecessor != std::string::npos);
        value.checkpoint_json_.replace(predecessor, std::string_view(input_checkpoint_id).size(),
                                       "019f1000-0000-7000-8000-000000000098");
        value.content_sha256_   = centurion::crypto::sha256_hex(value.checkpoint_json_);
        auto predecessor_result = turns.append_checkpoint({.turn_id_                          = std::string(turn_id),
                                                           .expected_generation_              = 1,
                                                           .expected_run_control_generation_  = 0,
                                                           .expected_cancellation_generation_ = 0,
                                                           .checkpoint_                       = value});
        REQUIRE_FALSE(predecessor_result.has_value());
        CHECK(predecessor_result.error().code() == centurion::store::error_code::conflict);
      }
    }
  }
}

TEST_CASE("tool-results payload rejects a tool identity detached from its normalized reference order",
          "[store][turn][checkpoint][binding][SCN-1942][SCN-1943]") {
  test_workspace workspace("checkpoint-tool-identity-binding");
  auto           database = open_database(workspace.database_path());
  migrate(database);
  seed_lineage(workspace.database_path());
  centurion::store::agent_turn_repository turns(database);
  REQUIRE(turns.admit(admission()).has_value());
  auto value =
      cited_checkpoint("019f1000-0000-7000-8000-000000000097", centurion::store::agent_turn_checkpoint_kind::tool_results, {},
                       {"019f1000-0000-7000-8000-000000000070"});
  const auto payload_id = value.checkpoint_json_.rfind("019f1000-0000-7000-8000-000000000070");
  REQUIRE(payload_id != std::string::npos);
  value.checkpoint_json_.replace(payload_id, std::string_view(input_checkpoint_id).size(),
                                 "019f1000-0000-7000-8000-000000000071");
  value.content_sha256_ = centurion::crypto::sha256_hex(value.checkpoint_json_);
  auto result           = turns.append_checkpoint({.turn_id_                          = std::string(turn_id),
                                                   .expected_generation_              = 1,
                                                   .expected_run_control_generation_  = 0,
                                                   .expected_cancellation_generation_ = 0,
                                                   .checkpoint_                       = value});
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == centurion::store::error_code::conflict);
}

TEST_CASE("response-complete terminal commit requires accepted owning content and exact digest",
          "[store][turn][terminal][SCN-1947]") {
  test_workspace workspace("response-authority");
  auto           database = open_database(workspace.database_path());
  migrate(database);
  seed_lineage(workspace.database_path());
  centurion::store::agent_turn_repository turns(database);
  REQUIRE(turns.admit(admission()).has_value());
  const auto complete = [&](std::string reference, std::string digest) {
    return turns.commit_terminal({.turn_id_                          = std::string(turn_id),
                                  .expected_status_                  = centurion::store::agent_turn_status::prepared,
                                  .status_                           = centurion::store::agent_turn_status::response_complete,
                                  .expected_generation_              = 1,
                                  .expected_run_control_generation_  = 0,
                                  .expected_cancellation_generation_ = 0,
                                  .accepted_response_sha256_         = std::move(digest),
                                  .accepted_response_ref_            = std::move(reference),
                                  .failure_class_                    = std::nullopt,
                                  .completed_at_                     = centurion::store::timestamp(12ms)});
  };
  CHECK_FALSE(complete("console-entry:019f1000-0000-7000-8000-000000000099",
                       "af115e2b07cd14c0daf5d774b131082fc708e0131dc267ff805cd3397764b640")
                  .has_value());
  CHECK_FALSE(complete("console-entry:019f1000-0000-7000-8000-000000000060", std::string(64, 'f')).has_value());
  auto accepted = complete("console-entry:019f1000-0000-7000-8000-000000000060",
                           "af115e2b07cd14c0daf5d774b131082fc708e0131dc267ff805cd3397764b640");
  REQUIRE(accepted.has_value());
  CHECK(accepted->status_ == centurion::store::agent_turn_status::response_complete);
}

TEST_CASE("accepted response checkpoint round-trips its bound authority across restart",
          "[store][turn][checkpoint][response][recovery][SCN-1942][SCN-1947]") {
  test_workspace workspace("response-checkpoint-roundtrip");
  {
    auto database = open_database(workspace.database_path());
    migrate(database);
    seed_lineage(workspace.database_path());
    centurion::store::agent_turn_repository turns(database);
    REQUIRE(turns.admit(admission()).has_value());
    auto       value = checkpoint("019f1000-0000-7000-8000-000000000096", centurion::store::agent_turn_checkpoint_kind::response,
                                  {std::string(context_id)});
    const auto entries = value.checkpoint_json_.find(R"json("entries":[])json");
    REQUIRE(entries != std::string::npos);
    value.checkpoint_json_.replace(entries, std::string_view{R"json("entries":[])json"}.size(),
                                   R"json("entries":["019f1000-0000-7000-8000-000000000060"])json");
    const auto digest = value.checkpoint_json_.rfind(std::string(empty_object_sha256));
    REQUIRE(digest != std::string::npos);
    value.checkpoint_json_.replace(digest, std::string_view(empty_object_sha256).size(),
                                   "af115e2b07cd14c0daf5d774b131082fc708e0131dc267ff805cd3397764b640");
    value.entry_references_        = {"019f1000-0000-7000-8000-000000000060"};
    value.source_reference_sha256_ = centurion::store::agent_turn_checkpoint_source_digest(
        value.context_references_, value.entry_references_, value.tool_call_references_, value.artifact_references_);
    value.content_sha256_ = centurion::crypto::sha256_hex(value.checkpoint_json_);
    auto appended         = turns.append_checkpoint({.turn_id_                          = std::string(turn_id),
                                                     .expected_generation_              = 1,
                                                     .expected_run_control_generation_  = 0,
                                                     .expected_cancellation_generation_ = 0,
                                                     .checkpoint_                       = value});
    REQUIRE(appended.has_value());
    CHECK(appended->checkpoint_json_ == value.checkpoint_json_);
  }
  auto                                    reopened = open_database(workspace.database_path());
  centurion::store::agent_turn_repository turns(reopened);
  auto                                    aggregate = turns.inspect(owner, turn_id);
  REQUIRE(aggregate.has_value());
  REQUIRE(aggregate->has_value());
  REQUIRE((**aggregate).checkpoints_.size() == 2U);
  CHECK((**aggregate).checkpoints_.back().kind_ == centurion::store::agent_turn_checkpoint_kind::response);
  CHECK((**aggregate).checkpoints_.back().entry_references_ == std::vector<std::string>{"019f1000-0000-7000-8000-000000000060"});
}

TEST_CASE("response-complete accepts the owning checkpointed workflow activity result", "[store][turn][terminal][SCN-1947]") {
  test_workspace workspace("response-activity-authority");
  auto           database = open_database(workspace.database_path());
  migrate(database);
  seed_lineage(workspace.database_path());
  centurion::store::agent_turn_repository turns(database);
  REQUIRE(turns.admit(admission()).has_value());
  execute_raw(workspace.database_path(), R"sql(
UPDATE activities SET result_json='{}'
WHERE id='019f1000-0000-7000-8000-000000000004' AND status='running';
)sql");
  auto completed = turns.commit_terminal({
      .turn_id_                          = std::string(turn_id),
      .expected_status_                  = centurion::store::agent_turn_status::prepared,
      .status_                           = centurion::store::agent_turn_status::response_complete,
      .expected_generation_              = 1,
      .expected_run_control_generation_  = 0,
      .expected_cancellation_generation_ = 0,
      .accepted_response_sha256_         = std::string(empty_object_sha256),
      .accepted_response_ref_            = "activity-result:019f1000-0000-7000-8000-000000000004",
      .failure_class_                    = std::nullopt,
      .completed_at_                     = centurion::store::timestamp(12ms),
  });
  REQUIRE(completed.has_value());
  CHECK(completed->status_ == centurion::store::agent_turn_status::response_complete);
}

// The third converted authorization predicate, and the one no other case reaches.
//
// `tool_call_repository::admit_batch` carries the same pair as `admit` — the
// definition test that pins *which* tool may run, and the membership test that asks
// whether the frozen grant confers that tool's capability — but it is only reachable
// through the generalized-turn contract, so it needs the full version-2 lineage this
// file builds. Without this case the batch admission path would keep an unexercised
// copy of a predicate this change rewrote, which is exactly how the read-only
// equality would survive in one place after being replaced in the others.
//
// The read-only row is the regression guard and the `git.local.read` row is the
// strictness guard, for the same reasons stated on the single-call case in
// workspace_repository_tests.cpp.
TEST_CASE("generalized tool batch admission authorizes by grant capability membership",
          "[store][turn][tool-call][authority][capability-set]") {
  struct capability_case {
    std::string_view description;
    std::string_view scopes_json;
    bool             authorizes;
  };
  const auto probe = GENERATE(
      capability_case{"the read-only literal behaves exactly as it did before the conversion",
                      R"(["filesystem.workspace.read"])", true},
      capability_case{"a widened read+write set still confers read",
                      R"(["filesystem.workspace.read","filesystem.workspace.write"])", true},
      capability_case{"a legal set without read confers nothing to the read tool", R"(["git.local.read"])", false});
  INFO(probe.description);

  test_workspace workspace("generalized-batch-capability-membership");
  auto           database = open_database(workspace.database_path());
  migrate(database);
  seed_lineage(workspace.database_path());
  seed_route(workspace.database_path());
  centurion::store::agent_turn_repository turns(database);
  REQUIRE(turns.admit(admission()).has_value());
  REQUIRE(freeze_test_attempt(turns).has_value());

  // Walk the turn to the only state batch admission accepts. The generation advances
  // once per transition, and the batch query re-proves the run's control and
  // cancellation fences against the turn's, so both stay at zero throughout.
  const auto advance = [&](centurion::store::agent_turn_status from, centurion::store::agent_turn_status to,
                           std::uint64_t generation) {
    auto moved = turns.transition({.turn_id_                          = std::string(turn_id),
                                   .expected_status_                  = from,
                                   .target_status_                    = to,
                                   .expected_generation_              = generation,
                                   .expected_run_control_generation_  = 0,
                                   .expected_cancellation_generation_ = 0,
                                   .transitioned_at_                  = centurion::store::timestamp(12ms)});
    INFO((moved ? std::string_view{} : moved.error().message()));
    REQUIRE(moved.has_value());
  };
  advance(centurion::store::agent_turn_status::prepared, centurion::store::agent_turn_status::model_pending, 1);
  advance(centurion::store::agent_turn_status::model_pending, centurion::store::agent_turn_status::model_streaming, 2);
  advance(centurion::store::agent_turn_status::model_streaming, centurion::store::agent_turn_status::tool_calls_pending, 3);

  // The grant is seeded directly at the set under test rather than replaced through
  // the repository, so the snapshot freezes that exact grant identity and revision and
  // the case isolates the predicate from grant relifecycling. The 0023 insert trigger
  // still validates every set written here, so an illegal one would fail the seed.
  // The frozen snapshot ceilings, written in the exact canonical rendering
  // `parse_tool_limits` accepts. An empty object is not a "defaults" shorthand: it
  // parses to a zero sequential-call ceiling, which refuses the batch before the
  // authorization predicate under test is ever reached.
  constexpr std::string_view frozen_tool_limits =
      R"json({"blocking_queue_admission_ms":1000,"maximum_continuations_per_turn":8,"maximum_path_bytes":4096,)json"
      R"json("maximum_read_bytes":262144,"maximum_result_bytes":393216,"maximum_sequential_calls_per_turn":8,)json"
      R"json("read_deadline_ms":10000})json";
  execute_raw(workspace.database_path(), std::format(R"sql(
INSERT INTO workspaces (
 id,kind,workspace_key,canonical_host_path,canonical_daemon_path,mount_mode,registration_mode,status,created_at,updated_at)
VALUES ('019f1000-0000-7000-8000-000000000050','registered_root','batch-workspace','/tmp/batch','/tmp/batch',
 'read_only','host_native','active',8,8);
INSERT INTO workspace_grants (id,workspace_id,principal,scopes_json,status,created_at)
VALUES ('019f1000-0000-7000-8000-000000000051','019f1000-0000-7000-8000-000000000050',
 '{}','{}','active',8);
INSERT INTO tool_definitions (
 id,name,version,effect_class,capability,arguments_schema_json,result_schema_json,
 implementation_version,definition_sha256,limits_json,created_at)
VALUES ('019e0000-0000-7000-8000-000000000001','workspace.read_file.v1',1,'idempotent_read',
 'filesystem.workspace.read','{{}}','{{}}','1',
 '0f8c2b74f6bf751b40a81c8e1251b30004fe17d0c06f0fadcb671cbc28099874','{{}}',8);
INSERT INTO agent_tool_snapshots (
 id,session_id,workspace_id,workspace_revision,workspace_grant_id,grant_revision,limits_json,snapshot_sha256,created_at)
VALUES ('019f1000-0000-7000-8000-000000000052','019f1000-0000-7000-8000-000000000007',
 '019f1000-0000-7000-8000-000000000050',1,'019f1000-0000-7000-8000-000000000051',1,'{}',
 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa',9);
INSERT INTO agent_tool_snapshot_entries (snapshot_id,ordinal,tool_definition_id,definition_sha256)
VALUES ('019f1000-0000-7000-8000-000000000052',1,'019e0000-0000-7000-8000-000000000001',
 '0f8c2b74f6bf751b40a81c8e1251b30004fe17d0c06f0fadcb671cbc28099874');
)sql",
                                                     owner, probe.scopes_json, frozen_tool_limits));

  const std::array batch{centurion::store::new_tool_call{
      .id_                         = "019f1000-0000-7000-8000-000000000060",
      .session_id_                 = std::string(session_id),
      .model_attempt_id_           = "019f1000-0000-7000-8000-000000000031",
      .call_key_                   = "batch-call-1",
      .tool_snapshot_id_           = "019f1000-0000-7000-8000-000000000052",
      .arguments_                  = {.normalized_path_ = "README.md", .offset_ = 0U, .length_ = std::nullopt},
      .provider_call_id_           = std::nullopt,
      .authorization_json_         = "{}",
      .reconciliation_policy_json_ = "{}",
      .started_at_                 = centurion::store::timestamp(13ms),
      .turn_id_                    = std::string(turn_id),
      .input_checkpoint_id_        = std::string(input_checkpoint_id),
      .batch_ordinal_              = 1U,
      .batch_position_             = 1U,
  }};

  centurion::store::tool_call_repository calls(database);
  auto                                   admitted = calls.admit_batch(batch);
  if (!probe.authorizes) {
    REQUIRE_FALSE(admitted.has_value());
    CHECK(admitted.error().code() == centurion::store::error_code::invalid_state);
    return;
  }
  INFO((admitted ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  REQUIRE(admitted->size() == 1U);
  // The widened grant admits the read tool and widens nothing: the capability frozen
  // onto the call is the definition's, not the grant's set.
  CHECK(admitted->front().capability_ == centurion::store::workspace_read_file_capability);
  CHECK(admitted->front().tool_name_ == centurion::store::workspace_read_file_tool_name);
}
