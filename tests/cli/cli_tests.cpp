#include "ingress.hpp"
#include "run_service.hpp"

#include <catch2/catch_test_macros.hpp>

import centurion.cli;
import centurion.store;
import std;

namespace {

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

  /** @brief A `~/.centurion`-shaped directory this workspace owns, for `--config-dir` TCP-transport tests. */
  [[nodiscard]] auto config_directory() const -> std::filesystem::path {
    return _path / "centurion-config";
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
  auto                                  inserted = centurion::store::ensure_builtin_workflow_definition(workflows, seed_time());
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

/**
 * @brief Deterministic, uniquely-formatted UUIDv7-shaped id for a synthetic
 * history event, derived from the owning run id's trailing hex digits and a
 * per-call label so events within one test never collide.
 */
auto synthetic_event_id(std::string_view run_id, std::uint64_t label) -> std::string {
  return std::format("0198{}-0000-7000-8000-{:012x}", run_id.substr(run_id.size() - 4), label);
}

/** @brief Split non-empty, newline-separated CLI output into individual lines. */
auto split_lines(const std::string& text) -> std::vector<std::string> {
  std::vector<std::string> lines;
  std::istringstream       stream(text);
  std::string              line;
  while (std::getline(stream, line)) {
    if (!line.empty()) {
      lines.push_back(line);
    }
  }
  return lines;
}

/** @brief Commit one `pending`/`runnable`/`running` status-changed transition via a direct store connection. */
auto commit_status_changed(const std::filesystem::path& database_path, std::string_view run_id, centurion::store::run_status from,
                           centurion::store::run_status to, std::uint64_t expected_seq) -> void {
  auto connection = centurion::store::database::open(centurion::store::options{.path_ = database_path, .create_ = false});
  REQUIRE(connection.has_value());
  centurion::store::workflow_repository repository(*connection);
  auto                                  result = repository.transition_run(centurion::store::run_transition{
      .run_id_             = std::string(run_id),
      .expected_status_    = from,
      .expected_sequence_  = expected_seq,
      .target_status_      = to,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = synthetic_event_id(run_id, expected_seq),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = std::string(run_id),
      .payload_json_       = "{}",
      .created_at_         = seed_time(static_cast<std::int64_t>(expected_seq)),
  });
  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
}

/** @brief Commit the terminal `workflow.completed` transition (from `running`) via a direct store connection. */
auto commit_completed(const std::filesystem::path& database_path, std::string_view run_id, std::uint64_t expected_seq) -> void {
  auto connection = centurion::store::database::open(centurion::store::options{.path_ = database_path, .create_ = false});
  REQUIRE(connection.has_value());
  centurion::store::workflow_repository repository(*connection);
  auto                                  result = repository.transition_run(centurion::store::run_transition{
      .run_id_             = std::string(run_id),
      .expected_status_    = centurion::store::run_status::running,
      .expected_sequence_  = expected_seq,
      .target_status_      = centurion::store::run_status::completed,
      .result_json_        = R"json({"ok":true})json",
      .error_json_         = std::nullopt,
      .event_id_           = synthetic_event_id(run_id, expected_seq),
      .event_type_         = "workflow.completed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = std::string(run_id),
      .payload_json_       = R"json({"result":{"ok":true}})json",
      .created_at_         = seed_time(static_cast<std::int64_t>(expected_seq) + 10),
  });
  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
}

/**
 * @brief Drive a CLI-started run (pending at seq 1, `workflow.started`
 * already committed by `run start`) through running to completed, appending
 * three more events via direct store transitions — what a live daemon's
 * workflow supervisor would do. Returns the terminal sequence (4).
 */
auto advance_run_to_completed(const std::filesystem::path& database_path, std::string_view run_id) -> std::uint64_t {
  commit_status_changed(database_path, run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1);
  commit_status_changed(database_path, run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2);
  commit_completed(database_path, run_id, 3);
  return 4;
}

} // namespace

// Unit (tests/cli/): error->exit-code mapping over every service::error_code
// value (test-spec artifact 458, "Test surface allocation"). Table-driven
// and exhaustive by name, over centurion::cli::exit_code_for(service::error_code)
// (src/cmd/cli/ingress.hpp): the single documented mapping function for the full
// chain from a service-layer error code to the CLI's exit-code contract.
// Enum growth is caught at compile time too (the underlying switch in
// ingress.cpp has no `default:` case, so a new service::error_code member
// fails the build under -Wswitch -Werror); this test additionally pins the
// exact documented bucket/exit-code value for every existing member, which
// the compile-time exhaustiveness check alone does not guarantee (a new or
// re-pointed case could still compile while mapping to the wrong exit code).
TEST_CASE("service error code to exit code mapping is exhaustive and matches the documented contract", "[cli][exit-code][unit]") {
  using centurion::cli::exit_code_for;
  using centurion::service::error_code;

  CHECK(exit_code_for(error_code::invalid_argument) == 2);
  CHECK(exit_code_for(error_code::not_found) == 3);
  CHECK(exit_code_for(error_code::already_exists) == 4);
  CHECK(exit_code_for(error_code::conflict) == 4);
  CHECK(exit_code_for(error_code::failed_precondition) == 5);
  CHECK(exit_code_for(error_code::internal) == 1);
}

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

TEST_CASE("run start without --database selects the loopback TCP transport and fails cleanly with no daemon listening",
          "[cli][dispatch][tcp]") {
  // Transport precedence (tech-spec 468 §M4, task host-cli-tcp-client):
  // `--database` absent selects the TCP transport rather than failing usage
  // validation, so this points `--config-dir` at an isolated directory with a
  // config-file-pinned port nothing is listening on and asserts the resulting
  // connect failure is a clean, classified `internal` (exit 1) — not a usage
  // error, and not a hang.
  cli_workspace workspace;
  std::filesystem::create_directories(workspace.config_directory());
  {
    std::ofstream config_file(workspace.config_directory() / "config", std::ios::binary | std::ios::trunc);
    config_file << R"json({"port": 1})json"; // TCP port 1 is privileged/unassigned; nothing accepts on it in a test sandbox.
  }

  std::string out;
  std::string err;
  const auto  code = run_cli({"run", "start", "--config-dir", workspace.config_directory().string()}, out, err);
  CHECK(code == 1);
  CHECK(out.empty());
  CHECK_FALSE(err.empty());
}

TEST_CASE("run start against a daemon-initialized database prints the run id and status and exits 0", "[cli][run-start]") {
  cli_workspace workspace;
  initialize_database(workspace.database_path());

  std::string out;
  std::string err;
  const auto  code =
      run_cli({"run", "start", "--database", workspace.database_path().string(), "--input", R"({"goal":"x"})"}, out, err);
  CHECK(code == 0);
  CHECK(err.empty());
  CAPTURE(out);
  CHECK_FALSE(out.empty());

  // The printed line is "<run-id> <STATUS>"; extract the run id and confirm
  // the run exists in the database in a non-terminal durable state.
  std::istringstream line(out);
  std::string        run_id;
  std::string        status;
  line >> run_id >> status;
  CHECK_FALSE(run_id.empty());
  CHECK_FALSE(status.empty());

  auto connection =
      centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path(), .create_ = false});
  REQUIRE(connection.has_value());
  centurion::store::workflow_repository workflows(*connection);
  auto                                  stored = workflows.run(run_id);
  REQUIRE(stored.has_value());
  REQUIRE(stored->has_value());
  CHECK((**stored).id_ == run_id);
  CHECK((**stored).definition_id_ == centurion::store::builtin_workflow_definition_id);
}

