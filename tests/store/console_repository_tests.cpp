#include <catch2/catch_test_macros.hpp>

import centurion.store;
import std;

namespace {

class workspace {
  std::filesystem::path _path;

public:
  workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-console-repository-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~workspace() {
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

auto open_and_migrate(const std::filesystem::path& path) -> centurion::store::database {
  auto database = centurion::store::database::open({.path_ = path});
  INFO((database ? std::string_view{} : database.error().message()));
  REQUIRE(database.has_value());
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(*database);
  INFO((applied ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
  return std::move(*database);
}

auto definition() -> centurion::store::workflow_definition {
  return centurion::store::workflow_definition{
      .id_                    = "01990000-0000-7000-8000-000000000001",
      .name_                  = "interactive.chat.turn",
      .version_               = 1,
      .source_                = "return workflow.complete({ ok = true })\n",
      .source_sha256_         = std::string(64, 'a'),
      .lua_version_           = "5.5",
      .engine_version_        = "1",
      .capabilities_json_     = "{}",
      .default_policy_json_   = "{}",
      .origin_                = centurion::store::workflow_origin::builtin,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = at(),
  };
}

auto identity(std::string request_id, char hash = 'a') -> centurion::store::rpc_request_identity {
  return centurion::store::rpc_request_identity{
      .principal_      = "principal:alice",
      .request_id_     = std::move(request_id),
      .api_version_    = "centurion.v1",
      .service_        = "centurion.v1.ConsoleService",
      .method_         = "SubmitConsoleInput",
      .request_sha256_ = std::string(64, hash),
  };
}

auto run(std::string id, std::string event_id, std::string correlation_id, std::int64_t offset)
    -> centurion::store::new_workflow_run {
  return centurion::store::new_workflow_run{
      .id_                    = std::move(id),
      .definition_id_         = "01990000-0000-7000-8000-000000000001",
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = R"json({"input":"hello"})json",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = true,
      .event_id_              = std::move(event_id),
      .correlation_id_        = std::move(correlation_id),
      .started_payload_json_  = R"json({"schema_version":1})json",
      .created_at_            = at(offset),
  };
}

auto admission(std::string entry_id, std::string turn_id, std::string run_id, std::string event_id, std::string correlation_id,
               std::int64_t offset) -> centurion::store::console_turn_admission {
  return centurion::store::console_turn_admission{
      .principal_ = "principal:alice",
      .input_entry_ =
          {
              .id_                 = std::move(entry_id),
              .console_session_id_ = "01990000-0000-7000-8000-000000000010",
              .kind_               = centurion::store::console_entry_kind::user_input,
              .commit_key_         = std::nullopt,
              .content_json_       = R"json({"text":"hello"})json",
              .created_at_         = at(offset),
          },
      .turn_id_                    = std::move(turn_id),
      .response_commit_key_        = std::format("response:{}", offset),
      .terminal_notice_commit_key_ = std::format("notice:{}", offset),
      .run_                        = run(std::move(run_id), std::move(event_id), std::move(correlation_id), offset),
  };
}

auto create_session(centurion::store::console_repository& repository) -> void {
  auto created = repository.create_session({
      .id_              = "01990000-0000-7000-8000-000000000010",
      .owner_principal_ = "principal:alice",
      .title_           = "Console",
      .created_at_      = at(1),
  });
  INFO((created ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());
}

auto transition(std::string run_id, centurion::store::run_status from, std::uint64_t sequence, centurion::store::run_status to,
                std::string event_id, std::int64_t offset) -> centurion::store::run_transition {
  return centurion::store::run_transition{
      .run_id_            = std::move(run_id),
      .expected_status_   = from,
      .expected_sequence_ = sequence,
      .target_status_     = to,
      .result_json_       = std::nullopt,
      .error_json_ =
          to == centurion::store::run_status::failed ? std::optional<std::string>(R"json({"code":"failed"})json") : std::nullopt,
      .event_id_           = std::move(event_id),
      .event_type_         = "workflow.state_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = "01990000-0000-7000-8000-000000000103",
      .payload_json_       = "{}",
      .created_at_         = at(offset),
  };
}

} // namespace

TEST_CASE("console lifecycle is principal scoped, gap free, and restart safe", "[store][console]") {
  workspace test;
  {
    auto                                 database = open_and_migrate(test.database_path());
    centurion::store::console_repository repository(database);
    create_session(repository);

    auto hidden = repository.session("principal:bob", "01990000-0000-7000-8000-000000000010");
    REQUIRE(hidden.has_value());
    CHECK_FALSE(hidden->has_value());

    for (const auto& [id, kind, offset] : std::array{
             std::tuple{std::string{"01990000-0000-7000-8000-000000000020"},
                        centurion::store::console_entry_kind::command_request, 2},
             std::tuple{std::string{"01990000-0000-7000-8000-000000000021"}, centurion::store::console_entry_kind::command_result,
                        3},
         }) {
      auto appended =
          repository.append_entry("principal:alice", {
                                                         .id_                 = id,
                                                         .console_session_id_ = "01990000-0000-7000-8000-000000000010",
                                                         .kind_               = kind,
                                                         .commit_key_         = std::nullopt,
                                                         .content_json_       = "{}",
                                                         .created_at_         = at(offset),
                                                     });
      REQUIRE(appended.has_value());
      CHECK(appended->sequence_ == static_cast<std::uint64_t>(offset - 1));
    }
    auto page = repository.watch_page("principal:alice", "01990000-0000-7000-8000-000000000010", 0, 1);
    REQUIRE(page.has_value());
    CHECK(page->entries_.size() == 1);
    CHECK(page->has_more_);
    CHECK(page->entries_.front().sequence_ == 1);
  }
  {
    auto                                 database = open_and_migrate(test.database_path());
    centurion::store::console_repository repository(database);
    auto page = repository.watch_page("principal:alice", "01990000-0000-7000-8000-000000000010", 1, 10);
    REQUIRE(page.has_value());
    REQUIRE(page->entries_.size() == 1);
    CHECK(page->entries_.front().sequence_ == 2);
    CHECK(page->session_.last_entry_sequence_ == 2);
    auto invalid = repository.watch_page("principal:alice", "01990000-0000-7000-8000-000000000010", 3, 10);
    REQUIRE_FALSE(invalid.has_value());
    CHECK(invalid.error().code() == centurion::store::error_code::invalid_data);
  }
}

TEST_CASE("console entry persistence rejects oversized structured content before append", "[store][console][limits]") {
  workspace                            test;
  auto                                 database = open_and_migrate(test.database_path());
  centurion::store::console_repository repository(database);
  create_session(repository);
  const auto content  = std::format("{{\"text\":\"{}\"}}", std::string(128U * 1024U, 'x'));
  auto       appended = repository.append_entry("principal:alice", {.id_                 = "01990000-0000-7000-8000-000000000029",
                                                                    .console_session_id_ = "01990000-0000-7000-8000-000000000010",
                                                                    .kind_ = centurion::store::console_entry_kind::daemon_notice,
                                                                    .commit_key_   = "oversized-content",
                                                                    .content_json_ = content,
                                                                    .created_at_   = at(3)});
  REQUIRE_FALSE(appended.has_value());
  CHECK(appended.error().code() == centurion::store::error_code::invalid_data);
  auto page = repository.watch_page("principal:alice", "01990000-0000-7000-8000-000000000010", 0, 10);
  REQUIRE(page.has_value());
  CHECK(page->entries_.empty());
  CHECK(page->session_.last_entry_sequence_ == 0);
}

TEST_CASE("turn admission rolls back the loser and ledger replay is semantic", "[store][console][transaction][ledger]") {
  workspace                             test;
  auto                                  database = open_and_migrate(test.database_path());
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  centurion::store::console_repository repository(database);
  create_session(repository);

  auto first_request = identity("01990000-0000-7000-8000-000000000090");
  auto first         = admission("01990000-0000-7000-8000-000000000030", "01990000-0000-7000-8000-000000000040",
                                 "01990000-0000-7000-8000-000000000050", "01990000-0000-7000-8000-000000000051",
                                 "01990000-0000-7000-8000-000000000052", 10);
  auto admitted      = repository.admit_turn(first, first_request);
  REQUIRE(admitted.has_value());

  auto replayed = repository.admit_turn(first, first_request);
  REQUIRE(replayed.has_value());
  CHECK(replayed->id_ == admitted->id_);

  auto conflicting_identity            = first_request;
  conflicting_identity.request_sha256_ = std::string(64, 'b');
  auto semantic_conflict               = repository.admit_turn(first, conflicting_identity);
  REQUIRE_FALSE(semantic_conflict.has_value());
  CHECK(semantic_conflict.error().code() == centurion::store::error_code::conflict);

  auto loser    = admission("01990000-0000-7000-8000-000000000031", "01990000-0000-7000-8000-000000000041",
                            "01990000-0000-7000-8000-000000000060", "01990000-0000-7000-8000-000000000061",
                            "01990000-0000-7000-8000-000000000062", 20);
  auto rejected = repository.admit_turn(loser, identity("01990000-0000-7000-8000-000000000091"));
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == centurion::store::error_code::conflict);
  auto missing_run = workflows.run(loser.run_.id_);
  REQUIRE(missing_run.has_value());
  CHECK_FALSE(missing_run->has_value());
  auto page = repository.watch_page("principal:alice", first.input_entry_.console_session_id_, 0, 10);
  REQUIRE(page.has_value());
  REQUIRE(page->entries_.size() == 1);
  CHECK(page->entries_.front().id_ == first.input_entry_.id_);
}

TEST_CASE("workflow command admission rolls back every row when run creation fails",
          "[store][console][transaction][fault-boundary]") {
  workspace                            test;
  auto                                 database = open_and_migrate(test.database_path());
  centurion::store::console_repository repository(database);
  create_session(repository);
  const auto request = centurion::store::console_workflow_admission{
      .principal_     = "principal:alice",
      .request_entry_ = {.id_                 = "01990000-0000-7000-8000-000000000080",
                         .console_session_id_ = "01990000-0000-7000-8000-000000000010",
                         .kind_               = centurion::store::console_entry_kind::command_request,
                         .commit_key_         = std::nullopt,
                         .content_json_       = R"json({"text":"/workflow run"})json",
                         .created_at_         = at(20)},
      .result_entry_  = {.id_                 = "01990000-0000-7000-8000-000000000081",
                         .console_session_id_ = "01990000-0000-7000-8000-000000000010",
                         .kind_               = centurion::store::console_entry_kind::command_result,
                         .commit_key_         = std::nullopt,
                         .content_json_       = R"json({"status":"pending"})json",
                         .created_at_         = at(20)},
      .run_           = run("01990000-0000-7000-8000-000000000082", "01990000-0000-7000-8000-000000000083",
                            "01990000-0000-7000-8000-000000000084", 20),
  };
  const auto rpc    = identity("01990000-0000-7000-8000-000000000085");
  auto       failed = repository.admit_workflow(request, rpc);
  REQUIRE_FALSE(failed.has_value());

  auto before = repository.watch_page("principal:alice", request.request_entry_.console_session_id_, 0, 10);
  REQUIRE(before.has_value());
  CHECK(before->entries_.empty());
  CHECK(before->session_.last_entry_sequence_ == 0);

  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  auto retried = repository.admit_workflow(request, rpc);
  REQUIRE(retried.has_value());
  CHECK(retried->request_entry_.sequence_ == 1);
  CHECK(retried->result_entry_.sequence_ == 2);
  CHECK(retried->run_.last_event_sequence_ == 1);
  CHECK(retried->link_.run_id_ == request.run_.id_);
}

TEST_CASE("closed sessions reject input but accept one idempotent terminal output", "[store][console][response]") {
  workspace                             test;
  auto                                  database = open_and_migrate(test.database_path());
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  centurion::store::console_repository repository(database);
  create_session(repository);
  auto turn_request = admission("01990000-0000-7000-8000-000000000030", "01990000-0000-7000-8000-000000000040",
                                "01990000-0000-7000-8000-000000000050", "01990000-0000-7000-8000-000000000051",
                                "01990000-0000-7000-8000-000000000052", 10);
  REQUIRE(repository.admit_turn(turn_request, identity("01990000-0000-7000-8000-000000000090")).has_value());
  auto closed = repository.close_session("principal:alice", turn_request.input_entry_.console_session_id_, at(11));
  REQUIRE(closed.has_value());
  REQUIRE(closed->has_value());

  auto rejected_input =
      repository.append_entry("principal:alice", {
                                                     .id_                 = "01990000-0000-7000-8000-000000000032",
                                                     .console_session_id_ = turn_request.input_entry_.console_session_id_,
                                                     .kind_               = centurion::store::console_entry_kind::user_input,
                                                     .commit_key_         = std::nullopt,
                                                     .content_json_       = "{}",
                                                     .created_at_         = at(12),
                                                 });
  REQUIRE_FALSE(rejected_input.has_value());
  CHECK(rejected_input.error().code() == centurion::store::error_code::invalid_state);

  const auto response = centurion::store::console_response_commit{
      .turn_id_ = turn_request.turn_id_,
      .run_id_  = turn_request.run_.id_,
      .response_ =
          {
              .id_                 = "01990000-0000-7000-8000-000000000033",
              .console_session_id_ = turn_request.input_entry_.console_session_id_,
              .kind_               = centurion::store::console_entry_kind::assistant_output,
              .commit_key_         = turn_request.response_commit_key_,
              .content_json_       = R"json({"text":"answer"})json",
              .created_at_         = at(13),
          },
      .completed_at_ = at(13),
  };
  auto completed = repository.commit_response(response);
  REQUIRE(completed.has_value());
  CHECK(completed->status_ == centurion::store::console_turn_status::completed);
  auto replayed = repository.commit_response(response);
  REQUIRE(replayed.has_value());
  auto changed                    = response;
  changed.response_.content_json_ = R"json({"text":"different"})json";
  auto conflict                   = repository.commit_response(changed);
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().code() == centurion::store::error_code::conflict);
  auto page = repository.watch_page("principal:alice", turn_request.input_entry_.console_session_id_, 0, 10);
  REQUIRE(page.has_value());
  REQUIRE(page->entries_.size() == 2);
  CHECK(page->entries_[1].sequence_ == 2);
  for (const auto& entry : page->entries_) {
    auto hydrated_turn = repository.turn_for_entry(entry.id_);
    REQUIRE(hydrated_turn.has_value());
    REQUIRE(hydrated_turn->has_value());
    CHECK((**hydrated_turn).id_ == turn_request.turn_id_);
    CHECK((**hydrated_turn).run_id_ == turn_request.run_.id_);
    CHECK((**hydrated_turn).input_entry_id_ == turn_request.input_entry_.id_);
    CHECK((**hydrated_turn).response_entry_id_ == response.response_.id_);
    auto links = repository.run_links_for_entry(entry.id_);
    REQUIRE(links.has_value());
    REQUIRE(links->size() == 1U);
    CHECK(links->front().run_id_ == turn_request.run_.id_);
    CHECK(links->front().source_entry_id_ == turn_request.input_entry_.id_);
    CHECK(links->front().relationship_ == centurion::store::console_run_relationship::chat_turn);
  }
}

TEST_CASE("startup reconciliation follows authoritative run state and appends one notice", "[store][console][recovery]") {
  workspace                             test;
  auto                                  database = open_and_migrate(test.database_path());
  centurion::store::workflow_repository workflows(database);
  REQUIRE(workflows.insert_definition(definition()).has_value());
  centurion::store::console_repository repository(database);
  create_session(repository);
  auto request = admission("01990000-0000-7000-8000-000000000030", "01990000-0000-7000-8000-000000000040",
                           "01990000-0000-7000-8000-000000000050", "01990000-0000-7000-8000-000000000051",
                           "01990000-0000-7000-8000-000000000052", 10);
  REQUIRE(repository.admit_turn(request, identity("01990000-0000-7000-8000-000000000090")).has_value());
  REQUIRE(workflows
              .transition_run(transition(request.run_.id_, centurion::store::run_status::pending, 1,
                                         centurion::store::run_status::runnable, "01990000-0000-7000-8000-000000000101", 11))
              .has_value());
  REQUIRE(workflows
              .transition_run(transition(request.run_.id_, centurion::store::run_status::runnable, 2,
                                         centurion::store::run_status::running, "01990000-0000-7000-8000-000000000102", 12))
              .has_value());
  auto notice_factory = [&](const centurion::store::console_turn& turn, centurion::store::console_turn_status,
                            centurion::store::timestamp           now) {
    return centurion::store::new_console_entry{
        .id_                 = "01990000-0000-7000-8000-000000000070",
        .console_session_id_ = turn.console_session_id_,
        .kind_               = centurion::store::console_entry_kind::daemon_notice,
        .commit_key_         = turn.terminal_notice_commit_key_,
        .content_json_       = R"json({"code":"run_failed"})json",
        .created_at_         = now,
    };
  };
  auto active = repository.reconcile(at(13), notice_factory);
  INFO((active ? std::string_view{} : active.error().message()));
  REQUIRE(active.has_value());
  CHECK(active->updated_ == 1);
  REQUIRE(workflows
              .transition_run(transition(request.run_.id_, centurion::store::run_status::running, 3,
                                         centurion::store::run_status::failed, "01990000-0000-7000-8000-000000000104", 14))
              .has_value());
  REQUIRE(database.close().has_value());
  database      = open_and_migrate(test.database_path());
  auto terminal = repository.reconcile(at(15), notice_factory);
  INFO((terminal ? std::string_view{} : terminal.error().message()));
  REQUIRE(terminal.has_value());
  CHECK(terminal->updated_ == 1);
  CHECK(terminal->noticed_ == 1);
  auto repeated = repository.reconcile(at(16), notice_factory);
  REQUIRE(repeated.has_value());
  CHECK(repeated->inspected_ == 0);
  auto page = repository.watch_page("principal:alice", request.input_entry_.console_session_id_, 0, 10);
  REQUIRE(page.has_value());
  REQUIRE(page->entries_.size() == 2);
  CHECK(page->entries_.back().kind_ == centurion::store::console_entry_kind::daemon_notice);
  for (const auto& entry : page->entries_) {
    auto hydrated_turn = repository.turn_for_entry(entry.id_);
    REQUIRE(hydrated_turn.has_value());
    REQUIRE(hydrated_turn->has_value());
    CHECK((**hydrated_turn).id_ == request.turn_id_);
    CHECK((**hydrated_turn).run_id_ == request.run_.id_);
    CHECK((**hydrated_turn).input_entry_id_ == request.input_entry_.id_);
    CHECK((**hydrated_turn).terminal_notice_entry_id_ == page->entries_.back().id_);
    auto links = repository.run_links_for_entry(entry.id_);
    REQUIRE(links.has_value());
    REQUIRE(links->size() == 1U);
    CHECK(links->front().run_id_ == request.run_.id_);
    CHECK(links->front().source_entry_id_ == request.input_entry_.id_);
    CHECK(links->front().relationship_ == centurion::store::console_run_relationship::chat_turn);
  }
}
