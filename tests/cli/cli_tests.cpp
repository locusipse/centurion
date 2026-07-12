#include <catch2/catch_test_macros.hpp>

import centurion.cli;
import centurion.store;
import std;

namespace {

// The builtin `fake.echo` definition id `run start` defaults to (kept in
// sync by hand with src/daemon/app.cpp and src/cli/ingress.cpp; see task
// 5002 for the `centuriond --migrate-only` seeding gap discovered while
// writing these tests).
constexpr std::string_view builtin_definition_id     = "00000000-0000-7000-8000-0000000000f1";
constexpr std::string_view builtin_definition_source = "fake.echo(input)";
constexpr std::string_view builtin_definition_sha256 = "b14a1f3918e9c9ce468abdcd6d1e8423068b1ae79f54d4f3587a03c6da93ce6d";

class cli_workspace {
  std::filesystem::path _path;

public:
  cli_workspace()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-cli-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~cli_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  cli_workspace(const cli_workspace&)                    = delete;
  auto operator=(const cli_workspace&) -> cli_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }

  [[nodiscard]] auto missing_database_path() const -> std::filesystem::path {
    return _path / "does-not-exist.db";
  }
};

constexpr auto seed_time(std::int64_t offset = 0) -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'790'000'000'000 + offset));
}

/**
 * @brief Create a database, apply migrations, and seed the builtin echo
 * definition — what `centuriond --migrate-only` is documented to do
 * (product spec artifact 455: "Precondition: an initialized database").
 */
auto initialize_database(const std::filesystem::path& path) -> void {
  auto connection = centurion::store::database::open(centurion::store::options{.path_ = path, .create_ = true});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());

  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(*connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());

  centurion::store::workflow_repository workflows(*connection);
  auto                                  inserted = workflows.insert_definition(centurion::store::workflow_definition{
      .id_                    = std::string(builtin_definition_id),
      .name_                  = "builtin.fake-echo",
      .version_               = 1,
      .source_                = std::string(builtin_definition_source),
      .source_sha256_         = std::string(builtin_definition_sha256),
      .lua_version_           = "none",
      .engine_version_        = "fake-1",
      .capabilities_json_     = "{}",
      .default_policy_json_   = "{}",
      .origin_                = centurion::store::workflow_origin::builtin,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = seed_time(),
  });
  INFO((inserted.has_value() ? std::string_view{} : inserted.error().message()));
  REQUIRE(inserted.has_value());
}

/** @brief Create a valid, empty (unmigrated) SQLite database file. */
auto create_empty_database(const std::filesystem::path& path) -> void {
  auto connection = centurion::store::database::open(centurion::store::options{.path_ = path, .create_ = true});
  REQUIRE(connection.has_value());
}

auto run_cli(std::vector<std::string_view> arguments, std::string& out_text, std::string& err_text) -> int {
  std::ostringstream out;
  std::ostringstream err;
  const auto         code = centurion::cli::run_arguments(arguments, out, err);
  out_text                = out.str();
  err_text                = err.str();
  return code;
}

} // namespace

TEST_CASE("dispatch rejects an unknown subcommand with the usage exit code", "[cli][dispatch]") {
  std::string out;
  std::string err;
  const auto  code = run_cli({"run", "bogus", "--database", "irrelevant.db"}, out, err);
  CHECK(code == 2);
  CHECK(out.empty());
  CHECK_FALSE(err.empty());
}

TEST_CASE("dispatch rejects an unknown flag with the usage exit code", "[cli][dispatch]") {
  cli_workspace workspace;
  initialize_database(workspace.database_path());

  std::string out;
  std::string err;
  const auto  code = run_cli({"run", "start", "--database", workspace.database_path().string(), "--not-a-flag"}, out, err);
  CHECK(code == 2);
  CHECK(out.empty());
  CHECK_FALSE(err.empty());
}

TEST_CASE("dispatch rejects a missing top-level 'run' command with the usage exit code", "[cli][dispatch]") {
  std::string out;
  std::string err;
  const auto  code = run_cli({"start"}, out, err);
  CHECK(code == 2);
}

