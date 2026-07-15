#include "console_engine.hpp"
#include "ingress.hpp"
#include "tcp_listener.hpp"

#include <catch2/catch_test_macros.hpp>

import centurion.async;
import centurion.cli;
import centurion.notify;
import centurion.store;
import std;

namespace {

constexpr std::string_view valid_token = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

class cli_fixture {
  std::filesystem::path                                _path;
  centurion::notify::run_notifier                      _notifier;
  centurion::async::io_executor                        _io_executor;
  centurion::async::blocking_executor                  _blocking_executor;
  centurion::async::thread_executor                    _writer_executor;
  std::optional<centurion::store::database>            _database;
  std::optional<centurion::store::workflow_repository> _repository;
  std::unique_ptr<centurion::service::console_engine>  _console_engine;
  std::unique_ptr<centurion::service::tcp_listener>    _listener;

public:
  cli_fixture()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-cli-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(config_directory());
    auto database = centurion::store::database::open(centurion::store::options{.path_ = database_path(), .create_ = true});
    INFO((database.has_value() ? std::string_view{} : database.error().message()));
    REQUIRE(database.has_value());
    _database.emplace(std::move(*database));

    auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
    REQUIRE(migrations.has_value());
    REQUIRE(migrations->run(*_database).has_value());

    centurion::store::event_hook hook = [this](std::string_view run_id, std::uint64_t sequence) {
      _notifier.publish(run_id, sequence);
    };
    _repository.emplace(*_database, std::move(hook));
    REQUIRE(centurion::store::ensure_builtin_workflow_definition(
                *_repository, std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()))
                .has_value());
    _console_engine = std::make_unique<centurion::service::console_engine>(database_path());
    REQUIRE(_console_engine->reconcile().has_value());

    auto listener = centurion::service::tcp_listener::create(centurion::service::tcp_listener::config{
        .database_path_     = database_path(),
        .port_              = 0,
        .notifier_          = &_notifier,
        .poll_interval_     = std::chrono::milliseconds(20),
        .expected_token_    = std::string(valid_token),
        .io_executor_       = &_io_executor,
        .blocking_executor_ = &_blocking_executor,
        .writer_executor_   = &_writer_executor,
        .console_engine_    = _console_engine.get(),
    });
    INFO((listener.has_value() ? std::string_view{} : listener.error()));
    REQUIRE(listener.has_value());
    _listener = std::move(*listener);

    {
      std::ofstream config(config_directory() / "config", std::ios::binary | std::ios::trunc);
      config << std::format(R"({{"port":{}}})", _listener->port());
    }
    {
      std::ofstream token(config_directory() / "token", std::ios::binary | std::ios::trunc);
      token << valid_token << '\n';
    }
    std::filesystem::permissions(config_directory() / "token",
                                 std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace);
  }

  ~cli_fixture() {
    _listener.reset();
    _console_engine.reset();
    _repository.reset();
    _database.reset();
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  cli_fixture(const cli_fixture&)                    = delete;
  auto operator=(const cli_fixture&) -> cli_fixture& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }

  [[nodiscard]] auto config_directory() const -> std::filesystem::path {
    return _path / "config";
  }

  [[nodiscard]] auto repository() -> centurion::store::workflow_repository& {
    return *_repository;
  }
};

auto run_cli(std::vector<std::string_view> arguments, std::string& out_text, std::string& err_text) -> int {
  std::ostringstream out;
  std::ostringstream err;
  const auto         code = centurion::cli::run_arguments(arguments, out, err);
  out_text                = out.str();
  err_text                = err.str();
  return code;
}

auto run_id_from(const std::string& output) -> std::string {
  std::istringstream stream(output);
  std::string        run_id;
  stream >> run_id;
  return run_id;
}

auto transition(centurion::store::workflow_repository& repository, std::string_view run_id, centurion::store::run_status from,
                centurion::store::run_status to, std::uint64_t sequence, std::string event_type,
                std::optional<std::string> result = std::nullopt) -> void {
  auto changed = repository.transition_run(centurion::store::run_transition{
      .run_id_             = std::string(run_id),
      .expected_status_    = from,
      .expected_sequence_  = sequence,
      .target_status_      = to,
      .result_json_        = std::move(result),
      .error_json_         = std::nullopt,
      .event_id_           = std::format("019a0000-0000-7000-8000-{:012x}", sequence),
      .event_type_         = std::move(event_type),
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = std::string(run_id),
      .payload_json_       = to == centurion::store::run_status::completed ? R"({"result":{"ok":true}})" : "{}",
      .created_at_         = std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()),
  });
  INFO((changed.has_value() ? std::string_view{} : changed.error().message()));
  REQUIRE(changed.has_value());
}

} // namespace