TEST_CASE("run start re-issued with the same request id is idempotent", "[cli][run-start][idempotent]") {
  cli_workspace workspace;
  initialize_database(workspace.database_path());

  constexpr std::string_view request_id = "019c0000-0000-7000-8000-00000000aaaa";

  std::string out_first;
  std::string err_first;
  const auto  code_first =
      run_cli({"run", "start", "--database", workspace.database_path().string(), "--request-id", std::string(request_id)},
              out_first, err_first);
  CHECK(code_first == 0);
  CHECK(err_first.empty());

  std::string out_second;
  std::string err_second;
  const auto  code_second =
      run_cli({"run", "start", "--database", workspace.database_path().string(), "--request-id", std::string(request_id)},
              out_second, err_second);
  CHECK(code_second == 0);
  CHECK(err_second.empty());

  CHECK(out_first == out_second);

  std::istringstream line(out_first);
  std::string        run_id;
  std::string        status;
  line >> run_id >> status;
  REQUIRE_FALSE(run_id.empty());
  CHECK(run_id != request_id);

  auto connection =
      centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path(), .create_ = false});
  REQUIRE(connection.has_value());
  centurion::store::workflow_repository workflows(*connection);
  auto                                  stored = workflows.run(run_id);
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

TEST_CASE("run start with malformed JSON input exits with the usage code before any database write",
          "[cli][run-start][invalid]") {
  cli_workspace workspace;
  initialize_database(workspace.database_path());

  std::string out;
  std::string err;
  const auto code = run_cli({"run", "start", "--database", workspace.database_path().string(), "--input", "{not json"}, out, err);
  CHECK(code == 2);
  CHECK(out.empty());
  CAPTURE(err);
  CHECK_FALSE(err.empty());

  auto connection =
      centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path(), .create_ = false});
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
    const auto code = run_cli({"run", "show", "--database", workspace.missing_database_path().string(), "some-run-id"}, out, err);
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
    const auto  code = run_cli({"run", "show", "--database", workspace.database_path().string(), "some-run-id"}, out, err);
    CHECK(code == 5);
    CAPTURE(err);
    CHECK(err.find("centuriond --migrate-only") != std::string::npos);
  }

  SECTION("run watch") {
    std::string out;
    std::string err;
    const auto  code = run_cli({"run", "watch", "--database", workspace.database_path().string(), "some-run-id"}, out, err);
    CHECK(code == 5);
    CAPTURE(err);
    CHECK(err.find("centuriond --migrate-only") != std::string::npos);
  }
}