TEST_CASE("dispatch rejects a missing --database with the usage exit code", "[cli][dispatch]") {
  std::string out;
  std::string err;
  const auto  code = run_cli({"run", "start"}, out, err);
  CHECK(code == 2);
}

TEST_CASE("run start against a daemon-initialized database prints the run id and status and exits 0", "[cli][run-start]") {
  cli_workspace workspace;
  initialize_database(workspace.database_path());

  std::string out;
  std::string err;
  const auto  code = run_cli({"run", "start", "--database", workspace.database_path().string(), "--input", R"({"goal":"x"})"}, out,
                             err);
  CHECK(code == 0);
  CHECK(err.empty());
  CAPTURE(out);
  CHECK_FALSE(out.empty());

  // The printed line is "<run-id> <STATUS>"; extract the run id and confirm
  // the run exists in the database in a non-terminal durable state.
  std::istringstream line(out);
  std::string         run_id;
  std::string         status;
  line >> run_id >> status;
  CHECK_FALSE(run_id.empty());
  CHECK_FALSE(status.empty());

  auto connection = centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path(), .create_ = false});
  REQUIRE(connection.has_value());
  centurion::store::workflow_repository workflows(*connection);
  auto                                  stored = workflows.run(run_id);
  REQUIRE(stored.has_value());
  REQUIRE(stored->has_value());
  CHECK((**stored).id_ == run_id);
  CHECK((**stored).definition_id_ == builtin_definition_id);
}

TEST_CASE("run start re-issued with the same request id is idempotent", "[cli][run-start][idempotent]") {
  cli_workspace workspace;
  initialize_database(workspace.database_path());

  constexpr std::string_view request_id = "019c0000-0000-7000-8000-00000000aaaa";

  std::string out_first;
  std::string err_first;
  const auto  code_first = run_cli(
      {"run", "start", "--database", workspace.database_path().string(), "--request-id", std::string(request_id)}, out_first,
      err_first);
  CHECK(code_first == 0);
  CHECK(err_first.empty());

  std::string out_second;
  std::string err_second;
  const auto  code_second = run_cli(
      {"run", "start", "--database", workspace.database_path().string(), "--request-id", std::string(request_id)}, out_second,
      err_second);
  CHECK(code_second == 0);
  CHECK(err_second.empty());

  CHECK(out_first == out_second);

  auto connection = centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path(), .create_ = false});
  REQUIRE(connection.has_value());
  centurion::store::workflow_repository workflows(*connection);
  auto                                  stored = workflows.run(std::string(request_id));
  REQUIRE(stored.has_value());
  REQUIRE(stored->has_value());
  CHECK((**stored).last_event_sequence_ == 1);
}

TEST_CASE("run start re-issued with the same request id and different input conflicts", "[cli][run-start][conflict]") {
  cli_workspace workspace;
  initialize_database(workspace.database_path());

  constexpr std::string_view request_id = "019c0000-0000-7000-8000-00000000bbbb";

  std::string out_first;
  std::string err_first;
  const auto  code_first = run_cli({"run", "start", "--database", workspace.database_path().string(), "--request-id",
                                    std::string(request_id), "--input", R"({"goal":"a"})"},
                                   out_first, err_first);
  CHECK(code_first == 0);

  std::string out_second;
  std::string err_second;
  const auto  code_second = run_cli({"run", "start", "--database", workspace.database_path().string(), "--request-id",
                                     std::string(request_id), "--input", R"({"goal":"b"})"},
                                    out_second, err_second);
  CHECK(code_second == 4);
  CHECK_FALSE(err_second.empty());
}