TEST_CASE("CLI exit-code mapping is exhaustive", "[cli][exit-code][unit]") {
  using centurion::cli::exit_code_for;
  using centurion::cli::ingress_error_code;
  CHECK(exit_code_for(ingress_error_code::invalid_argument) == 2);
  CHECK(exit_code_for(ingress_error_code::not_found) == 3);
  CHECK(exit_code_for(ingress_error_code::conflict) == 4);
  CHECK(exit_code_for(ingress_error_code::failed_precondition) == 5);
  CHECK(exit_code_for(ingress_error_code::internal) == 1);
}

TEST_CASE("CLI accepts only daemon protocol transport options", "[cli][dispatch][protocol-only]") {
  std::string out;
  std::string err;
  CHECK(run_cli({"run", "start", "--database", "legacy.db"}, out, err) == 2);
  CHECK(out.empty());
  CHECK(err.find("unknown flag '--database'") != std::string::npos);
}

TEST_CASE("CLI run operations round-trip exclusively through the daemon protocol", "[cli][tcp][integration]") {
  cli_fixture                fixture;
  const auto                 config     = fixture.config_directory().string();
  constexpr std::string_view request_id = "019b0000-0000-7000-8000-000000000001";

  std::string start_out;
  std::string start_err;
  CHECK(run_cli({"run", "start", "--config-dir", config, "--request-id", request_id, "--input", R"({"goal":"x"})"}, start_out,
                start_err) == 0);
  CHECK(start_err.empty());
  const auto run_id = run_id_from(start_out);
  REQUIRE_FALSE(run_id.empty());

  std::string replay_out;
  std::string replay_err;
  CHECK(run_cli({"run", "start", "--config-dir", config, "--request-id", request_id, "--input", R"({"goal":"x"})"}, replay_out,
                replay_err) == 0);
  CHECK(run_id_from(replay_out) == run_id);

  std::string conflict_out;
  std::string conflict_err;
  CHECK(run_cli({"run", "start", "--config-dir", config, "--request-id", request_id, "--input", R"({"goal":"y"})"}, conflict_out,
                conflict_err) == 4);

  std::string show_out;
  std::string show_err;
  CHECK(run_cli({"run", "show", "--config-dir", config, run_id}, show_out, show_err) == 0);
  CHECK(show_err.empty());
  CHECK(show_out.find("run_id: " + run_id) != std::string::npos);
  CHECK(show_out.find("status: RUN_STATUS_PENDING") != std::string::npos);
}

TEST_CASE("CLI watch replays daemon events through the protocol", "[cli][run-watch][tcp]") {
  cli_fixture fixture;
  const auto  config = fixture.config_directory().string();
  std::string start_out;
  std::string start_err;
  REQUIRE(run_cli({"run", "start", "--config-dir", config}, start_out, start_err) == 0);
  const auto run_id = run_id_from(start_out);

  transition(fixture.repository(), run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
             "workflow.status_changed");
  transition(fixture.repository(), run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
             "workflow.running");
  transition(fixture.repository(), run_id, centurion::store::run_status::running, centurion::store::run_status::completed, 3,
             "workflow.completed", R"({"ok":true})");

  std::string watch_out;
  std::string watch_err;
  CHECK(run_cli({"run", "watch", "--config-dir", config, run_id, "--after", "2"}, watch_out, watch_err) == 0);
  CHECK(watch_err.empty());
  CHECK(watch_out.find("3 workflow.status_changed") != std::string::npos);
  CHECK(watch_out.find("4 workflow.completed") != std::string::npos);
  CHECK(watch_out.find("1 workflow.started") == std::string::npos);
}

TEST_CASE("SIGINT-style stop cancels a protocol watch promptly", "[cli][run-watch][sigint][tcp]") {
  cli_fixture fixture;
  const auto  config = fixture.config_directory().string();
  std::string start_out;
  std::string start_err;
  REQUIRE(run_cli({"run", "start", "--config-dir", config}, start_out, start_err) == 0);
  const auto run_id = run_id_from(start_out);

  std::string  watch_out;
  std::string  watch_err;
  int          watch_code = -1;
  const auto   started    = std::chrono::steady_clock::now();
  std::jthread watch(
      [&] { watch_code = run_cli({"run", "watch", "--config-dir", config, run_id, "--after", "1"}, watch_out, watch_err); });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  centurion::cli::request_watch_stop();
  watch.join();
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(2));
  CHECK(watch_code == 0);
  CHECK(watch_err.empty());
}