TEST_CASE("run show and run watch on an unknown run id exit with the not-found code", "[cli][run-show][run-watch][not-found]") {
  cli_workspace workspace;
  initialize_database(workspace.database_path());

  SECTION("run show") {
    std::string out;
    std::string err;
    const auto  code = run_cli(
        {"run", "show", "--database", workspace.database_path().string(), "019c0000-0000-7000-8000-000000000000"}, out, err);
    CHECK(code == 3);
    CHECK(out.empty());
    CAPTURE(err);
    CHECK_FALSE(err.empty());
  }

  SECTION("run watch") {
    std::string out;
    std::string err;
    const auto  code = run_cli({"run", "watch", "--database", workspace.database_path().string(),
                                "019c0000-0000-7000-8000-000000000000", "--after", "0"},
                               out, err);
    CHECK(code == 3);
    CHECK(out.empty());
    CAPTURE(err);
    CHECK_FALSE(err.empty());
  }
}

TEST_CASE("run show prints committed status, input, result, and last event sequence for a completed run",
          "[cli][run-show][happy]") {
  cli_workspace workspace;
  initialize_database(workspace.database_path());

  std::string start_out;
  std::string start_err;
  const auto  start_code =
      run_cli({"run", "start", "--database", workspace.database_path().string(), "--input", R"({"goal":"show-me"})"}, start_out,
              start_err);
  REQUIRE(start_code == 0);
  std::istringstream start_line(start_out);
  std::string        run_id;
  start_line >> run_id;
  REQUIRE_FALSE(run_id.empty());

  const auto terminal_sequence = advance_run_to_completed(workspace.database_path(), run_id);

  std::string out;
  std::string err;
  const auto  code = run_cli({"run", "show", "--database", workspace.database_path().string(), run_id}, out, err);
  CHECK(code == 0);
  CHECK(err.empty());
  CAPTURE(out);

  CHECK(out.find(run_id) != std::string::npos);
  CHECK(out.find("RUN_STATUS_COMPLETED") != std::string::npos);
  CHECK(out.find("show-me") != std::string::npos);
  CHECK(out.find(R"("ok":true)") != std::string::npos);
  CHECK(out.find(std::format("last_event_sequence: {}", terminal_sequence)) != std::string::npos);
}