TEST_CASE("run start with malformed JSON input exits with the usage code before any database write", "[cli][run-start][invalid]") {
  cli_workspace workspace;
  initialize_database(workspace.database_path());

  std::string out;
  std::string err;
  const auto  code = run_cli({"run", "start", "--database", workspace.database_path().string(), "--input", "{not json"}, out, err);
  CHECK(code == 2);
  CHECK(out.empty());
  CAPTURE(err);
  CHECK_FALSE(err.empty());

  auto connection = centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path(), .create_ = false});
  REQUIRE(connection.has_value());
  centurion::store::workflow_repository workflows(*connection);
  auto                                  runs = workflows.non_terminal_runs();
  REQUIRE(runs.has_value());
  CHECK(runs->empty());
}

TEST_CASE("run start with an unknown --definition exits with the not-found code", "[cli][run-start][not-found]") {
  cli_workspace workspace;
  initialize_database(workspace.database_path());

  std::string out;
  std::string err;
  const auto  code =
      run_cli({"run", "start", "--database", workspace.database_path().string(), "--definition", "absent-definition"}, out, err);
  CHECK(code == 3);
  CHECK(out.empty());
  CAPTURE(err);
  CHECK_FALSE(err.empty());
}

TEST_CASE("cli commands against a missing database exit with the failed-precondition code", "[cli][precondition]") {
  cli_workspace workspace;

  SECTION("run start") {
    std::string out;
    std::string err;
    const auto  code = run_cli({"run", "start", "--database", workspace.missing_database_path().string()}, out, err);
    CHECK(code == 5);
    CAPTURE(err);
    CHECK(err.find("centuriond --migrate-only") != std::string::npos);
  }

  SECTION("run show") {
    std::string out;
    std::string err;
    const auto  code =
        run_cli({"run", "show", "--database", workspace.missing_database_path().string(), "some-run-id"}, out, err);
    CHECK(code == 5);
    CAPTURE(err);
    CHECK(err.find("centuriond --migrate-only") != std::string::npos);
  }

  SECTION("run watch") {
    std::string out;
    std::string err;
    const auto  code =
        run_cli({"run", "watch", "--database", workspace.missing_database_path().string(), "some-run-id"}, out, err);
    CHECK(code == 5);
    CAPTURE(err);
    CHECK(err.find("centuriond --migrate-only") != std::string::npos);
  }
}

TEST_CASE("cli commands against an uninitialized (unmigrated) database exit with the failed-precondition code",
          "[cli][precondition]") {
  cli_workspace workspace;
  create_empty_database(workspace.database_path());

  SECTION("run start") {
    std::string out;
    std::string err;
    const auto  code = run_cli({"run", "start", "--database", workspace.database_path().string()}, out, err);
    CHECK(code == 5);
    CAPTURE(err);
    CHECK(err.find("centuriond --migrate-only") != std::string::npos);
  }

  SECTION("run show") {
    std::string out;
    std::string err;
    const auto  code =
        run_cli({"run", "show", "--database", workspace.database_path().string(), "some-run-id"}, out, err);
    CHECK(code == 5);
    CAPTURE(err);
    CHECK(err.find("centuriond --migrate-only") != std::string::npos);
  }

  SECTION("run watch") {
    std::string out;
    std::string err;
    const auto  code =
        run_cli({"run", "watch", "--database", workspace.database_path().string(), "some-run-id"}, out, err);
    CHECK(code == 5);
    CAPTURE(err);
    CHECK(err.find("centuriond --migrate-only") != std::string::npos);
  }
}

TEST_CASE("run show and run watch stubs still enforce the database precondition then report not implemented",
          "[cli][dispatch][stub]") {
  cli_workspace workspace;
  initialize_database(workspace.database_path());

  SECTION("run show") {
    std::string out;
    std::string err;
    const auto  code =
        run_cli({"run", "show", "--database", workspace.database_path().string(), "019c0000-0000-7000-8000-000000000000"}, out, err);
    CHECK(code != 0);
    CHECK(code != 2);
    CHECK(code != 5);
  }

  SECTION("run watch") {
    std::string out;
    std::string err;
    const auto  code = run_cli(
        {"run", "watch", "--database", workspace.database_path().string(), "019c0000-0000-7000-8000-000000000000", "--after", "0"},
        out, err);
    CHECK(code != 0);
    CHECK(code != 2);
    CHECK(code != 5);
  }
}