TEST_CASE("run watch streams one line per committed event to terminal completion and exits 0", "[cli][run-watch][happy]") {
  cli_workspace workspace;
  initialize_database(workspace.database_path());

  std::string start_out;
  std::string start_err;
  const auto  start_code = run_cli({"run", "start", "--database", workspace.database_path().string()}, start_out, start_err);
  REQUIRE(start_code == 0);
  std::istringstream start_line(start_out);
  std::string        run_id;
  start_line >> run_id;
  REQUIRE_FALSE(run_id.empty());

  std::string  watch_out;
  std::string  watch_err;
  int          watch_code = -1;
  std::jthread watch_thread([&] {
    watch_code = run_cli({"run", "watch", "--database", workspace.database_path().string(), run_id, "--poll-interval-ms", "20"},
                         watch_out, watch_err);
  });

  // Give the watcher time to replay seq 1 (workflow.started) and enter its
  // poll wait before driving the remaining transitions live, one at a time,
  // so this proves incremental delivery rather than a terminal-time dump.
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  commit_status_changed(workspace.database_path(), run_id, centurion::store::run_status::pending,
                        centurion::store::run_status::runnable, 1);
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  commit_status_changed(workspace.database_path(), run_id, centurion::store::run_status::runnable,
                        centurion::store::run_status::running, 2);
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  commit_completed(workspace.database_path(), run_id, 3);

  watch_thread.join();
  CHECK(watch_code == 0);
  CHECK(watch_err.empty());
  CAPTURE(watch_out);

  const auto lines = split_lines(watch_out);
  REQUIRE(lines.size() == 4U);
  for (std::size_t index = 0; index < lines.size(); ++index) {
    std::istringstream line(lines[index]);
    std::uint64_t      sequence{};
    std::string        event_type;
    line >> sequence >> event_type;
    CHECK(sequence == index + 1U);
  }
  CHECK(lines.back().find("workflow.completed") != std::string::npos);
}

TEST_CASE("run watch --after resumes mid-history without gaps or duplicates", "[cli][run-watch][after]") {
  cli_workspace workspace;
  initialize_database(workspace.database_path());

  std::string start_out;
  std::string start_err;
  const auto  start_code = run_cli({"run", "start", "--database", workspace.database_path().string()}, start_out, start_err);
  REQUIRE(start_code == 0);
  std::istringstream start_line(start_out);
  std::string        run_id;
  start_line >> run_id;
  REQUIRE_FALSE(run_id.empty());

  const auto terminal_sequence = advance_run_to_completed(workspace.database_path(), run_id);

  std::string out;
  std::string err;
  const auto code = run_cli({"run", "watch", "--database", workspace.database_path().string(), run_id, "--after", "2"}, out, err);
  CHECK(code == 0);
  CHECK(err.empty());
  CAPTURE(out);

  const auto lines = split_lines(out);
  REQUIRE(lines.size() == 2U);
  std::istringstream first_line(lines[0]);
  std::istringstream second_line(lines[1]);
  std::uint64_t      first_sequence{};
  std::uint64_t      second_sequence{};
  first_line >> first_sequence;
  second_line >> second_sequence;
  CHECK(first_sequence == 3U);
  CHECK(second_sequence == terminal_sequence);
}

TEST_CASE("SIGINT during cli run watch exits promptly and cleanly", "[cli][run-watch][sigint]") {
  cli_workspace workspace;
  initialize_database(workspace.database_path());

  std::string start_out;
  std::string start_err;
  const auto  start_code = run_cli({"run", "start", "--database", workspace.database_path().string()}, start_out, start_err);
  REQUIRE(start_code == 0);
  std::istringstream start_line(start_out);
  std::string        run_id;
  start_line >> run_id;
  REQUIRE_FALSE(run_id.empty());
  // The run is left pending (only the workflow.started event exists) so
  // `run watch` has no terminal event to reach naturally; it must be
  // interrupted to exit.

  std::string watch_out;
  std::string watch_err;
  int         watch_code = -1;

  const auto   start_time = std::chrono::steady_clock::now();
  std::jthread watch_thread([&] {
    watch_code = run_cli({"run", "watch", "--database", workspace.database_path().string(), run_id, "--poll-interval-ms", "20"},
                         watch_out, watch_err);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  // Simulate the effect of a delivered SIGINT through the same seam
  // production code's signal handler uses, rather than raising a real signal
  // in-process (agent test convention).
  centurion::cli::request_watch_stop();

  watch_thread.join();
  const auto elapsed = std::chrono::steady_clock::now() - start_time;

  // Prompt: comfortably bounded above the 20 ms poll interval and the
  // watcher thread's own 20 ms observation cadence, generous for CI jitter.
  CHECK(elapsed < std::chrono::seconds(2));
  // Clean: the documented exit code for an honored stop request is 0
  // (Decision: SIGINT during watch requests the follow stop source and
  // exits cleanly; watch_run does not distinguish terminal-exit from
  // stop-requested, so both report success).
  CHECK(watch_code == 0);
  CHECK(watch_err.empty());
}
