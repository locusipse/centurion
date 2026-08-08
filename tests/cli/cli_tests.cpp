/**
 * @file
 * @brief Verifies CLI behaviour that requires a real daemon seam or a pseudo-terminal.
 *
 * The suite composes private CLI and daemon seams to exercise command routing, transport failure mapping, reconnects,
 * local controls, model/workspace operations, state reduction, and terminal rendering.
 */
#include "client_test_support.hpp"
#include "console_engine.hpp"
#include "console_ingress.hpp"
#include "grpc_ingress.hpp"
#include "tcp_ingress.hpp"
#include "ingress.hpp"
#include "tcp_listener.hpp"

#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <cerrno>
#include <centurion/v1/console.pb.h>
#include <centurion/v1/health.pb.h>
#include <centurion/v1/interaction.pb.h>
#include <centurion/v1/model.pb.h>
#include <centurion/v1/run.grpc.pb.h>
#include <centurion/v1/run.pb.h>
#include <centurion/v1/workspace.pb.h>
#include <fcntl.h>
#include <grpcpp/grpcpp.h>
#include <poll.h>
#include <signal.h>
#include <sqlite3.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#include <utmp.h>
#endif

import centurion.async;
import centurion.cli;
import centurion.cli.console_controller;
import centurion.cli.linked_run_observers;
import centurion.cli.local_controls;
import centurion.cli.repl;
import centurion.cli.tui_controls;
import centurion.cli.tui_state;
import centurion.cli.tui_theme;
import centurion.cli.tui_view;
import centurion.daemon.model;
import centurion.notify;
import centurion.store;
import centurion.test.process_warmup;
import std;


// The pty spawn helpers below copy the caller's environment before forking so
// they can hand `execve` a block with HOME already substituted, instead of
// calling the non-async-signal-safe `::setenv` in the child.
extern "C" char** environ;

namespace {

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

  auto start_listener() -> void {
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

    std::ofstream config(config_directory() / "config", std::ios::binary | std::ios::trunc);
    config << std::format(R"({{"port":{}}})", _listener->port());
  }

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
    centurion::store::model_registry_repository models(*_database);
    REQUIRE(centurion::daemon::reconcile_interactive_chat_seeds(
                models, std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()))
                .has_value());
    _console_engine = std::make_unique<centurion::service::console_engine>(database_path());
    REQUIRE(_console_engine->reconcile().has_value());

    start_listener();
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

  auto restart_listener() -> void {
    _listener.reset();
    start_listener();
  }

  auto stop_listener() -> void {
    _listener.reset();
  }

  [[nodiscard]] auto port() const -> std::uint16_t {
    return _listener->port();
  }

  auto append_failed_model_refresh(std::uint64_t ordinal) -> void {
    centurion::store::model_registry_repository models(*_database);
    const auto now = std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
    REQUIRE(models
                .record_failed_refresh({.id_                = std::format("019e0000-0000-7000-8000-{:012x}", ordinal),
                                        .source_            = centurion::store::model_discovery_source::startup,
                                        .principal_         = std::nullopt,
                                        .request_id_        = std::nullopt,
                                        .status_            = centurion::store::model_discovery_status::failed,
                                        .failure_class_     = "transport_unavailable",
                                        .catalog_digest_    = std::nullopt,
                                        .discovered_count_  = 0,
                                        .qualified_count_   = 0,
                                        .unqualified_count_ = 0,
                                        .started_at_        = now,
                                        .completed_at_      = now})
                .has_value());
  }
};

/**
 * @brief Thread-safe failure sink for the four fake projection servers' `serve` threads.
 *
 * Catch2's assertion macros mutate the shared `RunContext`, which is not thread-safe: an assertion evaluated on a
 * fixture's server thread races the test thread's own assertions. These fakes therefore never assert where they
 * detect a problem. They record it here and the fixture destructor replays it on the test thread once the server
 * thread has been joined, which is the only point at which the recording is both complete and safely readable.
 *
 * `record` returns the condition so a caller can both register the failure and use it to abandon the request:
 * `if (!failures.record(cond, "...")) { return; }` replaces what a throwing `REQUIRE` used to do for control flow.
 */

class blocking_input_buffer : public std::streambuf {
  std::mutex              _mutex;
  std::condition_variable _ready;
  std::deque<char>        _bytes;
  char                    _current{};
  bool                    _closed{};
  bool                    _waiting{};

protected:
  auto underflow() -> int_type override {
    std::unique_lock lock(_mutex);
    _waiting = true;
    _ready.notify_all();
    _ready.wait(lock, [&] { return !_bytes.empty() || _closed; });
    if (_bytes.empty()) {
      return traits_type::eof();
    }
    _current = _bytes.front();
    _bytes.pop_front();
    setg(&_current, &_current, &_current + 1);
    return traits_type::to_int_type(_current);
  }

public:
  auto wait_until_reading() -> bool {
    std::unique_lock lock(_mutex);
    return _ready.wait_for(lock, std::chrono::seconds(3), [&] { return _waiting; });
  }

  auto write(std::string_view text) -> void {
    {
      const std::scoped_lock lock(_mutex);
      _bytes.insert(_bytes.end(), text.begin(), text.end());
    }
    _ready.notify_all();
  }

  auto close() -> void {
    {
      const std::scoped_lock lock(_mutex);
      _closed = true;
    }
    _ready.notify_all();
  }
};


auto append_console_entry(const std::filesystem::path& database_path, std::string_view session_id, std::uint64_t sequence,
                          std::string_view kind, std::string_view text) -> void {
  sqlite3* connection{};
  REQUIRE(sqlite3_open(database_path.c_str(), &connection) == SQLITE_OK);
  sqlite3_stmt*              statement{};
  constexpr std::string_view sql =
      "insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at) "
      "values (?, ?, ?, ?, json_object('text', ?), ?);";
  REQUIRE(sqlite3_prepare_v2(connection, sql.data(), static_cast<int>(sql.size()), &statement, nullptr) == SQLITE_OK);
  const auto id = std::format("019b0000-0000-7000-8001-{:012x}", sequence);
  REQUIRE(sqlite3_bind_text(statement, 1, id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(statement, 2, session_id.data(), static_cast<int>(session_id.size()), SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_bind_int64(statement, 3, static_cast<sqlite3_int64>(sequence)) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(statement, 4, kind.data(), static_cast<int>(kind.size()), SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(statement, 5, text.data(), static_cast<int>(text.size()), SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_bind_int64(statement, 6, static_cast<sqlite3_int64>(sequence)) == SQLITE_OK);
  INFO(sqlite3_errmsg(connection));
  REQUIRE(sqlite3_step(statement) == SQLITE_DONE);
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
}


auto append_console_content(const std::filesystem::path& database_path, std::string_view session_id, std::uint64_t sequence,
                            std::string_view kind, std::string_view content_json) -> void {
  sqlite3* connection{};
  REQUIRE(sqlite3_open(database_path.c_str(), &connection) == SQLITE_OK);
  sqlite3_stmt*              statement{};
  constexpr std::string_view sql =
      "insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at) values (?, ?, ?, ?, ?, ?);";
  REQUIRE(sqlite3_prepare_v2(connection, sql.data(), static_cast<int>(sql.size()), &statement, nullptr) == SQLITE_OK);
  const auto id = std::format("019b0000-0000-7000-8002-{:012x}", sequence);
  REQUIRE(sqlite3_bind_text(statement, 1, id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(statement, 2, session_id.data(), static_cast<int>(session_id.size()), SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_bind_int64(statement, 3, static_cast<sqlite3_int64>(sequence)) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(statement, 4, kind.data(), static_cast<int>(kind.size()), SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(statement, 5, content_json.data(), static_cast<int>(content_json.size()), SQLITE_TRANSIENT) ==
          SQLITE_OK);
  REQUIRE(sqlite3_bind_int64(statement, 6, static_cast<sqlite3_int64>(sequence)) == SQLITE_OK);
  INFO(sqlite3_errmsg(connection));
  REQUIRE(sqlite3_step(statement) == SQLITE_DONE);
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
}

auto submit_request_count(const std::filesystem::path& database_path, std::span<const std::string> request_ids) -> int {
  sqlite3* connection{};
  REQUIRE(sqlite3_open(database_path.c_str(), &connection) == SQLITE_OK);
  sqlite3_stmt*              statement{};
  constexpr std::string_view sql =
      "select count(*) from rpc_requests where method = 'SubmitConsoleInput' and request_id in (?, ?);";
  REQUIRE(sqlite3_prepare_v2(connection, sql.data(), static_cast<int>(sql.size()), &statement, nullptr) == SQLITE_OK);
  REQUIRE(request_ids.size() == 2);
  REQUIRE(sqlite3_bind_text(statement, 1, request_ids[0].c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(statement, 2, request_ids[1].c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto count = sqlite3_column_int(statement, 0);
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return count;
}

struct durable_console_projection {
  std::optional<std::string> session_id_;
  std::optional<std::string> title_;
  std::string                session_status_;
  std::uint64_t              cursor_{};
  std::uint64_t              last_entry_sequence_{};
  std::optional<std::string> active_turn_status_;
  std::vector<std::string>   entries_;
  std::vector<std::string>   linked_runs_;

  auto operator==(const durable_console_projection&) const -> bool = default;
};

auto durable_projection(const centurion::cli::console_view_state& state) -> durable_console_projection {
  durable_console_projection result{
      .session_id_          = state.session_id_,
      .title_               = state.title_,
      .session_status_      = state.session_status_,
      .cursor_              = state.cursor_,
      .last_entry_sequence_ = state.session_last_entry_sequence_,
      .active_turn_status_  = state.active_turn_status_,
      .entries_             = {},
      .linked_runs_         = {},
  };
  for (const auto& entry : state.transcript_) {
    result.entries_.push_back(std::format("{}|{}|{}|{}|{}|{}|{}|{}|{}", entry.id_, entry.sequence_, entry.kind_,
                                          entry.turn_status_.value_or(""), entry.text_.value_or(""), entry.status_.value_or(""),
                                          entry.summary_.value_or(""), entry.run_id_.value_or(""),
                                          entry.pending_interaction_count_.value_or(0)));
  }
  for (const auto& run : state.linked_runs_) {
    result.linked_runs_.push_back(std::format("{}|{}", run.run_id_, run.relationship_));
  }
  return result;
}

auto send_committed_submit_without_reading_response(std::uint16_t port, std::string_view request_id, std::string_view session_id,
                                                    std::string_view input) -> void {
  const auto fd = ::socket(AF_INET, SOCK_STREAM, 0);
  REQUIRE(fd >= 0);
  ::sockaddr_in address{};
  address.sin_family      = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port        = htons(port);
  REQUIRE(::connect(fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0);

  ::centurion::v1::SubmitConsoleInputRequest request;
  request.set_request_id(request_id);
  request.set_console_session_id(session_id);
  request.set_input(input);
  std::string payload(valid_token);
  REQUIRE(request.AppendToString(&payload));
  std::array<unsigned char, 5> header{};
  header[0]         = 9;
  const auto length = static_cast<std::uint32_t>(payload.size());
  header[1]         = static_cast<unsigned char>((length >> 24U) & 0xffU);
  header[2]         = static_cast<unsigned char>((length >> 16U) & 0xffU);
  header[3]         = static_cast<unsigned char>((length >> 8U) & 0xffU);
  header[4]         = static_cast<unsigned char>(length & 0xffU);
  REQUIRE(::send(fd, header.data(), header.size(), 0) == static_cast<ssize_t>(header.size()));
  REQUIRE(::send(fd, payload.data(), payload.size(), 0) == static_cast<ssize_t>(payload.size()));
  REQUIRE(::shutdown(fd, SHUT_WR) == 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  ::close(fd);
}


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
  static std::atomic<std::uint64_t> event_identity{1};
  auto                              changed = repository.transition_run(centurion::store::run_transition{
      .run_id_             = std::string(run_id),
      .expected_status_    = from,
      .expected_sequence_  = sequence,
      .target_status_      = to,
      .result_json_        = std::move(result),
      .error_json_         = std::nullopt,
      .event_id_           = std::format("019a0000-0000-7000-8000-{:012x}", event_identity.fetch_add(1)),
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

enum class tui_pty_exit {
  keyboard,
  local_detach,
  cancellation,
  connection_loss,
  signal,
  controller_event,
  interaction_answer,
  delayed_intent,
  delayed_intent_cancellation,
  delayed_intent_controller_event,
  unavailable_intent,
  model_revision_reload,
  model_picker_bindings,
};

struct tui_pty_result {
  int         wait_status_{};
  termios     before_{};
  termios     after_{};
  bool        termios_observed_{};
  bool        raw_mode_observed_{};
  bool        connected_{};
  bool        restored_before_intent_finished_{};
  bool        controller_event_before_intent_finished_{};
  std::string output_;
};

auto exercise_tui_pty(tui_pty_exit requested_exit) -> tui_pty_result {
  tui_pty_result        result;
  int                   master_fd{-1};
  int                   slave_fd{-1};
  std::array<char, 128> slave_name{};
  winsize               dimensions{};
  dimensions.ws_row = 24;
  dimensions.ws_col = 100;
  if (::openpty(&master_fd, &slave_fd, slave_name.data(), nullptr, &dimensions) != 0 ||
      ::tcgetattr(slave_fd, &result.before_) != 0) {
    result.wait_status_ = -1;
    return result;
  }
  const auto child = ::fork();
  if (child == 0) {
    ::close(master_fd);
    if (::login_tty(slave_fd) != 0) {
      ::_exit(90);
    }
    // The isolated child models the shipped process rather than inheriting
    // Catch2's diagnostic signal handlers from the test runner.
    std::ignore = std::signal(SIGINT, SIG_DFL);
    std::ignore = std::signal(SIGTERM, SIG_DFL);
    centurion::cli::tui_state state;
    state.daemon_.console_.connection_ = centurion::cli::console_connection_state::connected;
    std::stop_source                 cancellation;
    std::jthread                     cancel_thread;
    centurion::cli::tui_loop_options options;
    auto                             answered       = false;
    auto                             intent_started = std::make_shared<std::atomic<bool>>(false);
    if (requested_exit == tui_pty_exit::cancellation) {
      options.cancellation_ = cancellation.get_token();
      cancel_thread         = std::jthread([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        cancellation.request_stop();
      });
    } else if (requested_exit == tui_pty_exit::connection_loss) {
      auto probes               = std::make_shared<std::atomic<unsigned int>>(0);
      options.connection_alive_ = [probes] { return probes->fetch_add(1) < 3; };
    } else if (requested_exit == tui_pty_exit::controller_event) {
      auto delivered                   = std::make_shared<std::atomic<bool>>(false);
      options.controller_event_source_ = [delivered]() -> std::optional<centurion::cli::tui_controller_event> {
        if (delivered->exchange(true)) {
          return std::nullopt;
        }
        centurion::cli::console_view_state console;
        console.connection_ = centurion::cli::console_connection_state::connected;
        console.session_id_ = "live-session-42";
        return centurion::cli::tui_console_snapshot_event{.state_ = std::move(console)};
      };
      options.cancellation_ = cancellation.get_token();
      cancel_thread         = std::jthread([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(160));
        cancellation.request_stop();
      });
    } else if (requested_exit == tui_pty_exit::interaction_answer) {
      state.daemon_.console_.commands_.push_back({.key_                 = "interaction.answer",
                                                  .path_                = {"interaction", "answer"},
                                                  .summary_             = {},
                                                  .usage_               = "/interaction answer <interaction-id> <answer>",
                                                  .mutating_            = true,
                                                  .available_           = true,
                                                  .required_capability_ = std::nullopt,
                                                  .arguments_           = {}});
      centurion::cli::console_entry_view entry;
      entry.id_                        = "entry-with-interaction";
      entry.pending_interaction_count_ = 1;
      entry.pending_interaction_ids_   = {"interaction-42"};
      state.daemon_.console_.transcript_.push_back(std::move(entry));
      options.cancellation_ = cancellation.get_token();
      options.intent_sink_  = [&](const centurion::cli::tui_controller_intent& intent) {
        answered = intent.kind_ == centurion::cli::tui_intent_kind::submit_input &&
                   intent.value_ == "/interaction answer interaction-42 yes";
        cancellation.request_stop();
      };
    } else if (requested_exit == tui_pty_exit::delayed_intent || requested_exit == tui_pty_exit::delayed_intent_cancellation ||
               requested_exit == tui_pty_exit::delayed_intent_controller_event) {
      options.intent_sink_ = [intent_started](const centurion::cli::tui_controller_intent&) {
        constexpr std::string_view started  = "INTENT_STARTED";
        constexpr std::string_view finished = "INTENT_FINISHED";
        intent_started->store(true);
        std::ignore = ::write(STDOUT_FILENO, started.data(), started.size());
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        std::ignore = ::write(STDOUT_FILENO, finished.data(), finished.size());
      };
      if (requested_exit == tui_pty_exit::delayed_intent_cancellation) {
        options.cancellation_ = cancellation.get_token();
        cancel_thread         = std::jthread([intent_started, &cancellation] {
          while (!intent_started->load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(30));
          cancellation.request_stop();
        });
      } else if (requested_exit == tui_pty_exit::delayed_intent_controller_event) {
        auto delivered                   = std::make_shared<std::atomic<bool>>(false);
        options.controller_event_source_ = [intent_started, delivered]() -> std::optional<centurion::cli::tui_controller_event> {
          if (!intent_started->load() || delivered->exchange(true)) {
            return std::nullopt;
          }
          centurion::cli::console_view_state console;
          console.connection_ = centurion::cli::console_connection_state::connected;
          console.session_id_ = "worker-blocked-live-session";
          return centurion::cli::tui_console_snapshot_event{.state_ = std::move(console)};
        };
      }
    } else if (requested_exit == tui_pty_exit::unavailable_intent) {
      options.cancellation_ = cancellation.get_token();
      options.intent_sink_  = [](const centurion::cli::tui_controller_intent&) {
        throw std::runtime_error("controller unavailable");
      };
      options.state_sink_ = [&cancellation](const centurion::cli::tui_state& reduced) {
        if (reduced.presentation_.transient_error_ == "controller unavailable") {
          constexpr std::string_view observed = "UNAVAILABLE_ERROR_REDUCED";
          std::ignore                         = ::write(STDOUT_FILENO, observed.data(), observed.size());
          cancellation.request_stop();
        }
      };
    } else if (requested_exit == tui_pty_exit::model_revision_reload) {
      state.presentation_.model_picker_open_                         = true;
      state.daemon_.model_picker_.visible_catalog_.catalog_sequence_ = 7U;
      state.daemon_.model_picker_.announced_catalog_sequence_        = 7U;
      auto delivered                                                 = std::make_shared<std::atomic<bool>>(false);
      options.controller_event_source_ = [delivered]() -> std::optional<centurion::cli::tui_controller_event> {
        if (delivered->exchange(true)) {
          return std::nullopt;
        }
        return centurion::cli::tui_model_catalog_revision_event{.sequence_ = 8U};
      };
      options.cancellation_ = cancellation.get_token();
      options.intent_sink_  = [&cancellation](const centurion::cli::tui_controller_intent& intent) {
        if (intent.kind_ == centurion::cli::tui_intent_kind::load_models && intent.operation_id_ == 1U) {
          constexpr std::string_view observed = "MODEL_REVISION_RELOAD";
          std::ignore                         = ::write(STDOUT_FILENO, observed.data(), observed.size());
          cancellation.request_stop();
        }
      };
    } else if (requested_exit == tui_pty_exit::model_picker_bindings) {
      state.presentation_.model_picker_open_             = true;
      state.daemon_.model_picker_.visible_catalog_.rows_ = {
          {.provider_           = "anthropic",
           .model_              = "claude",
           .state_              = "qualified",
           .reason_             = "selectable",
           .selection_eligible_ = true},
          {.provider_ = "openai", .model_ = "gpt", .state_ = "unavailable", .reason_ = "stale", .selection_eligible_ = true},
      };
      options.cancellation_ = cancellation.get_token();
      options.state_sink_   = [](const centurion::cli::tui_state& reduced) {
        if (!reduced.presentation_.model_picker_provider_filter_.empty() &&
            !reduced.presentation_.model_picker_state_filter_.empty()) {
          constexpr std::string_view observed = "MODEL_PICKER_FILTER_BYTES";
          std::ignore                         = ::write(STDOUT_FILENO, observed.data(), observed.size());
        }
      };
      options.intent_sink_ = [&cancellation](const centurion::cli::tui_controller_intent& intent) {
        if (intent.kind_ == centurion::cli::tui_intent_kind::refresh_models) {
          constexpr std::string_view observed = "MODEL_PICKER_REFRESH_BYTE";
          std::ignore                         = ::write(STDOUT_FILENO, observed.data(), observed.size());
          cancellation.request_stop();
        }
      };
    } else if (requested_exit == tui_pty_exit::local_detach) {
      options.intent_sink_ = [](const centurion::cli::tui_controller_intent&) {
        constexpr std::string_view unexpected = "UNEXPECTED_DAEMON_INTENT";
        std::ignore                           = ::write(STDOUT_FILENO, unexpected.data(), unexpected.size());
      };
    }
    const auto reason = centurion::cli::run_tui_event_loop(std::move(state), options);
    if (requested_exit == tui_pty_exit::interaction_answer) {
      ::_exit(answered ? 30 : 31);
    }
    ::_exit(10 + static_cast<int>(reason));
  }
  if (child < 0) {
    ::close(master_fd);
    ::close(slave_fd);
    result.wait_status_ = -1;
    return result;
  }
  ::close(slave_fd);

  std::ignore = ::fcntl(master_fd, F_SETFL, ::fcntl(master_fd, F_GETFL) | O_NONBLOCK);
  std::array<char, 4096> buffer{};
  const auto             drain_output = [&] {
    auto count = ::read(master_fd, buffer.data(), buffer.size());
    while (count > 0) {
      result.output_.append(buffer.data(), static_cast<std::size_t>(count));
      count = ::read(master_fd, buffer.data(), buffer.size());
    }
  };
  const auto action_time = std::chrono::steady_clock::now() + std::chrono::milliseconds(120);
  while (std::chrono::steady_clock::now() < action_time) {
    drain_output();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (requested_exit == tui_pty_exit::keyboard) {
    constexpr char quit = '\x11';
    std::ignore         = ::write(master_fd, &quit, 1);
  } else if (requested_exit == tui_pty_exit::local_detach) {
    constexpr std::string_view detach = "  /quit  \r";
    std::ignore                       = ::write(master_fd, detach.data(), detach.size());
  } else if (requested_exit == tui_pty_exit::signal) {
    std::ignore = ::kill(child, SIGTERM);
  } else if (requested_exit == tui_pty_exit::interaction_answer) {
    constexpr std::string_view answer_keys = "\x06\x06\x06\x06\x1b[B\ryes\r";
    std::ignore                            = ::write(master_fd, answer_keys.data(), answer_keys.size());
  } else if (requested_exit == tui_pty_exit::model_picker_bindings) {
    constexpr std::string_view picker_keys = "\x16\x0e\x04";
    std::ignore                            = ::write(master_fd, picker_keys.data(), picker_keys.size());
  } else if (requested_exit == tui_pty_exit::delayed_intent || requested_exit == tui_pty_exit::delayed_intent_cancellation ||
             requested_exit == tui_pty_exit::delayed_intent_controller_event ||
             requested_exit == tui_pty_exit::unavailable_intent) {
    constexpr std::string_view submission = "x\r";
    std::ignore                           = ::write(master_fd, submission.data(), submission.size());
  }
  if (requested_exit == tui_pty_exit::delayed_intent || requested_exit == tui_pty_exit::delayed_intent_cancellation ||
      requested_exit == tui_pty_exit::delayed_intent_controller_event) {
    const auto started_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (!result.output_.contains("INTENT_STARTED") && std::chrono::steady_clock::now() < started_deadline) {
      drain_output();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (requested_exit == tui_pty_exit::delayed_intent_controller_event) {
      const auto event_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
      while (!result.output_.contains("worker-blocked-live-session") && std::chrono::steady_clock::now() < event_deadline) {
        drain_output();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
      result.controller_event_before_intent_finished_ =
          result.output_.contains("worker-blocked-live-session") && !result.output_.contains("INTENT_FINISHED");
    }
    if (requested_exit != tui_pty_exit::delayed_intent_cancellation) {
      constexpr char quit = '\x11';
      std::ignore         = ::write(master_fd, &quit, 1);
    }
    const auto restore_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (!result.output_.contains("\x1b[?1049l") && std::chrono::steady_clock::now() < restore_deadline) {
      drain_output();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    result.restored_before_intent_finished_ =
        result.output_.contains("\x1b[?1049l") && !result.output_.contains("INTENT_FINISHED");
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  auto       waited   = ::waitpid(child, &result.wait_status_, WNOHANG);
  while (waited == 0 && std::chrono::steady_clock::now() < deadline) {
    drain_output();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    waited = ::waitpid(child, &result.wait_status_, WNOHANG);
  }
  if (waited == 0) {
    std::ignore = ::kill(child, SIGKILL);
    std::ignore = ::waitpid(child, &result.wait_status_, 0);
  }
  const auto restored_slave = ::open(slave_name.data(), O_RDWR | O_NOCTTY | O_NONBLOCK);
  if (restored_slave >= 0) {
    result.termios_observed_ = ::tcgetattr(restored_slave, &result.after_) == 0;
    ::close(restored_slave);
  }
  drain_output();
  ::close(master_fd);
  return result;
}

auto exercise_shipped_tui(const std::filesystem::path&      config_directory,
                          const std::optional<std::string>& session_id           = std::nullopt,
                          const std::function<void()>&      post_start           = {},
                          std::span<const std::string_view> expected_after_start = {}, bool send_escape = true,
                          std::string_view exit_input = {}, bool use_tui_subcommand = true,
                          std::chrono::milliseconds exit_timeout    = std::chrono::seconds(3),
                          std::chrono::milliseconds startup_timeout = std::chrono::seconds(2),
                          const std::function<void()>& post_delivery = {},
                          std::span<const std::string_view> expected_after_delivery = {}) -> tui_pty_result {
  // Paid before the pty is opened, so `startup_timeout` below budgets the CLI's
  // own startup rather than the platform's one-time first-exec validation of a
  // freshly linked image.
  centurion::test::warm_executable(CENTURION_CLI_BINARY);
  tui_pty_result result;
  const auto     default_home = config_directory.parent_path() / "default-home";
  if (!use_tui_subcommand) {
    std::error_code error;
    std::filesystem::create_directories(default_home, error);
    std::filesystem::create_directory_symlink(config_directory, default_home / ".centurion", error);
    if (error) {
      result.wait_status_ = -1;
      return result;
    }
  }
  int                   master_fd{-1};
  int                   slave_fd{-1};
  std::array<char, 128> slave_name{};
  winsize               dimensions{};
  dimensions.ws_row = 24;
  dimensions.ws_col = 100;
  if (::openpty(&master_fd, &slave_fd, slave_name.data(), nullptr, &dimensions) != 0 ||
      ::tcgetattr(slave_fd, &result.before_) != 0) {
    result.wait_status_ = -1;
    return result;
  }
  // Everything the child touches is prepared before the fork: a forked child may
  // only call async-signal-safe functions, and both the argv construction that
  // used to live below the fork and `::setenv` can wedge it on an allocator or
  // environ lock inherited locked from another thread. HOME is substituted into
  // a copy of the parent's environment here and handed to `execve`, so the
  // child's whole path from fork to exec is close/login_tty/execve and nothing
  // else. No Catch2 assertion sits between the fork and the child block either:
  // child == 0 satisfies any `>= 0` check, so such an assertion would run
  // Catch2's machinery — allocation, shared run-context mutation, stream
  // formatting — inside the child.
  std::vector<std::string> storage{CENTURION_CLI_BINARY};
  if (use_tui_subcommand) {
    storage.insert(storage.end(), {"tui", "--config-dir", config_directory.string()});
  }
  if (session_id) {
    storage.insert(storage.end(), {"--session", *session_id});
  }
  std::vector<char*> argv;
  argv.reserve(storage.size() + 1U);
  for (auto& argument : storage) {
    argv.push_back(argument.data());
  }
  argv.push_back(nullptr);

  constexpr std::string_view home_assignment = "HOME=";
  std::vector<std::string>   environment;
  for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
    if (!use_tui_subcommand && std::string_view(*entry).starts_with(home_assignment)) {
      continue;
    }
    environment.emplace_back(*entry);
  }
  if (!use_tui_subcommand) {
    environment.emplace_back(std::format("{}{}", home_assignment, default_home.string()));
  }
  std::vector<char*> envp;
  envp.reserve(environment.size() + 1U);
  for (auto& variable : environment) {
    envp.push_back(variable.data());
  }
  envp.push_back(nullptr);

  const auto child = ::fork();
  if (child == 0) {
    ::close(master_fd);
    if (::login_tty(slave_fd) != 0) {
      ::_exit(90);
    }
    ::execve(CENTURION_CLI_BINARY, argv.data(), envp.data());
    ::_exit(91);
  }
  if (child < 0) {
    ::close(master_fd);
    ::close(slave_fd);
    result.wait_status_ = -1;
    return result;
  }
  ::close(slave_fd);
  std::ignore = ::fcntl(master_fd, F_SETFL, ::fcntl(master_fd, F_GETFL) | O_NONBLOCK);
  std::array<char, 4096> buffer{};
  const auto             drain_output = [&] {
    auto count = ::read(master_fd, buffer.data(), buffer.size());
    while (count > 0) {
      result.output_.append(buffer.data(), static_cast<std::size_t>(count));
      count = ::read(master_fd, buffer.data(), buffer.size());
    }
  };
  constexpr std::string_view connected_frame = "\xE2\x97\x8F connected";
  const auto                 ready_deadline  = std::chrono::steady_clock::now() + startup_timeout;
  while (!result.output_.contains(connected_frame) && std::chrono::steady_clock::now() < ready_deadline) {
    drain_output();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  drain_output();
  result.connected_ = result.output_.contains(connected_frame);
  if (post_start && result.connected_) {
    post_start();
  }
  const auto wait_for_delivery = [&result, &drain_output](std::span<const std::string_view> expected) {
    const auto delivered = [&] {
      return std::ranges::all_of(expected,
                               [&result](std::string_view expected) { return result.output_.contains(expected); });
    };
    const auto delivery_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (!delivered() && std::chrono::steady_clock::now() < delivery_deadline) {
      drain_output();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return delivered();
  };
  if (wait_for_delivery(expected_after_start) && post_delivery) {
    post_delivery();
    std::ignore = wait_for_delivery(expected_after_delivery);
  }
  if (!exit_input.empty()) {
    std::ignore = ::write(master_fd, exit_input.data(), exit_input.size());
  } else if (send_escape) {
    constexpr char quit = '\x11';
    std::ignore         = ::write(master_fd, &quit, 1);
  }
  const auto exit_deadline = std::chrono::steady_clock::now() + exit_timeout;
  auto       waited        = ::waitpid(child, &result.wait_status_, WNOHANG);
  while (waited == 0 && std::chrono::steady_clock::now() < exit_deadline) {
    drain_output();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    waited = ::waitpid(child, &result.wait_status_, WNOHANG);
  }
  if (waited == 0) {
    std::ignore = ::kill(child, SIGKILL);
    std::ignore = ::waitpid(child, &result.wait_status_, 0);
  }
  const auto restored_slave = ::open(slave_name.data(), O_RDWR | O_NOCTTY | O_NONBLOCK);
  if (restored_slave >= 0) {
    result.termios_observed_ = ::tcgetattr(restored_slave, &result.after_) == 0;
    ::close(restored_slave);
  }
  drain_output();
  ::close(master_fd);
  return result;
}

auto exercise_shipped_repl(const std::filesystem::path& config_directory, std::string_view session_id,
                           std::string_view exit_input) -> tui_pty_result {
  // Paid before the pty is opened, for the same reason as the TUI harness: the
  // prompt deadline below must not absorb first-exec image validation.
  centurion::test::warm_executable(CENTURION_CLI_BINARY);
  tui_pty_result        result;
  int                   master_fd{-1};
  int                   slave_fd{-1};
  std::array<char, 128> slave_name{};
  winsize               dimensions{};
  dimensions.ws_row = 24;
  dimensions.ws_col = 100;
  if (::openpty(&master_fd, &slave_fd, slave_name.data(), nullptr, &dimensions) != 0 ||
      ::tcgetattr(slave_fd, &result.before_) != 0) {
    result.wait_status_ = -1;
    return result;
  }
  // argv is built before the fork for the same reason as the TUI harness above:
  // the two `std::string` allocations that used to sit between `fork` and
  // `execl` are not async-signal-safe. This child inherits the parent's
  // environment unchanged, so `execv` is enough — no envp block is needed.
  std::vector<std::string> storage{CENTURION_CLI_BINARY, "repl", "--config-dir", config_directory.string(), "--session",
                                   std::string(session_id)};
  std::vector<char*>       argv;
  argv.reserve(storage.size() + 1U);
  for (auto& argument : storage) {
    argv.push_back(argument.data());
  }
  argv.push_back(nullptr);

  const auto child = ::fork();
  if (child == 0) {
    ::close(master_fd);
    if (::login_tty(slave_fd) != 0) {
      ::_exit(90);
    }
    ::execv(CENTURION_CLI_BINARY, argv.data());
    ::_exit(91);
  }
  if (child < 0) {
    ::close(master_fd);
    ::close(slave_fd);
    result.wait_status_ = -1;
    return result;
  }

  std::ignore = ::fcntl(master_fd, F_SETFL, ::fcntl(master_fd, F_GETFL) | O_NONBLOCK);
  std::array<char, 4096> buffer{};
  const auto             drain_output = [&] {
    auto count = ::read(master_fd, buffer.data(), buffer.size());
    while (count > 0) {
      result.output_.append(buffer.data(), static_cast<std::size_t>(count));
      count = ::read(master_fd, buffer.data(), buffer.size());
    }
  };

  const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!result.output_.contains("centurion> ") && std::chrono::steady_clock::now() < ready_deadline) {
    drain_output();
    termios active{};
    if (::tcgetattr(slave_fd, &active) == 0 && (active.c_lflag & (ICANON | ECHO | ISIG)) == 0) {
      result.raw_mode_observed_ = true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  std::ignore = ::write(master_fd, exit_input.data(), exit_input.size());

  const auto exit_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  auto       waited        = ::waitpid(child, &result.wait_status_, WNOHANG);
  while (waited == 0 && std::chrono::steady_clock::now() < exit_deadline) {
    drain_output();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    waited = ::waitpid(child, &result.wait_status_, WNOHANG);
  }
  if (waited == 0) {
    std::ignore = ::kill(child, SIGKILL);
    std::ignore = ::waitpid(child, &result.wait_status_, 0);
  }
  ::close(slave_fd);
  const auto restored_slave = ::open(slave_name.data(), O_RDWR | O_NOCTTY | O_NONBLOCK);
  if (restored_slave >= 0) {
    result.termios_observed_ = ::tcgetattr(restored_slave, &result.after_) == 0;
    ::close(restored_slave);
  }
  drain_output();
  ::close(master_fd);
  return result;
}

struct routed_invocation {
  int         status_{-1};
  std::string output_;
};

// `centurion::cli::run` decides between the TUI and an explicit verb by
// inspecting `isatty`, so its routing contract can only be exercised under a
// real terminal. The child adopts a pty as its controlling terminal, chdirs
// into a scratch directory so any layout a route creates stays disposable,
// and calls the shipped entry point.
auto run_under_terminal(const std::filesystem::path& working_directory, std::vector<std::string> arguments) -> routed_invocation {
  routed_invocation     result;
  int                   master_fd{-1};
  int                   slave_fd{-1};
  std::array<char, 128> slave_name{};
  winsize               dimensions{};
  dimensions.ws_row = 24;
  dimensions.ws_col = 100;
  if (::openpty(&master_fd, &slave_fd, slave_name.data(), nullptr, &dimensions) != 0) {
    return result;
  }
  const auto child = ::fork();
  if (child == 0) {
    ::close(master_fd);
    if (::login_tty(slave_fd) != 0 || ::chdir(working_directory.c_str()) != 0) {
      ::_exit(90);
    }
    std::vector<std::string> storage{"centurion"};
    storage.insert(storage.end(), arguments.begin(), arguments.end());
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1U);
    for (auto& argument : storage) {
      argv.push_back(argument.data());
    }
    argv.push_back(nullptr);
    ::_exit(centurion::cli::run(static_cast<int>(storage.size()), argv.data()));
  }
  ::close(slave_fd);
  std::array<char, 4096> buffer{};
  for (;;) {
    const auto count = ::read(master_fd, buffer.data(), buffer.size());
    if (count <= 0) {
      break;
    }
    result.output_.append(buffer.data(), static_cast<std::size_t>(count));
  }
  ::close(master_fd);
  int status{};
  ::waitpid(child, &status, 0);
  result.status_ = status;
  return result;
}


} // namespace

TEST_CASE("protocol clients fail closed on a gRPC endpoint that is not a canonical owner transport",
          "[cli][grpc][capability][no-local-execution]") {
  // A network target is refused before any RPC is attempted: the CLI only
  // speaks to a same-host owner transport.
  centurion::cli::grpc_endpoint insecure_network;
  insecure_network.target_   = "127.0.0.1:50051";
  insecure_network.deadline_ = std::chrono::milliseconds(25);
  const auto rejected_network = centurion::cli::start_run_over_grpc(insecure_network, {});
  REQUIRE_FALSE(rejected_network.has_value());
  CHECK(rejected_network.error().code_ == centurion::cli::ingress_error_code::invalid_argument);

  cli_fixture fixture;
  {
    std::ofstream profile(fixture.config_directory() / "client.json", std::ios::binary | std::ios::trunc);
    profile
        << R"json({"schema_version":1,"transport":"unix","target":"unix:/definitely/not/a/daemon.sock","deadline_ms":25})json";
  }

  const auto endpoint = centurion::cli::resolve_grpc_endpoint(fixture.config_directory());
  REQUIRE(endpoint.has_value());

  // An unreachable but well-formed endpoint fails closed rather than
  // synthesizing a locally believed capability.
  centurion::cli::console_controller controller(fixture.config_directory());
  const auto                         connected = controller.connect();
  REQUIRE_FALSE(connected.has_value());
  CHECK(connected.error().code_ == centurion::cli::ingress_error_code::failed_precondition);
  CHECK(connected.error().message_.find("does not expose the ConsoleService unary capability") != std::string::npos);
}

TEST_CASE("an interactive terminal routes a leading global option to its verb", "[cli][tui][routing]") {
  const auto workspace = std::filesystem::temp_directory_path() /
                         std::format("centurion-routing-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  std::filesystem::create_directories(workspace);

  const auto verb = run_under_terminal(workspace, {"--config-dir", (workspace / "cfg").string(), "run", "show", "some-run-id"});
  CHECK(verb.output_.find("is centuriond running") != std::string::npos);

  // The same flag with no verb after it remains a TUI launch.
  const auto bare = run_under_terminal(workspace, {"--config-dir", (workspace / "cfg").string()});
  CHECK(bare.output_.find("is centuriond running") == std::string::npos);

  // `run` here is the option's value, not the verb — only the grammar knows
  // that `--config-dir` consumes the next token, which is why the routing
  // asks it instead of scanning for a verb-shaped word.
  const auto value_named_like_a_verb = run_under_terminal(workspace, {"--config-dir", "run"});
  CHECK(value_named_like_a_verb.output_.find("is centuriond running") == std::string::npos);

  std::error_code ignored;
  std::filesystem::remove_all(workspace, ignored);
}

TEST_CASE("workspace protocol client lists, explicitly selects, renders safe state, and never infers cwd",
          "[cli][workspace][integration][tui]") {
  cli_fixture fixture;
  const auto  config = fixture.config_directory();
  const auto  root   = config.parent_path() / "workspace-root";
  std::filesystem::create_directories(root);

  const std::array   register_arguments{std::string_view("workspace"),    std::string_view("register"),
                                        std::string_view("--config-dir"), std::string_view(config.c_str()),
                                        std::string_view("--mode"),       std::string_view("host-native"),
                                        std::string_view("--path"),       std::string_view(root.c_str()),
                                        std::string_view("--name"),       std::string_view("Project")};
  std::ostringstream registered;
  std::ostringstream errors;
  const auto         registration_exit = centurion::cli::run_arguments(register_arguments, registered, errors);
  INFO(errors.str());
  REQUIRE(registration_exit == 0);
  CHECK_FALSE(registered.str().contains(root.string()));
  const auto id_begin     = registered.str().find("workspace_id: ") + std::string_view("workspace_id: ").size();
  const auto id_end       = registered.str().find('\n', id_begin);
  const auto workspace_id = registered.str().substr(id_begin, id_end - id_begin);

  centurion::cli::console_controller controller(config);
  REQUIRE(controller.connect().has_value());
  REQUIRE(controller.create_session().has_value());
  CHECK_FALSE(controller.state().selected_workspace_.has_value());
  REQUIRE(controller.submit("/workspace list").has_value());
  REQUIRE(controller.state().workspaces_.size() == 1);
  REQUIRE(controller.submit(std::format("/workspace select {} 1", workspace_id)).has_value());
  REQUIRE(controller.state().selected_workspace_.has_value());
  CHECK(controller.state().selected_workspace_->id_ == workspace_id);
  CHECK(controller.state().selected_workspace_->revision_ == 1);

  centurion::cli::tui_state state;
  state.daemon_.console_ = controller.state();
  const auto frame       = centurion::cli::render_tui_frame(state, {.columns_ = 120, .rows_ = 40});
  CHECK(frame.contains(workspace_id));
  CHECK(frame.contains("r1"));

  const auto second_root = config.parent_path() / "workspace-root-two";
  std::filesystem::create_directories(second_root);
  const auto endpoint = centurion::cli::resolve_tcp_endpoint(config);
  REQUIRE(endpoint.has_value());
  auto second = centurion::cli::register_host_workspace_over_tcp(*endpoint, "019b0000-0000-7000-8000-000000000010",
                                                                 second_root.string(), "Second");
  REQUIRE(second.has_value());
  auto disabled = centurion::cli::unregister_workspace_over_tcp(*endpoint, "019b0000-0000-7000-8000-000000000011", second->id_,
                                                                second->revision_);
  REQUIRE(disabled.has_value());
  CHECK(disabled->status_ == "WORKSPACE_STATUS_DISABLED");

  fixture.restart_listener();
  REQUIRE(controller.connect().has_value());
  REQUIRE(controller.state().selected_workspace_.has_value());
  CHECK(controller.state().selected_workspace_->id_ == workspace_id);
  REQUIRE(controller.create_session().has_value());
  CHECK_FALSE(controller.state().selected_workspace_.has_value());
}

TEST_CASE("workspace commands refuse loopback fallback for a selected gRPC profile",
          "[cli][grpc][workspace][no-local-execution]") {
  cli_fixture fixture;
  {
    std::ofstream profile(fixture.config_directory() / "client.json", std::ios::binary | std::ios::trunc);
    profile << R"json({"schema_version":1,"transport":"unix","target":"unix:/definitely/not/a/daemon.sock"})json";
  }

  std::string out;
  std::string err;
  CHECK(run_cli({"workspace", "list", "--config-dir", fixture.config_directory().string()}, out, err) == 5);
  CHECK(out.empty());
  CHECK(err == "selected gRPC listener does not expose WorkspaceService; refusing a loopback fallback\n");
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
  CHECK(start_out == std::format("{} RUN_STATUS_PENDING\n", run_id));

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
  CHECK(show_out ==
        std::format("run_id: {}\nstatus: RUN_STATUS_PENDING\ninput: {{\"goal\":\"x\"}}\nlast_event_sequence: 1\n", run_id));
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

TEST_CASE("FTXUI adapter restores PTY modes and alternate screen on every owned exit path", "[cli][tui][terminal][pty]") {
  for (const auto requested_exit : {tui_pty_exit::keyboard, tui_pty_exit::cancellation, tui_pty_exit::connection_loss}) {
    const auto result = exercise_tui_pty(requested_exit);
    INFO(static_cast<int>(requested_exit));
    REQUIRE(result.wait_status_ != -1);
    REQUIRE(WIFEXITED(result.wait_status_));
    REQUIRE(result.termios_observed_);
    const auto expected_reason = requested_exit == tui_pty_exit::keyboard ? centurion::cli::tui_loop_exit_reason::normal
                                 : requested_exit == tui_pty_exit::cancellation
                                     ? centurion::cli::tui_loop_exit_reason::cancellation
                                     : centurion::cli::tui_loop_exit_reason::connection_lost;
    CHECK(WEXITSTATUS(result.wait_status_) == 10 + static_cast<int>(expected_reason));
    CHECK(result.after_.c_iflag == result.before_.c_iflag);
    CHECK(result.after_.c_lflag == result.before_.c_lflag);
    CHECK(result.after_.c_oflag == result.before_.c_oflag);
    CHECK(result.output_.contains("\x1b[?1049h"));
    CHECK(result.output_.contains("\x1b[?1049l"));
  }
}

TEST_CASE("FTXUI exact slash detach bypasses daemon intents and restores the terminal",
          "[cli][tui][local-control][terminal][pty]") {
  const auto result = exercise_tui_pty(tui_pty_exit::local_detach);
  REQUIRE(result.wait_status_ != -1);
  REQUIRE(WIFEXITED(result.wait_status_));
  REQUIRE(result.termios_observed_);
  CHECK(WEXITSTATUS(result.wait_status_) == 10 + static_cast<int>(centurion::cli::tui_loop_exit_reason::local_detach));
  CHECK_FALSE(result.output_.contains("UNEXPECTED_DAEMON_INTENT"));
  CHECK(result.after_.c_iflag == result.before_.c_iflag);
  CHECK(result.after_.c_lflag == result.before_.c_lflag);
  CHECK(result.after_.c_oflag == result.before_.c_oflag);
  CHECK(result.output_.contains("\x1b[?1049h"));
  CHECK(result.output_.contains("\x1b[?1049l"));
}

TEST_CASE("FTXUI remains responsive and restores the terminal while a controller intent is delayed",
          "[cli][tui][terminal][pty][responsiveness]") {
  const auto result = exercise_tui_pty(tui_pty_exit::delayed_intent);
  REQUIRE(result.wait_status_ != -1);
  REQUIRE(WIFEXITED(result.wait_status_));
  REQUIRE(result.termios_observed_);
  CHECK(WEXITSTATUS(result.wait_status_) == 10 + static_cast<int>(centurion::cli::tui_loop_exit_reason::normal));
  CHECK(result.output_.contains("INTENT_STARTED"));
  CHECK(result.output_.contains("INTENT_FINISHED"));
  CHECK(result.restored_before_intent_finished_);
  CHECK(result.after_.c_iflag == result.before_.c_iflag);
  CHECK(result.after_.c_lflag == result.before_.c_lflag);
  CHECK(result.after_.c_oflag == result.before_.c_oflag);
}

TEST_CASE("FTXUI cancellation restores the terminal promptly and joins a delayed intent during cleanup",
          "[cli][tui][terminal][pty][responsiveness][cancellation]") {
  const auto result = exercise_tui_pty(tui_pty_exit::delayed_intent_cancellation);
  REQUIRE(result.wait_status_ != -1);
  REQUIRE(WIFEXITED(result.wait_status_));
  REQUIRE(result.termios_observed_);
  CHECK(WEXITSTATUS(result.wait_status_) == 10 + static_cast<int>(centurion::cli::tui_loop_exit_reason::cancellation));
  CHECK(result.output_.contains("INTENT_STARTED"));
  CHECK(result.output_.contains("INTENT_FINISHED"));
  CHECK(result.restored_before_intent_finished_);
  CHECK(result.after_.c_iflag == result.before_.c_iflag);
  CHECK(result.after_.c_lflag == result.before_.c_lflag);
  CHECK(result.after_.c_oflag == result.before_.c_oflag);
}

TEST_CASE("FTXUI redraws live controller events while its intent consumer is blocked",
          "[cli][tui][adapter][pty][responsiveness][controller-event]") {
  const auto result = exercise_tui_pty(tui_pty_exit::delayed_intent_controller_event);
  REQUIRE(result.wait_status_ != -1);
  REQUIRE(WIFEXITED(result.wait_status_));
  CHECK(WEXITSTATUS(result.wait_status_) == 10 + static_cast<int>(centurion::cli::tui_loop_exit_reason::normal));
  CHECK(result.output_.contains("INTENT_STARTED"));
  CHECK(result.output_.contains("INTENT_FINISHED"));
  CHECK(result.controller_event_before_intent_finished_);
  CHECK(result.output_.contains("worker-blocked-live-session"));
}

TEST_CASE("FTXUI posts and reduces a thrown unavailable intent consumer error", "[cli][tui][adapter][pty][intent-error]") {
  const auto result = exercise_tui_pty(tui_pty_exit::unavailable_intent);
  REQUIRE(result.wait_status_ != -1);
  REQUIRE(WIFEXITED(result.wait_status_));
  CHECK(WEXITSTATUS(result.wait_status_) == 10 + static_cast<int>(centurion::cli::tui_loop_exit_reason::cancellation));
  CHECK(result.output_.contains("UNAVAILABLE_ERROR_REDUCED"));
  CHECK(result.output_.contains("controller unavailable"));
  CHECK(result.output_.contains("\x1b[?1049l"));
}

TEST_CASE("FTXUI handled signal restores PTY modes and alternate screen before propagation",
          "[cli][tui][terminal][signal][pty]") {
  const auto result = exercise_tui_pty(tui_pty_exit::signal);
  REQUIRE(result.wait_status_ != -1);
  REQUIRE(WIFSIGNALED(result.wait_status_));
  REQUIRE(result.termios_observed_);
  CHECK(WTERMSIG(result.wait_status_) == SIGTERM);
  CHECK(result.after_.c_iflag == result.before_.c_iflag);
  CHECK(result.after_.c_lflag == result.before_.c_lflag);
  CHECK(result.after_.c_oflag == result.before_.c_oflag);
  CHECK(result.output_.contains("\x1b[?1049h"));
  CHECK(result.output_.contains("\x1b[?1049l"));
}

TEST_CASE("FTXUI adapter applies live controller snapshots inside the running loop", "[cli][tui][adapter][pty]") {
  const auto result = exercise_tui_pty(tui_pty_exit::controller_event);
  REQUIRE(WIFEXITED(result.wait_status_));
  CHECK(WEXITSTATUS(result.wait_status_) == 10 + static_cast<int>(centurion::cli::tui_loop_exit_reason::cancellation));
  CHECK(result.output_.contains("live-session-42"));
}

TEST_CASE("open model picker turns catalog watch revisions into authoritative reload intents",
          "[cli][tui][models][picker][watch][integration][pty]") {
  const auto result = exercise_tui_pty(tui_pty_exit::model_revision_reload);
  REQUIRE(WIFEXITED(result.wait_status_));
  CHECK(WEXITSTATUS(result.wait_status_) == 10 + static_cast<int>(centurion::cli::tui_loop_exit_reason::cancellation));
  CHECK(result.output_.contains("MODEL_REVISION_RELOAD"));
  CHECK(result.output_.contains("\x1b[?1049l"));
}

TEST_CASE("model picker provider state and refresh controls are reachable as raw PTY bytes",
          "[cli][tui][model-picker][bindings][terminal][pty]") {
  const auto result = exercise_tui_pty(tui_pty_exit::model_picker_bindings);
  REQUIRE(WIFEXITED(result.wait_status_));
  CHECK(WEXITSTATUS(result.wait_status_) == 10 + static_cast<int>(centurion::cli::tui_loop_exit_reason::cancellation));
  CHECK(result.output_.contains("MODEL_PICKER_FILTER_BYTES"));
  CHECK(result.output_.contains("MODEL_PICKER_REFRESH_BYTE"));
  CHECK(result.output_.contains("\x1b[?1049l"));
}

TEST_CASE("shipped centurion tui command connects to the daemon and exits cleanly", "[cli][tui][black-box][pty]") {
  cli_fixture fixture;
  const auto  result = exercise_shipped_tui(fixture.config_directory());
  REQUIRE(result.wait_status_ != -1);
  REQUIRE(WIFEXITED(result.wait_status_));
  REQUIRE(result.termios_observed_);
  CHECK(WEXITSTATUS(result.wait_status_) == 0);
  CHECK(result.after_.c_iflag == result.before_.c_iflag);
  CHECK(result.after_.c_lflag == result.before_.c_lflag);
  CHECK(result.after_.c_oflag == result.before_.c_oflag);
  CHECK(result.output_.contains("CENTURION"));
  CHECK(result.output_.contains("● connected"));
  CHECK(result.output_.contains("Chat"));
  CHECK_FALSE(result.output_.contains(valid_token));
  CHECK(result.output_.contains("\x1b[?1049h"));
  CHECK(result.output_.contains("\x1b[?1049l"));
}

TEST_CASE("bare interactive centurion invocation defaults to the TUI", "[cli][tui][default][black-box][pty]") {
  cli_fixture fixture;
  const auto  result = exercise_shipped_tui(fixture.config_directory(), std::nullopt, {}, {}, true, {}, false);
  REQUIRE(result.wait_status_ != -1);
  REQUIRE(WIFEXITED(result.wait_status_));
  REQUIRE(result.termios_observed_);
  CHECK(WEXITSTATUS(result.wait_status_) == 0);
  CHECK(result.after_.c_iflag == result.before_.c_iflag);
  CHECK(result.after_.c_lflag == result.before_.c_lflag);
  CHECK(result.after_.c_oflag == result.before_.c_oflag);
  CHECK(result.output_.contains("CENTURION"));
  CHECK(result.output_.contains("● connected"));
  CHECK(result.output_.contains("\x1b[?1049h"));
  CHECK(result.output_.contains("\x1b[?1049l"));
}

TEST_CASE("shipped centurion repl selects raw PTY editing and slash detach restores the terminal without durable effects",
          "[cli][repl][black-box][pty][raw-mode][local-control]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("shipped REPL PTY").has_value());
  REQUIRE(setup.submit(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id)).has_value());
  const auto session_id = *setup.state().session_id_;
  const auto cursor     = setup.state().session_last_entry_sequence_;
  REQUIRE(setup.state().linked_runs_.size() == 1U);
  const auto run_id = setup.state().linked_runs_.front().run_id_;
  auto       before = fixture.repository().run(run_id);
  REQUIRE(before.has_value());
  REQUIRE(before->has_value());

  const auto result = exercise_shipped_repl(fixture.config_directory(), session_id, "discarded\x03  /exit  \r");
  REQUIRE(result.wait_status_ != -1);
  REQUIRE(WIFEXITED(result.wait_status_));
  REQUIRE(result.termios_observed_);
  CHECK(WEXITSTATUS(result.wait_status_) == 0);
  CHECK(result.raw_mode_observed_);
  CHECK(result.after_.c_iflag == result.before_.c_iflag);
  CHECK(result.after_.c_lflag == result.before_.c_lflag);
  CHECK(result.after_.c_oflag == result.before_.c_oflag);
  CHECK_FALSE(result.output_.contains(valid_token));

  centurion::cli::console_controller observed(fixture.config_directory());
  REQUIRE(observed.select_session(session_id).has_value());
  CHECK(observed.state().session_status_ == "CONSOLE_SESSION_STATUS_OPEN");
  CHECK(observed.state().session_last_entry_sequence_ == cursor);
  auto after = fixture.repository().run(run_id);
  REQUIRE(after.has_value());
  REQUIRE(after->has_value());
  CHECK((**after).status_ == (**before).status_);
  CHECK((**after).last_event_sequence_ == (**before).last_event_sequence_);
}

TEST_CASE("shipped TUI slash detach leaves its durable session and linked run unchanged",
          "[cli][tui][local-control][black-box][pty]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("TUI slash detach").has_value());
  REQUIRE(setup.submit(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id)).has_value());
  const auto session_id = *setup.state().session_id_;
  const auto cursor     = setup.state().session_last_entry_sequence_;
  REQUIRE(setup.state().linked_runs_.size() == 1U);
  const auto run_id = setup.state().linked_runs_.front().run_id_;
  auto       before = fixture.repository().run(run_id);
  REQUIRE(before.has_value());
  REQUIRE(before->has_value());

  const auto result = exercise_shipped_tui(fixture.config_directory(), session_id, {}, {}, false, " /exit  \r");
  REQUIRE(result.wait_status_ != -1);
  REQUIRE(WIFEXITED(result.wait_status_));
  REQUIRE(result.termios_observed_);
  CHECK(WEXITSTATUS(result.wait_status_) == 0);
  CHECK(result.after_.c_iflag == result.before_.c_iflag);
  CHECK(result.after_.c_lflag == result.before_.c_lflag);
  CHECK(result.after_.c_oflag == result.before_.c_oflag);
  CHECK(result.output_.contains("\x1b[?1049l"));

  centurion::cli::console_controller observed(fixture.config_directory());
  REQUIRE(observed.select_session(session_id).has_value());
  CHECK(observed.state().session_status_ == "CONSOLE_SESSION_STATUS_OPEN");
  CHECK(observed.state().session_last_entry_sequence_ == cursor);
  auto after = fixture.repository().run(run_id);
  REQUIRE(after.has_value());
  REQUIRE(after->has_value());
  CHECK((**after).status_ == (**before).status_);
  CHECK((**after).last_event_sequence_ == (**before).last_event_sequence_);
}

TEST_CASE("shipped centurion tui follows post-start console and linked-run events with its session catalog",
          "[cli][tui][black-box][pty][follow][linked-run][sessions]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("catalog first").has_value());
  REQUIRE(setup.create_session("catalog selected").has_value());
  const auto  selected_session = *setup.state().session_id_;
  std::string run_id;

  const std::array<std::string_view, 3> expected{"post-start console event", "RUN_STATUS_RUNNING", selected_session};
  const auto                            result = exercise_shipped_tui(
      fixture.config_directory(), selected_session,
      [&] {
        REQUIRE(setup.submit(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id)).has_value());
        REQUIRE(setup.state().linked_runs_.size() == 1);
        run_id = setup.state().linked_runs_.front().run_id_;
        append_console_entry(fixture.database_path(), selected_session, setup.state().cursor_ + 1, "daemon_notice",
                             "post-start console event");
        transition(fixture.repository(), run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                   "workflow.status_changed");
        transition(fixture.repository(), run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                   "workflow.running");
      },
      expected);

  REQUIRE(WIFEXITED(result.wait_status_));
  CHECK(WEXITSTATUS(result.wait_status_) == 0);
  CHECK(result.output_.contains("post-start console event"));
  CHECK(result.output_.contains("RUN_STATUS_RUNNING"));
  CHECK(result.output_.contains(run_id));
  CHECK(result.output_.contains(selected_session));
}

TEST_CASE("shipped TUI reconnects across daemon restart without losing its durable session or linked run",
          "[cli][tui][black-box][pty][restart][reconnect]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("TUI daemon restart").has_value());
  REQUIRE(setup.submit(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id)).has_value());
  const auto session_id = *setup.state().session_id_;
  const auto cursor     = setup.state().session_last_entry_sequence_;
  REQUIRE(setup.state().linked_runs_.size() == 1U);
  const auto run_id = setup.state().linked_runs_.front().run_id_;
  auto       before = fixture.repository().run(run_id);
  REQUIRE(before.has_value());
  REQUIRE(before->has_value());

  constexpr std::array<std::string_view, 1> before_restart{"notice before daemon restart"};
  constexpr std::array<std::string_view, 1> after_restart{"notice after daemon restart"};
  const auto                                result = exercise_shipped_tui(
      fixture.config_directory(), session_id,
      [&] {
        append_console_entry(fixture.database_path(), session_id, cursor + 1U, "daemon_notice", before_restart.front());
      },
      before_restart, true, {}, true, std::chrono::seconds(3), std::chrono::seconds(15),
      [&] {
        fixture.restart_listener();
        append_console_entry(fixture.database_path(), session_id, cursor + 2U, "daemon_notice", after_restart.front());
      },
      after_restart);

  REQUIRE(WIFEXITED(result.wait_status_));
  REQUIRE(result.termios_observed_);
  REQUIRE(result.connected_);
  CHECK(WEXITSTATUS(result.wait_status_) == 0);
  CHECK(result.output_.contains(before_restart.front()));
  CHECK(result.output_.contains(after_restart.front()));
  CHECK(result.after_.c_iflag == result.before_.c_iflag);
  CHECK(result.after_.c_lflag == result.before_.c_lflag);
  CHECK(result.after_.c_oflag == result.before_.c_oflag);

  centurion::cli::console_controller observed(fixture.config_directory());
  REQUIRE(observed.select_session(session_id).has_value());
  CHECK(observed.state().session_status_ == "CONSOLE_SESSION_STATUS_OPEN");
  CHECK(observed.state().session_last_entry_sequence_ == cursor + 2U);
  REQUIRE(observed.state().linked_runs_.size() == 1U);
  CHECK(observed.state().linked_runs_.front().run_id_ == run_id);
  auto after = fixture.repository().run(run_id);
  REQUIRE(after.has_value());
  REQUIRE(after->has_value());
  CHECK((**after).status_ == (**before).status_);
  CHECK((**after).last_event_sequence_ == (**before).last_event_sequence_);
}

TEST_CASE("shipped centurion tui exits and restores the terminal after bounded follower reconnect exhaustion",
          "[cli][tui][black-box][pty][connection-loss]") {
  cli_fixture                               fixture;
  constexpr std::array<std::string_view, 1> expected{"TUI lost the daemon connection"};
  const auto                                result =
      exercise_shipped_tui(fixture.config_directory(), std::nullopt, [&] { fixture.stop_listener(); }, expected, false, {}, true,
                           std::chrono::seconds(10));

  REQUIRE(WIFEXITED(result.wait_status_));
  REQUIRE(result.termios_observed_);
  CHECK(WEXITSTATUS(result.wait_status_) == 1);
  CHECK(result.after_.c_iflag == result.before_.c_iflag);
  CHECK(result.after_.c_lflag == result.before_.c_lflag);
  CHECK(result.after_.c_oflag == result.before_.c_oflag);
  CHECK(result.output_.contains("TUI lost the daemon connection"));
  CHECK_FALSE(result.output_.contains(valid_token));
  CHECK(result.output_.contains("\x1b[?1049l"));
}

TEST_CASE("FTXUI keyboard adapter selects a durable interaction and emits its daemon answer intent",
          "[cli][tui][adapter][interaction][pty]") {
  const auto result = exercise_tui_pty(tui_pty_exit::interaction_answer);
  REQUIRE(WIFEXITED(result.wait_status_));
  CHECK(WEXITSTATUS(result.wait_status_) == 30);
  CHECK(result.output_.contains("interaction-42"));
}

TEST_CASE("daemon console ingress exposes durable interaction identifiers to the TUI projection",
          "[cli][console-controller][tui][repl][interaction][pagination][integration]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("interaction projection").has_value());
  const auto session_id = *setup.state().session_id_;
  append_console_content(
      fixture.database_path(), session_id, 1, "command_result",
      R"({"command_key":"interaction.list","interaction_status":"pending","pending_page_mode":"replace","status":"ok","interactions":[{"id":"interaction-a","interaction_status":"pending","prompt":"Approve?"}]})");

  centurion::cli::console_controller controller(fixture.config_directory());
  REQUIRE(controller.connect().has_value());
  REQUIRE(controller.select_session(session_id).has_value());
  REQUIRE(controller.state().transcript_.size() == 1);
  CHECK(controller.state().transcript_.front().pending_interaction_count_ == 1);
  CHECK(controller.state().transcript_.front().pending_interaction_ids_ == std::vector<std::string>{"interaction-a"});

  append_console_content(
      fixture.database_path(), session_id, 2, "command_result",
      R"({"command_key":"interaction.list","interaction_status":"pending","pending_page_mode":"merge","status":"ok","interactions":[{"id":"interaction-b","interaction_status":"pending","prompt":"Continue?"}]})");
  append_console_content(
      fixture.database_path(), session_id, 3, "command_result",
      R"({"command_key":"interaction.list","interaction_status":"pending","pending_page_mode":"merge","status":"ok","interactions":[{"id":"interaction-a","interaction_status":"pending","prompt":"Approve?"}]})");
  append_console_content(
      fixture.database_path(), session_id, 4, "command_result",
      R"({"command_key":"interaction.list","interaction_status":"pending","pending_page_mode":"merge","status":"ok","interactions":[]})");
  REQUIRE(controller.select_session(session_id).has_value());
  REQUIRE(controller.state().transcript_.size() == 4);
  std::vector<std::string> pending;
  std::size_t              pending_count{};
  for (const auto& entry : controller.state().transcript_) {
    pending.insert(pending.end(), entry.pending_interaction_ids_.begin(), entry.pending_interaction_ids_.end());
    pending_count += entry.pending_interaction_count_.value_or(0);
  }
  CHECK(pending == std::vector<std::string>{"interaction-a", "interaction-b"});
  CHECK(pending_count == 2U);

  const auto state =
      centurion::cli::reduce_tui_state({}, centurion::cli::tui_console_snapshot_event{.state_ = controller.state()});
  const auto frame = centurion::cli::render_tui_frame(state);
  CHECK(frame.contains("interaction-a"));
  CHECK(frame.contains("interaction-b"));

  std::ostringstream repl;
  for (const auto& entry : controller.state().transcript_)
    centurion::cli::render_repl_entry(repl, entry, controller.state().commands_);
  CHECK(repl.str().contains("1 pending interaction(s)"));
  CHECK(repl.str().contains("0 pending interaction(s)"));

  append_console_content(
      fixture.database_path(), session_id, 5, "command_result",
      R"({"command_key":"interaction.list","interaction_status":"answered","pending_page_mode":"none","status":"ok","interactions":[{"id":"interaction-b","interaction_status":"answered","prompt":"Continue?"}]})");
  append_console_content(fixture.database_path(), session_id, 6, "command_result",
                         R"({"command_key":"interaction.answer","status":"ok","resolved_interaction_id":"interaction-a"})");
  REQUIRE(controller.select_session(session_id).has_value());
  for (const auto& entry : controller.state().transcript_)
    CHECK(entry.pending_interaction_ids_.empty());

  const auto terminal_state =
      centurion::cli::reduce_tui_state({}, centurion::cli::tui_console_snapshot_event{.state_ = controller.state()});
  const auto terminal_frame = centurion::cli::render_tui_frame(terminal_state);
  CHECK_FALSE(terminal_frame.contains("interaction=interaction-a"));
  CHECK_FALSE(terminal_frame.contains("interaction=interaction-b"));
}

TEST_CASE("REPL renders daemon-owned model projections and exact completion safely", "[cli][repl][models]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller controller(fixture.config_directory());
  REQUIRE(controller.connect().has_value());

  const auto explain_completions = controller.completions("/models explain openai/");
  const auto select_completions  = controller.completions("/models select openai/");
  if (!explain_completions.empty()) {
    CHECK(std::ranges::any_of(explain_completions, [](const auto& candidate) { return candidate.starts_with("openai/"); }));
  }
  CHECK(std::ranges::all_of(select_completions, [](const auto& candidate) { return candidate.starts_with("openai/"); }));
  const auto auto_completions = controller.completions("/models select a");
  CHECK(std::ranges::find(auto_completions, "auto") != auto_completions.end());

  centurion::cli::console_entry_view list;
  list.kind_              = "CONSOLE_ENTRY_KIND_COMMAND_RESULT";
  list.sequence_          = 7;
  list.status_            = "ok";
  list.structured_fields_ = {{"command_key", "models.list"},
                             {"models[0].provider", "open\nai"},
                             {"models[0].model", std::string("gpt\r5.4") + '\x1b' + "[2J"},
                             {"models[0].state", "qualified"},
                             {"models[0].reason", std::string("reviewed\nidentity\r") + '\x1b' + "[31m"},
                             {"models[0].selection_eligible", "true"},
                             {"models[0].selected_in_console", "true"},
                             {"snapshot.catalog_revision", "9"},
                             {"snapshot.readiness_state", "executable"},
                             {"snapshot.readiness_reason", "qualified_routes_available"},
                             {"next_page_token", std::string("next") + '\x1b' + "[2J"}};
  std::ostringstream output;
  centurion::cli::render_repl_entry(output, list);
  CHECK(output.str().contains("open\\x0aai/gpt\\x0d5.4\\x1b[2J — qualified [selected]"));
  CHECK(output.str().contains("reviewed\\x0aidentity\\x0d\\x1b[31m"));
  CHECK(output.str().contains("catalog revision 9: executable"));
  CHECK(output.str().contains("next page: /models list"));
  CHECK_FALSE(output.str().contains('\r'));
  CHECK_FALSE(output.str().contains('\x1b'));

  centurion::cli::console_entry_view selection;
  selection.kind_              = "CONSOLE_ENTRY_KIND_COMMAND_RESULT";
  selection.sequence_          = 8;
  selection.status_            = "ok";
  selection.structured_fields_ = {{"command_key", "models.select"},
                                  {"selection.mode", "pinned"},
                                  {"selection.provider", "anthropic"},
                                  {"selection.model", "claude-sonnet"},
                                  {"selection.revision", "4"}};
  centurion::cli::render_repl_entry(output, selection);

  centurion::cli::console_entry_view explanation;
  explanation.kind_              = "CONSOLE_ENTRY_KIND_COMMAND_RESULT";
  explanation.sequence_          = 9;
  explanation.status_            = "ok";
  explanation.structured_fields_ = {{"command_key", "models.explain"},
                                    {"model.provider", "anthropic"},
                                    {"model.model", "claude-sonnet"},
                                    {"model.state", "unavailable"},
                                    {"model.reason", "stale_refresh"},
                                    {"historical_frozen_uses[0].turn_id", "turn-1"},
                                    {"historical_frozen_uses[0].selection_revision", "3"}};
  centurion::cli::render_repl_entry(output, explanation);

  centurion::cli::console_entry_view refresh;
  refresh.kind_              = "CONSOLE_ENTRY_KIND_COMMAND_RESULT";
  refresh.sequence_          = 10;
  refresh.status_            = "failed";
  refresh.structured_fields_ = {{"command_key", "models.refresh"},
                                {"refresh.status", "failed"},
                                {"refresh.discovered_count", "34"},
                                {"refresh.qualified_count", "0"},
                                {"refresh.readiness_detail", std::string("last inventory\nretained\r") + '\x1b' + "[2J"},
                                {"refresh.error_category", "transport_unreachable"}};
  centurion::cli::render_repl_entry(output, refresh);
  CHECK(output.str().contains("model selection: pinned (anthropic/claude-sonnet) revision 4"));
  CHECK(output.str().contains("model explanation:"));
  CHECK(output.str().contains("frozen use: turn turn-1 selection revision 3"));
  CHECK(output.str().contains("model refresh: failed (34 discovered, 0 qualified)"));
  CHECK(output.str().contains("last inventory\\x0aretained\\x0d\\x1b[2J"));
}

TEST_CASE("model picker and REPL share daemon selection authority across isolation reconnect and revision races",
          "[cli][models][picker][repl][integration][concurrency]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("picker session").has_value());
  const auto picker_session = *setup.state().session_id_;
  REQUIRE(setup.create_session("repl session").has_value());
  const auto repl_session = *setup.state().session_id_;

  centurion::cli::console_controller picker(fixture.config_directory());
  centurion::cli::console_controller repl(fixture.config_directory());
  REQUIRE(picker.connect().has_value());
  REQUIRE(repl.connect().has_value());
  REQUIRE(picker.select_session(picker_session).has_value());
  REQUIRE(repl.select_session(repl_session).has_value());

  const auto catalog = picker.model_catalog_page();
  INFO((catalog.has_value() ? std::string_view{} : std::string_view(catalog.error().message_)));
  REQUIRE(catalog.has_value());
  const auto eligible = std::ranges::find_if(catalog->models_, [](const auto& row) { return row.selection_eligible_; });
  REQUIRE(eligible != catalog->models_.end());
  const auto provider = eligible->provider_;
  const auto model    = eligible->model_;

  const auto picker_initial = picker.current_model_selection();
  const auto repl_initial   = repl.current_model_selection();
  REQUIRE(picker_initial.has_value());
  REQUIRE(repl_initial.has_value());
  REQUIRE(picker_initial->mode_ == "auto");
  REQUIRE(repl_initial->mode_ == "auto");

  const auto picker_pin = picker.select_model(picker_initial->revision_, provider, model);
  REQUIRE(picker_pin.has_value());
  CHECK(picker_pin->mode_ == "pinned");
  CHECK(picker_pin->provider_ == provider);
  CHECK(picker_pin->model_ == model);
  REQUIRE(repl.submit(std::format("/models select {}/{}", provider, model)).has_value());
  const auto repl_pin = repl.current_model_selection();
  REQUIRE(repl_pin.has_value());
  CHECK(repl_pin->mode_ == picker_pin->mode_);
  CHECK(repl_pin->provider_ == picker_pin->provider_);
  CHECK(repl_pin->model_ == picker_pin->model_);
  CHECK(repl_pin->revision_ == picker_pin->revision_);

  const auto picker_auto = picker.select_model(picker_pin->revision_);
  REQUIRE(picker_auto.has_value());
  CHECK(picker_auto->mode_ == "auto");
  const auto isolated_repl = repl.current_model_selection();
  REQUIRE(isolated_repl.has_value());
  CHECK(isolated_repl->mode_ == "pinned");
  CHECK(isolated_repl->revision_ == repl_pin->revision_);

  centurion::cli::console_controller reconnected(fixture.config_directory());
  REQUIRE(reconnected.connect().has_value());
  REQUIRE(reconnected.select_session(picker_session).has_value());
  const auto after_reconnect = reconnected.current_model_selection();
  REQUIRE(after_reconnect.has_value());
  CHECK(after_reconnect->mode_ == "auto");
  CHECK(after_reconnect->revision_ == picker_auto->revision_);

  constexpr std::string_view         left_request  = "019e0000-0000-7000-8000-000000000101";
  constexpr std::string_view         right_request = "019e0000-0000-7000-8000-000000000102";
  centurion::cli::console_controller left(fixture.config_directory(), [left_request] { return std::string(left_request); });
  centurion::cli::console_controller right(fixture.config_directory(), [right_request] { return std::string(right_request); });
  REQUIRE(left.connect().has_value());
  REQUIRE(right.connect().has_value());
  REQUIRE(left.select_session(picker_session).has_value());
  REQUIRE(right.select_session(picker_session).has_value());

  using selection_result = std::expected<centurion::cli::console_model_selection_view, centurion::cli::ingress_error>;
  std::optional<selection_result> left_result;
  std::optional<selection_result> right_result;
  std::barrier                    start(3);
  std::jthread                    left_writer([&] {
    start.arrive_and_wait();
    left_result = left.select_model(picker_auto->revision_, provider, model);
  });
  std::jthread                    right_writer([&] {
    start.arrive_and_wait();
    right_result = right.select_model(picker_auto->revision_);
  });
  start.arrive_and_wait();
  left_writer.join();
  right_writer.join();

  REQUIRE(left_result.has_value());
  REQUIRE(right_result.has_value());
  CHECK(static_cast<bool>(*left_result) != static_cast<bool>(*right_result));
  const auto& winner = *left_result ? *left_result : *right_result;
  const auto& loser  = *left_result ? *right_result : *left_result;
  REQUIRE(winner.has_value());
  REQUIRE_FALSE(loser.has_value());
  CHECK(winner->revision_ == picker_auto->revision_ + 1U);
  CHECK(loser.error().code_ == centurion::cli::ingress_error_code::conflict);

  const auto winner_replay =
      *left_result ? left.select_model(picker_auto->revision_, provider, model) : right.select_model(picker_auto->revision_);
  const auto loser_replay =
      *left_result ? right.select_model(picker_auto->revision_) : left.select_model(picker_auto->revision_, provider, model);
  REQUIRE(winner_replay.has_value());
  CHECK(winner_replay->revision_ == winner->revision_);
  REQUIRE_FALSE(loser_replay.has_value());
  CHECK(loser_replay.error().code_ == centurion::cli::ingress_error_code::conflict);
  const auto after_race = reconnected.current_model_selection();
  REQUIRE(after_race.has_value());
  CHECK(after_race->revision_ == winner->revision_);
}

TEST_CASE("model watch resumes from an exclusive durable cursor without gaps or duplicates",
          "[cli][models][picker][watch][integration]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller controller(fixture.config_directory());
  REQUIRE(controller.connect().has_value());
  const auto catalog = controller.model_catalog_page();
  INFO((catalog.has_value() ? std::string_view{} : std::string_view(catalog.error().message_)));
  REQUIRE(catalog.has_value());

  std::mutex                                                        observed_mutex;
  std::vector<std::uint64_t>                                        observed;
  std::stop_source                                                  stop;
  std::optional<std::expected<void, centurion::cli::ingress_error>> watched;
  std::jthread                                                      watcher([&] {
    watched = controller.watch_models(catalog->catalog_revision_, false, stop.get_token(), [&](std::uint64_t sequence) {
      std::scoped_lock lock(observed_mutex);
      observed.push_back(sequence);
    });
  });

  fixture.append_failed_model_refresh(1U);
  const auto first_refresh  = catalog->catalog_revision_ + 1U;
  const auto first_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  for (;;) {
    {
      std::scoped_lock lock(observed_mutex);
      if (!observed.empty()) {
        break;
      }
    }
    REQUIRE(std::chrono::steady_clock::now() < first_deadline);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  stop.request_stop();
  watcher.join();
  REQUIRE(watched.has_value());
  REQUIRE(watched->has_value());
  REQUIRE(observed == std::vector<std::uint64_t>{first_refresh});

  fixture.append_failed_model_refresh(2U);
  const auto                 second_refresh = first_refresh + 1U;
  std::vector<std::uint64_t> replayed;
  const auto                 resumed =
      controller.watch_models(first_refresh, true, {}, [&](std::uint64_t sequence) { replayed.push_back(sequence); });
  REQUIRE(resumed.has_value());
  CHECK(replayed == std::vector<std::uint64_t>{second_refresh});
}

TEST_CASE("REPL and TUI expose identical completion and help for every advertised daemon command",
          "[cli][tui][repl][parity][catalog]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller controller(fixture.config_directory());
  REQUIRE(controller.create_session("catalog parity").has_value());
  REQUIRE(controller.state().commands_.size() == 20U);

  centurion::cli::tui_state state;
  state.daemon_.console_            = controller.state();
  state.presentation_.input_        = "/";
  state.presentation_.input_cursor_ = 1;
  centurion::cli::tui_focus focus   = centurion::cli::tui_focus::input;
  const auto                reduced =
      centurion::cli::reduce_tui_input(state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::complete));
  CHECK(reduced.state_.presentation_.completions_ == controller.completions("/"));

  centurion::cli::console_entry_view help;
  help.kind_                  = "CONSOLE_ENTRY_KIND_COMMAND_RESULT";
  help.status_                = "ok";
  help.shows_command_catalog_ = true;
  std::ostringstream repl;
  centurion::cli::render_repl_entry(repl, help, controller.state().commands_);
  const auto tui = centurion::cli::render_tui_entry_text(help, controller.state().commands_);
  for (const auto& command : controller.state().commands_) {
    CAPTURE(command.key_);
    CHECK(repl.str().contains(command.usage_));
    CHECK(tui.contains(command.usage_));
    if (!command.available_ && command.required_capability_) {
      CHECK(repl.str().contains(*command.required_capability_));
      CHECK(tui.contains(*command.required_capability_));
    }
  }
}

TEST_CASE("REPL and TUI issue identical daemon mutations and reduce identical durable state",
          "[cli][console-controller][tui][repl][parity]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("renderer parity").has_value());
  const auto session_id = *setup.state().session_id_;

  const std::vector<std::string> request_ids{
      "019b0000-0000-7000-8000-000000000401",
      "019b0000-0000-7000-8000-000000000402",
  };
  const auto                         repl_request_index = std::make_shared<std::size_t>();
  const auto                         tui_request_index  = std::make_shared<std::size_t>();
  centurion::cli::console_controller repl_controller(
      fixture.config_directory(), [request_ids, repl_request_index] { return request_ids.at((*repl_request_index)++); });
  centurion::cli::console_controller tui_controller(
      fixture.config_directory(), [request_ids, tui_request_index] { return request_ids.at((*tui_request_index)++); });
  REQUIRE(repl_controller.connect().has_value());
  REQUIRE(tui_controller.connect().has_value());
  REQUIRE(repl_controller.select_session(session_id).has_value());
  REQUIRE(tui_controller.select_session(session_id).has_value());

  centurion::cli::tui_state tui_state;
  tui_state =
      centurion::cli::reduce_tui_state(tui_state, centurion::cli::tui_console_snapshot_event{.state_ = tui_controller.state()});
  centurion::cli::tui_focus focus = centurion::cli::tui_focus::input;

  for (const auto& input : {std::string("/help"), std::string("/session list")}) {
    REQUIRE(repl_controller.submit(input).has_value());

    for (const auto character : input) {
      auto reduced = centurion::cli::reduce_tui_input(
          tui_state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::character, std::string(1, character)));
      CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::none);
      tui_state = std::move(reduced.state_);
    }
    auto submitted =
        centurion::cli::reduce_tui_input(tui_state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::enter));
    REQUIRE(submitted.intent_.kind_ == centurion::cli::tui_intent_kind::submit_input);
    CHECK(submitted.intent_.value_ == input);
    tui_state = std::move(submitted.state_);
    REQUIRE(tui_controller.submit(submitted.intent_.value_).has_value());
    tui_state =
        centurion::cli::reduce_tui_state(tui_state, centurion::cli::tui_console_snapshot_event{.state_ = tui_controller.state()});
  }

  CHECK(*repl_request_index == request_ids.size());
  CHECK(*tui_request_index == request_ids.size());
  CHECK(submit_request_count(fixture.database_path(), request_ids) == static_cast<int>(request_ids.size()));
  REQUIRE(repl_controller.state().transcript_.size() == tui_controller.state().transcript_.size());
  for (std::size_t index = 0; index < repl_controller.state().transcript_.size(); ++index) {
    const auto& repl_entry = repl_controller.state().transcript_[index];
    const auto& tui_entry  = tui_controller.state().transcript_[index];
    CHECK(
        tui_controller
            .reduce_committed_entry(session_id, repl_entry.sequence_, repl_entry.id_, repl_entry.kind_, repl_entry.content_json_)
            .has_value());
    CHECK(repl_controller
              .reduce_committed_entry(session_id, tui_entry.sequence_, tui_entry.id_, tui_entry.kind_, tui_entry.content_json_)
              .has_value());
  }
  const auto repl_projection = durable_projection(repl_controller.state());
  const auto tui_projection  = durable_projection(tui_controller.state());
  CAPTURE(repl_projection.title_, tui_projection.title_, repl_projection.cursor_, tui_projection.cursor_,
          repl_projection.last_entry_sequence_, tui_projection.last_entry_sequence_, repl_projection.entries_,
          tui_projection.entries_);
  CHECK(repl_projection == tui_projection);
  CHECK(durable_projection(tui_state.daemon_.console_) == repl_projection);

  const auto     next_sequence = repl_controller.state().cursor_ + 1;
  const auto     event_id      = "019b0000-0000-7000-8000-0000000004ff";
  constexpr auto kind          = "CONSOLE_ENTRY_KIND_DAEMON_NOTICE";
  constexpr auto content       = R"({"text":"same committed event"})";
  REQUIRE(repl_controller.reduce_committed_entry(session_id, next_sequence, event_id, kind, content).has_value());
  REQUIRE(tui_controller.reduce_committed_entry(session_id, next_sequence, event_id, kind, content).has_value());
  tui_state =
      centurion::cli::reduce_tui_state(tui_state, centurion::cli::tui_console_snapshot_event{.state_ = tui_controller.state()});

  CHECK(durable_projection(repl_controller.state()) == durable_projection(tui_controller.state()));
  CHECK(durable_projection(tui_state.daemon_.console_) == durable_projection(repl_controller.state()));
}

TEST_CASE("console controller resolves auth, selects a session, and reduces daemon entries exactly once",
          "[cli][console-controller][tcp]") {
  cli_fixture                        fixture;
  auto                               request_sequence = std::make_shared<std::uint64_t>(1);
  centurion::cli::console_controller controller(fixture.config_directory(), [request_sequence] {
    return std::format("019b0000-0000-7000-8000-{:012x}", (*request_sequence)++);
  });

  REQUIRE(controller.connect().has_value());
  CHECK(controller.state().command_catalog_version_ == 9U);
  CHECK(controller.state().commands_.size() == 20U);
  CHECK(controller.completions("/wo") ==
        std::vector<std::string>{"/workflow list [page-token]", "/workflow run <definition-id> [input-json]",
                                 "/workflow show <definition-id>", "/workspace list", "/workspace select <id> <revision>"});
  CHECK(controller.completions("/q") == std::vector<std::string>{"/quit"});
  CHECK(controller.completions("/e") == std::vector<std::string>{"/exit"});
  CHECK(controller.completions(":q") == std::vector<std::string>{":quit"});
  REQUIRE(controller.create_session("controller test").has_value());
  REQUIRE(controller.state().session_id_.has_value());
  CHECK(controller.state().title_ == "controller test");
  CHECK(controller.state().cursor_ == 0);

  REQUIRE(controller.submit("/help").has_value());
  REQUIRE(controller.state().transcript_.size() == 2);
  CHECK(controller.state().cursor_ == 2);
  CHECK(controller.state().transcript_[0].kind_ == "CONSOLE_ENTRY_KIND_COMMAND_REQUEST");
  CHECK(controller.state().transcript_[1].kind_ == "CONSOLE_ENTRY_KIND_COMMAND_RESULT");

  const auto& first = controller.state().transcript_.front();
  REQUIRE(
      controller
          .reduce_committed_entry(*controller.state().session_id_, first.sequence_, first.id_, first.kind_, first.content_json_)
          .has_value());
  CHECK(controller.state().transcript_.size() == 2);

  auto gap = controller.reduce_committed_entry(*controller.state().session_id_, 4, "entry-gap",
                                               "CONSOLE_ENTRY_KIND_DAEMON_NOTICE", "{}");
  REQUIRE_FALSE(gap.has_value());
  CHECK(gap.error().message_.find("expected 3, received 4") != std::string::npos);
  CHECK(controller.state().cursor_ == 2);
}

TEST_CASE("console submit replays an asynchronous committed entry before its later response",
          "[cli][console-controller][submit][replay][ordering]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller controller(fixture.config_directory());
  REQUIRE(controller.connect().has_value());
  REQUIRE(controller.create_session("submit replay ordering").has_value());
  REQUIRE(controller.submit("/help").has_value());
  REQUIRE(controller.state().cursor_ == 2U);

  const auto session_id = *controller.state().session_id_;
  append_console_entry(fixture.database_path(), session_id, 3U, "daemon_notice", "asynchronous notice");

  REQUIRE(controller.submit("/help").has_value());
  REQUIRE(controller.state().transcript_.size() == 5U);
  for (std::size_t index = 0; index < controller.state().transcript_.size(); ++index) {
    CHECK(controller.state().transcript_[index].sequence_ == index + 1U);
  }
  CHECK(controller.state().transcript_[2].kind_ == "CONSOLE_ENTRY_KIND_DAEMON_NOTICE");
  CHECK(controller.state().transcript_[2].text_ == "asynchronous notice");
  CHECK(controller.state().cursor_ == 5U);
  CHECK_FALSE(controller.state().last_error_.has_value());
}

TEST_CASE("console follow directive activates authorized replay from its explicit cursor",
          "[cli][console-controller][run-follow][cursor]") {
  cli_fixture                        fixture;
  auto                               request_sequence = std::make_shared<std::uint64_t>(0x700U);
  centurion::cli::console_controller controller(fixture.config_directory(), [request_sequence] {
    return std::format("019b0000-0000-7000-8000-{:012x}", (*request_sequence)++);
  });
  REQUIRE(controller.connect().has_value());
  REQUIRE(controller.create_session("follow directive").has_value());
  REQUIRE(controller.submit(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id)).has_value());
  REQUIRE(controller.state().linked_runs_.size() == 1U);
  const auto run_id = controller.state().linked_runs_.front().run_id_;
  REQUIRE(controller.submit(std::format("/run follow {} 0", run_id)).has_value());
  REQUIRE(controller.state().follow_directives_.size() == 1U);
  const auto& directive = controller.state().follow_directives_.front();
  CHECK(directive.run_id_ == run_id);
  CHECK(directive.after_sequence_ == 0U);
  CHECK(directive.current_sequence_ == 1U);

  std::stop_source                                     stop;
  std::vector<centurion::cli::console_run_status_view> observed;
  auto followed = controller.follow_linked_run(directive.run_id_, directive.after_sequence_, {.maximum_attempts_ = 0U},
                                               stop.get_token(), [&](const centurion::cli::console_run_status_view& status) {
                                                 observed.push_back(status);
                                                 stop.request_stop();
                                               });
  REQUIRE(followed.has_value());
  REQUIRE(observed.size() == 1U);
  CHECK(observed.front().sequence_ == 1U);
  CHECK(observed.front().status_ == "RUN_STATUS_PENDING");
}

TEST_CASE("console controller resets its durable cursor only when selecting another session",
          "[cli][console-controller][session-selection]") {
  cli_fixture                        fixture;
  auto                               request_sequence = std::make_shared<std::uint64_t>(10);
  centurion::cli::console_controller controller(fixture.config_directory(), [request_sequence] {
    return std::format("019b0000-0000-7000-8000-{:012x}", (*request_sequence)++);
  });

  REQUIRE(controller.create_session("first").has_value());
  const auto first_session = *controller.state().session_id_;
  REQUIRE(controller.submit("/help").has_value());
  CHECK(controller.state().cursor_ == 2);

  REQUIRE(controller.create_session("second").has_value());
  const auto second_session = *controller.state().session_id_;
  CHECK(second_session != first_session);
  CHECK(controller.state().cursor_ == 0);
  CHECK(controller.state().transcript_.empty());

  REQUIRE(controller.select_session(first_session).has_value());
  CHECK(controller.state().session_id_ == first_session);
  CHECK(controller.state().cursor_ == 2);
  CHECK(controller.state().session_last_entry_sequence_ == 2);
  CHECK(controller.state().transcript_.size() == 2);

  REQUIRE(controller.submit("/help").has_value());
  CHECK(controller.state().cursor_ == 4);
  CHECK(controller.state().transcript_.size() == 4);
}

TEST_CASE("console controller lists, resumes, and closes durable sessions through loopback daemon lifecycle operations",
          "[cli][console-controller][session-lifecycle][tcp]") {
  cli_fixture                        fixture;
  auto                               request_sequence = std::make_shared<std::uint64_t>(30);
  centurion::cli::console_controller controller(fixture.config_directory(), [request_sequence] {
    return std::format("019b0000-0000-7000-8000-{:012x}", (*request_sequence)++);
  });

  REQUIRE(controller.create_session("first").has_value());
  const auto first_session = *controller.state().session_id_;
  REQUIRE(controller.submit("/help").has_value());
  REQUIRE(controller.create_session("second").has_value());
  const auto second_session = *controller.state().session_id_;

  auto open = controller.list_sessions();
  REQUIRE(open.has_value());
  REQUIRE(open->size() == 2);
  CHECK(controller.state().sessions_.size() == 2);

  REQUIRE(controller.close_session().has_value());
  CHECK(controller.state().session_id_ == second_session);
  CHECK(controller.state().session_status_ == "CONSOLE_SESSION_STATUS_CLOSED");
  REQUIRE(controller.list_sessions().has_value());
  REQUIRE(controller.state().sessions_.size() == 1);
  CHECK(controller.state().sessions_.front().id_ == first_session);
  REQUIRE(controller.list_sessions(true).has_value());
  CHECK(controller.state().sessions_.size() == 2);

  REQUIRE(controller.select_session(first_session).has_value());
  CHECK(controller.state().cursor_ == 2);
  CHECK(controller.state().transcript_.size() == 2);
}

TEST_CASE("console follow reconnects from the last reduced cursor without duplicate transcript entries",
          "[cli][console-controller][reconnect][tcp]") {
  cli_fixture                        fixture;
  auto                               first_requests  = std::make_shared<std::uint64_t>(50);
  auto                               second_requests = std::make_shared<std::uint64_t>(70);
  centurion::cli::console_controller follower(fixture.config_directory(), [first_requests] {
    return std::format("019b0000-0000-7000-8000-{:012x}", (*first_requests)++);
  });
  centurion::cli::console_controller writer(fixture.config_directory(), [second_requests] {
    return std::format("019b0000-0000-7000-8000-{:012x}", (*second_requests)++);
  });

  REQUIRE(follower.create_session("reconnect").has_value());
  const auto session_id = *follower.state().session_id_;
  REQUIRE(follower.submit("/help").has_value());
  REQUIRE(follower.state().cursor_ == 2);
  REQUIRE(writer.select_session(session_id).has_value());

  std::stop_source                             stop;
  std::optional<centurion::cli::ingress_error> follow_error;
  std::jthread                                 watch([&] {
    auto result = follower.follow({.maximum_attempts_ = 20,
                                   .initial_delay_    = std::chrono::milliseconds(10),
                                   .maximum_delay_    = std::chrono::milliseconds(20)},
                                  stop.get_token());
    if (!result) {
      follow_error = std::move(result.error());
    }
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  fixture.restart_listener();
  REQUIRE(writer.connect().has_value());
  REQUIRE(writer.submit("/session show").has_value());
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  stop.request_stop();
  watch.join();

  INFO((follow_error ? follow_error->message_ : std::string{}));
  CHECK_FALSE(follow_error.has_value());
  CHECK(follower.state().connection_ == centurion::cli::console_connection_state::stopped);
  CHECK(follower.state().cursor_ == 4);
  REQUIRE(follower.state().transcript_.size() == 4);
  for (std::size_t index = 0; index < follower.state().transcript_.size(); ++index) {
    CHECK(follower.state().transcript_[index].sequence_ == index + 1);
  }
}

TEST_CASE("console submit reconciles a committed mutation whose response was lost with its exact request id",
          "[cli][console-controller][submit-recovery][fault]") {
  cli_fixture                        fixture;
  auto                               request_sequence = std::make_shared<std::uint64_t>(200);
  centurion::cli::console_controller controller(fixture.config_directory(), [request_sequence] {
    return std::format("019b0000-0000-7000-8000-{:012x}", (*request_sequence)++);
  });

  REQUIRE(controller.create_session("ambiguous submit").has_value());
  const auto session_id = *controller.state().session_id_;
  const auto input      = std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id);

  fixture.stop_listener();
  auto unavailable = controller.submit(input);
  REQUIRE_FALSE(unavailable.has_value());
  REQUIRE(unavailable.error().code_ == centurion::cli::ingress_error_code::internal);
  REQUIRE(controller.pending_mutation().has_value());
  const auto pending_request_id = controller.pending_mutation()->request_id_;
  CHECK(pending_request_id == "019b0000-0000-7000-8000-0000000000c9");
  CHECK(controller.pending_mutation()->session_id_ == session_id);
  CHECK(controller.pending_mutation()->input_ == input);
  CHECK(*request_sequence == 202);

  auto conflicting_pending = controller.submit("/help");
  REQUIRE_FALSE(conflicting_pending.has_value());
  CHECK(conflicting_pending.error().code_ == centurion::cli::ingress_error_code::conflict);
  CHECK(controller.pending_mutation()->request_id_ == pending_request_id);
  CHECK(*request_sequence == 202);

  fixture.restart_listener();
  send_committed_submit_without_reading_response(fixture.port(), pending_request_id, session_id, input);

  const auto replay_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (controller.state().cursor_ != 2U && std::chrono::steady_clock::now() < replay_deadline) {
    REQUIRE(controller.select_session(session_id).has_value());
    if (controller.state().cursor_ != 2U) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }
  REQUIRE(controller.state().cursor_ == 2U);
  REQUIRE(controller.state().transcript_.size() == 2U);
  REQUIRE(controller.state().linked_runs_.size() == 1U);
  CHECK(controller.pending_mutation().has_value());
  CHECK(controller.pending_mutation()->request_id_ == pending_request_id);

  auto recovered = controller.submit(input);
  INFO((recovered.has_value() ? std::string_view{} : recovered.error().message_));
  REQUIRE(recovered.has_value());
  CHECK_FALSE(controller.pending_mutation().has_value());
  CHECK(controller.state().transcript_.size() == 2U);
  CHECK(controller.state().linked_runs_.size() == 1U);
  CHECK(*request_sequence == 202);

  const centurion::cli::tcp_endpoint endpoint{.host_ = "127.0.0.1", .port_ = fixture.port(), .token_ = std::string(valid_token)};
  auto conflicting_reuse = centurion::cli::submit_console_over_tcp(endpoint, pending_request_id, session_id, "/help");
  REQUIRE_FALSE(conflicting_reuse.has_value());
  CHECK(conflicting_reuse.error().code_ == centurion::cli::ingress_error_code::conflict);
  CHECK(controller.state().transcript_.size() == 2U);
  CHECK(controller.state().linked_runs_.size() == 1U);

  REQUIRE(controller.submit("/session show").has_value());
  CHECK_FALSE(controller.pending_mutation().has_value());
  CHECK(controller.state().transcript_.size() == 4U);
  CHECK(controller.state().linked_runs_.size() == 1U);
  CHECK(*request_sequence == 203);
}

TEST_CASE("console reducer rejects conflicting replay without advancing its committed cursor",
          "[cli][console-controller][replay-conflict]") {
  cli_fixture                        fixture;
  auto                               request_sequence = std::make_shared<std::uint64_t>(90);
  centurion::cli::console_controller controller(fixture.config_directory(), [request_sequence] {
    return std::format("019b0000-0000-7000-8000-{:012x}", (*request_sequence)++);
  });
  REQUIRE(controller.create_session().has_value());
  REQUIRE(controller.submit("/help").has_value());

  auto conflict =
      controller.reduce_committed_entry(*controller.state().session_id_, 1, controller.state().transcript_.front().id_,
                                        "CONSOLE_ENTRY_KIND_COMMAND_REQUEST", R"({"text":"/different"})");
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().message_.find("conflicting committed console entry") != std::string::npos);
  CHECK(controller.state().cursor_ == 2);
  CHECK(controller.state().transcript_.size() == 2);
}

TEST_CASE("stream REPL creates a daemon session, renders multiline-safe entries, and leaves on local quit", "[cli][repl][tcp]") {
  cli_fixture        fixture;
  std::istringstream input("/help\n/session show\n:quit\n/never-submitted\n");
  std::ostringstream output;
  std::ostringstream error;

  CHECK(
      centurion::cli::run_repl(centurion::cli::repl_options{.config_directory_ = fixture.config_directory(), .history_limit_ = 3},
                               input, output, error) == 0);
  CHECK(error.str().empty());
  CHECK(output.str().find("connected session ") != std::string::npos);
  CHECK(output.str().find("command: /help") != std::string::npos);
  CHECK(output.str().find("local controls:\n") != std::string::npos);
  CHECK(output.str().find(":close — close the selected daemon session and exit") != std::string::npos);
  CHECK(output.str().find("/quit, /exit, :quit — detach this client without closing the daemon session") != std::string::npos);
  CHECK(output.str().find("daemon commands:\n") != std::string::npos);
  CHECK(output.str().find("/workflow run <definition-id> [input-json]") != std::string::npos);
  CHECK(output.str().find("session.id:") != std::string::npos);
  CHECK(output.str().find("never-submitted") == std::string::npos);
}

TEST_CASE("REPL slash detach aliases preserve the open session and active linked run", "[cli][repl][local-control][tcp]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("slash detach").has_value());
  REQUIRE(setup.submit(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id)).has_value());
  const auto session_id = *setup.state().session_id_;
  REQUIRE(setup.state().linked_runs_.size() == 1U);
  const auto run_id         = setup.state().linked_runs_.front().run_id_;
  const auto durable_cursor = setup.state().session_last_entry_sequence_;

  auto database = centurion::store::database::open({.path_ = fixture.database_path(), .create_ = false});
  REQUIRE(database.has_value());
  centurion::store::workflow_repository workflows(*database);
  auto                                  before = workflows.run(run_id);
  REQUIRE(before.has_value());
  REQUIRE(before->has_value());

  for (const auto alias : {"/quit", "  /exit  "}) {
    std::istringstream input(std::format("{}\n/never-submitted\n", alias));
    std::ostringstream output;
    std::ostringstream error;
    CHECK(centurion::cli::run_repl({.config_directory_ = fixture.config_directory(), .session_id_ = session_id}, input, output,
                                   error) == 0);
    CHECK(error.str().empty());
    CHECK_FALSE(output.str().contains("never-submitted"));

    centurion::cli::console_controller observed(fixture.config_directory());
    REQUIRE(observed.select_session(session_id).has_value());
    CHECK(observed.state().session_status_ == "CONSOLE_SESSION_STATUS_OPEN");
    CHECK(observed.state().session_last_entry_sequence_ == durable_cursor);
    REQUIRE(observed.state().linked_runs_.size() == 1U);
    CHECK(observed.state().linked_runs_.front().run_id_ == run_id);
    auto after = workflows.run(run_id);
    REQUIRE(after.has_value());
    REQUIRE(after->has_value());
    CHECK((**after).status_ == (**before).status_);
    CHECK((**after).last_event_sequence_ == (**before).last_event_sequence_);
  }
}

TEST_CASE("stream REPL closes the selected daemon session authoritatively and retries idempotently", "[cli][repl][close][tcp]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("close from stream").has_value());
  const auto session_id = *setup.state().session_id_;

  for (const auto attempt : {1, 2}) {
    CAPTURE(attempt);
    std::istringstream input(":close\n/never-submitted\n");
    std::ostringstream output;
    std::ostringstream error;
    CHECK(centurion::cli::run_repl({.config_directory_ = fixture.config_directory(), .session_id_ = session_id}, input, output,
                                   error) == 0);
    CHECK(error.str().empty());
    CHECK(output.str().contains(std::format("closed session {} (CONSOLE_SESSION_STATUS_CLOSED)", session_id)));
    CHECK_FALSE(output.str().contains("never-submitted"));

    centurion::cli::console_controller observed(fixture.config_directory());
    REQUIRE(observed.select_session(session_id).has_value());
    CHECK(observed.state().session_status_ == "CONSOLE_SESSION_STATUS_CLOSED");
  }
}

TEST_CASE("terminal REPL close control closes the daemon session and stops before later input",
          "[cli][repl][terminal][close][tcp]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("close from terminal").has_value());
  const auto         session_id = *setup.state().session_id_;
  std::array<int, 2> input_pipe{};
  REQUIRE(::pipe(input_pipe.data()) == 0);
  constexpr std::string_view input = ":close\n/never-submitted\n";
  REQUIRE(::write(input_pipe[1], input.data(), input.size()) == static_cast<ssize_t>(input.size()));
  REQUIRE(::close(input_pipe[1]) == 0);

  std::ostringstream output;
  std::ostringstream error;
  CHECK(centurion::cli::run_terminal_repl_io({.config_directory_ = fixture.config_directory(), .session_id_ = session_id},
                                             input_pipe[0], output, error, 80) == 0);
  REQUIRE(::close(input_pipe[0]) == 0);
  CHECK(error.str().empty());
  CHECK(output.str().contains(std::format("closed session {} (CONSOLE_SESSION_STATUS_CLOSED)", session_id)));
  CHECK_FALSE(output.str().contains("never-submitted"));

  centurion::cli::console_controller observed(fixture.config_directory());
  REQUIRE(observed.select_session(session_id).has_value());
  CHECK(observed.state().session_status_ == "CONSOLE_SESSION_STATUS_CLOSED");
}

TEST_CASE("stream REPL close failure is actionable and local quit still leaves the daemon session open",
          "[cli][repl][close][failure][quit][tcp]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("failed close").has_value());
  const auto session_id = *setup.state().session_id_;

  blocking_input_buffer input_buffer;
  std::istream          input(&input_buffer);
  std::ostringstream    output;
  std::ostringstream    error;
  int                   exit_code{-1};
  std::jthread          repl([&] {
    exit_code = centurion::cli::run_repl({.config_directory_ = fixture.config_directory(), .session_id_ = session_id}, input,
                                         output, error);
  });
  REQUIRE(input_buffer.wait_until_reading());
  fixture.stop_listener();
  input_buffer.write(":close\n:quit\n");
  input_buffer.close();
  repl.join();

  INFO(error.str());
  CHECK(exit_code == 0);
  CHECK(error.str().contains("error: could not close selected session:"));
  CHECK(error.str().contains("retry :close, or use /quit, /exit, or :quit to detach without closing the daemon session"));
  CHECK_FALSE(output.str().contains("closed session"));

  fixture.restart_listener();
  centurion::cli::console_controller observed(fixture.config_directory());
  REQUIRE(observed.select_session(session_id).has_value());
  CHECK(observed.state().session_status_ == "CONSOLE_SESSION_STATUS_OPEN");
}

TEST_CASE("stream REPL explicitly resumes a persisted session and replays each committed entry once",
          "[cli][repl][resume][tcp]") {
  cli_fixture                        fixture;
  auto                               request_sequence = std::make_shared<std::uint64_t>(110);
  centurion::cli::console_controller controller(fixture.config_directory(), [request_sequence] {
    return std::format("019b0000-0000-7000-8000-{:012x}", (*request_sequence)++);
  });
  REQUIRE(controller.create_session("persisted").has_value());
  REQUIRE(controller.submit("/help").has_value());
  const auto session_id = *controller.state().session_id_;

  std::istringstream input(":quit\n");
  std::ostringstream output;
  std::ostringstream error;
  CHECK(
      centurion::cli::run_repl({.config_directory_ = fixture.config_directory(), .session_id_ = session_id, .history_limit_ = 3},
                               input, output, error) == 0);
  CHECK(error.str().empty());
  CHECK(output.str().find(std::format("connected session {}", session_id)) != std::string::npos);
  CHECK(output.str().find("command: /help") != std::string::npos);
  CHECK(output.str().find("command: /help", output.str().find("command: /help") + 1) == std::string::npos);
}

TEST_CASE("stream REPL follows delayed committed output across disconnect and stops without closing daemon work",
          "[cli][repl][follow][reconnect][tcp]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("delayed output").has_value());
  const auto session_id = *setup.state().session_id_;

  blocking_input_buffer input_buffer;
  std::istream          input(&input_buffer);
  concurrency_detecting_buffer output_buffer;
  std::ostream                 output(&output_buffer);
  std::ostringstream    error;
  int                   exit_code = -1;
  std::jthread          repl([&] {
    exit_code = centurion::cli::run_repl({.config_directory_ = fixture.config_directory(), .session_id_ = session_id}, input,
                                         output, error);
  });

  const auto wait_for = [&](std::string_view needle) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!output_buffer.text().contains(needle) && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    INFO(output_buffer.text());
    REQUIRE(output_buffer.text().contains(needle));
  };

  REQUIRE(input_buffer.wait_until_reading());
  append_console_entry(fixture.database_path(), session_id, 1, "assistant_output", "delayed answer");
  wait_for("assistant: delayed answer");
  fixture.restart_listener();
  append_console_entry(fixture.database_path(), session_id, 2, "daemon_notice", "reconnected notice");
  wait_for("notice: reconnected notice");
  input_buffer.write(":quit\n");
  input_buffer.close();
  repl.join();

  CHECK(exit_code == 0);
  CHECK(error.str().empty());
  const auto output_text = output_buffer.text();
  CHECK(output_text.find("assistant: delayed answer") != std::string::npos);
  CHECK(output_text.find("notice: reconnected notice") != std::string::npos);
  CHECK(output_text.find("assistant: delayed answer", output_text.find("assistant: delayed answer") + 1) == std::string::npos);
  CHECK(output_text.find("notice: reconnected notice", output_text.find("notice: reconnected notice") + 1) ==
        std::string::npos);
  CHECK_FALSE(output_buffer.overlap());

  centurion::cli::console_controller after_exit(fixture.config_directory());
  REQUIRE(after_exit.select_session(session_id).has_value());
  CHECK(after_exit.state().session_status_ == "CONSOLE_SESSION_STATUS_OPEN");
  REQUIRE(after_exit.submit("/session show").has_value());
}

TEST_CASE("stream REPL follows linked run status through reconnect exactly once and stops locally",
          "[cli][repl][linked-run][follow][reconnect][tcp]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("linked run progress").has_value());
  REQUIRE(setup.submit(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id)).has_value());
  REQUIRE(setup.state().linked_runs_.size() == 1);
  const auto session_id = *setup.state().session_id_;
  const auto run_id     = setup.state().linked_runs_.front().run_id_;

  blocking_input_buffer        input_buffer;
  std::istream                 input(&input_buffer);
  concurrency_detecting_buffer output_buffer;
  std::ostream                 output(&output_buffer);
  std::ostringstream           error;
  int                          exit_code = -1;
  std::jthread                 repl([&] {
    exit_code = centurion::cli::run_repl({.config_directory_ = fixture.config_directory(), .session_id_ = session_id}, input,
                                         output, error);
  });

  const auto wait_for = [&](std::string_view needle) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!output_buffer.text().contains(needle) && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    INFO(output_buffer.text());
    REQUIRE(output_buffer.text().contains(needle));
  };
  const auto rendered_status = [&](std::string_view status) { return std::format("run {}: {}", run_id, status); };

  wait_for(rendered_status("RUN_STATUS_PENDING"));
  transition(fixture.repository(), run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
             "workflow.status_changed");
  wait_for(rendered_status("RUN_STATUS_RUNNABLE"));

  fixture.restart_listener();
  transition(fixture.repository(), run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
             "workflow.running");
  wait_for(rendered_status("RUN_STATUS_RUNNING"));
  transition(fixture.repository(), run_id, centurion::store::run_status::running, centurion::store::run_status::suspended, 3,
             "workflow.suspended");
  wait_for(rendered_status("RUN_STATUS_SUSPENDED"));

  input_buffer.write(":quit\n");
  input_buffer.close();
  repl.join();
  CHECK(exit_code == 0);
  CHECK(error.str().empty());
  CHECK_FALSE(output_buffer.overlap());
  const auto transcript = output_buffer.text();
  for (const auto status : {"RUN_STATUS_PENDING", "RUN_STATUS_RUNNABLE", "RUN_STATUS_RUNNING", "RUN_STATUS_SUSPENDED"}) {
    const auto rendered = rendered_status(status);
    CHECK(transcript.find(rendered) != std::string::npos);
    CHECK(transcript.find(rendered, transcript.find(rendered) + 1) == std::string::npos);
  }

  transition(fixture.repository(), run_id, centurion::store::run_status::suspended, centurion::store::run_status::runnable, 4,
             "workflow.resumed");
  transition(fixture.repository(), run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 5,
             "workflow.running");
  transition(fixture.repository(), run_id, centurion::store::run_status::running, centurion::store::run_status::completed, 6,
             "workflow.completed", R"({"ok":true})");
  std::string shown;
  std::string show_error;
  CHECK(run_cli({"run", "show", run_id, "--config-dir", fixture.config_directory().string()}, shown, show_error) == 0);
  CHECK(show_error.empty());
  CHECK(shown.find("RUN_STATUS_COMPLETED") != std::string::npos);
}

TEST_CASE("stream REPL reaps terminal linked-run observers so the seventeenth sequential run is followed",
          "[cli][repl][linked-run][observer-limit][sequential]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("sequential linked runs").has_value());
  const auto session_id = *setup.state().session_id_;

  blocking_input_buffer        input_buffer;
  std::istream                 input(&input_buffer);
  concurrency_detecting_buffer output_buffer;
  std::ostream                 output(&output_buffer);
  std::ostringstream           error;
  int                          exit_code = -1;
  std::jthread                 repl([&] {
    exit_code = centurion::cli::run_repl({.config_directory_ = fixture.config_directory(), .session_id_ = session_id}, input,
                                         output, error);
  });

  std::vector<std::string> run_ids;
  for (std::size_t index = 0; index < 17; ++index) {
    CAPTURE(index);
    REQUIRE(setup.submit(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id)).has_value());
    const auto run_id = setup.state().linked_runs_.back().run_id_;
    run_ids.push_back(run_id);
    transition(fixture.repository(), run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
               "workflow.status_changed");
    transition(fixture.repository(), run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
               "workflow.running");
    transition(fixture.repository(), run_id, centurion::store::run_status::running, centurion::store::run_status::completed, 3,
               "workflow.completed", R"({"ok":true})");

    const auto rendered = std::format("run {}: RUN_STATUS_COMPLETED", run_id);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!output_buffer.text().contains(rendered) && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    INFO(output_buffer.text());
    REQUIRE(output_buffer.text().contains(rendered));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }

  input_buffer.write(":quit\n");
  input_buffer.close();
  repl.join();
  CHECK(exit_code == 0);
  CHECK(error.str().find("observer limit reached") == std::string::npos);
  CHECK(output_buffer.text().contains(std::format("run {}: RUN_STATUS_COMPLETED", run_ids.back())));
}

TEST_CASE("stream REPL reports the active linked-run observer cap without hiding the rejected run",
          "[cli][repl][linked-run][observer-limit][active]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("concurrent linked runs").has_value());
  const auto session_id = *setup.state().session_id_;
  for (std::size_t index = 0; index < 17; ++index) {
    CAPTURE(index);
    REQUIRE(setup.submit(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id)).has_value());
  }
  REQUIRE(setup.state().linked_runs_.size() == 17);
  const auto rejected_run_id = setup.state().linked_runs_.back().run_id_;

  blocking_input_buffer        input_buffer;
  std::istream                 input(&input_buffer);
  std::ostringstream           output;
  concurrency_detecting_buffer error_buffer;
  std::ostream                 error(&error_buffer);
  int                          exit_code = -1;
  std::jthread                 repl([&] {
    exit_code = centurion::cli::run_repl({.config_directory_ = fixture.config_directory(), .session_id_ = session_id}, input,
                                         output, error);
  });
  const auto                   deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (!error_buffer.text().contains("observer limit reached") && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  input_buffer.write(":quit\n");
  input_buffer.close();
  repl.join();

  CHECK(exit_code == 0);
  CHECK(error_buffer.text().contains(
      std::format("run {} follow stopped: active linked-run observer limit reached", rejected_run_id)));
  CHECK(error_buffer.text().contains("use /run follow <run-id>"));
}

TEST_CASE("TUI observer ownership caps active linked runs and reaps completed workers",
          "[cli][tui][linked-run][observer-limit][reaping]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("TUI observer ownership").has_value());
  const auto session_id = *setup.state().session_id_;

  std::mutex                                           mutex;
  std::vector<centurion::cli::console_run_status_view> statuses;
  std::vector<std::pair<std::string, std::string>>     errors;
  centurion::cli::linked_run_observers                 observers(
      fixture.config_directory(), session_id,
      [&](const auto& status) {
        const std::scoped_lock lock(mutex);
        statuses.push_back(status);
      },
      [&](std::string_view run_id, const auto& error) {
        const std::scoped_lock lock(mutex);
        errors.emplace_back(run_id, error.message_);
      },
      {.maximum_attempts_ = 1, .initial_delay_ = std::chrono::milliseconds(1), .maximum_delay_ = std::chrono::milliseconds(1)});

  for (std::size_t index = 0; index < 17U; ++index) {
    CAPTURE(index);
    REQUIRE(setup.submit(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id)).has_value());
    const auto run_id = setup.state().linked_runs_.back().run_id_;
    observers.observe(setup.state());
    const auto observer_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < observer_deadline) {
      {
        const std::scoped_lock lock(mutex);
        if (std::ranges::any_of(statuses, [&](const auto& status) { return status.run_id_ == run_id; }))
          break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    {
      const std::scoped_lock lock(mutex);
      std::string diagnostic = std::format("observer errors before initial status: {}", errors.size());
      for (const auto& [failed_run_id, message] : errors)
        diagnostic += std::format("\n{}: {}", failed_run_id, message);
      INFO(diagnostic);
      REQUIRE(std::ranges::any_of(statuses, [&](const auto& status) { return status.run_id_ == run_id; }));
    }
    transition(fixture.repository(), run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
               "workflow.status_changed");
    transition(fixture.repository(), run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
               "workflow.running");
    transition(fixture.repository(), run_id, centurion::store::run_status::running, centurion::store::run_status::completed, 3,
               "workflow.completed", R"({"ok":true})");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
      {
        const std::scoped_lock lock(mutex);
        if (std::ranges::any_of(statuses, [&](const auto& status) { return status.run_id_ == run_id && status.terminal_; }))
          break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const std::scoped_lock lock(mutex);
    std::string diagnostic = std::format("observer errors before terminal status: {}", errors.size());
    for (const auto& [failed_run_id, message] : errors)
      diagnostic += std::format("\n{}: {}", failed_run_id, message);
    INFO(diagnostic);
    REQUIRE(std::ranges::any_of(statuses, [&](const auto& status) { return status.run_id_ == run_id && status.terminal_; }));
  }
  observers.stop();
  const std::scoped_lock lock(mutex);
  CHECK(errors.empty());
  CHECK(std::ranges::any_of(statuses, [&](const auto& status) {
    return status.run_id_ == setup.state().linked_runs_.back().run_id_ && status.terminal_;
  }));
}

TEST_CASE("linked-run observer startup serializes its console replay authorization",
          "[cli][linked-run][watch-console][watcher-capacity]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("serialized observer startup").has_value());

  std::mutex                                           mutex;
  std::vector<centurion::cli::console_run_status_view> statuses;
  std::vector<std::pair<std::string, std::string>>     errors;
  centurion::cli::linked_run_observers                 observers(
      fixture.config_directory(), *setup.state().session_id_,
      [&](const auto& status) {
        const std::scoped_lock lock(mutex);
        statuses.push_back(status);
      },
      [&](std::string_view run_id, const auto& error) {
        const std::scoped_lock lock(mutex);
        errors.emplace_back(run_id, error.message_);
      },
      {.maximum_attempts_ = 1, .initial_delay_ = std::chrono::milliseconds(1), .maximum_delay_ = std::chrono::milliseconds(1)});

  std::vector<std::string> run_ids;
  for (std::size_t index = 0; index < 3U; ++index) {
    REQUIRE(setup.submit(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id)).has_value());
    run_ids.push_back(setup.state().linked_runs_.back().run_id_);
  }
  observers.observe(setup.state());

  for (const auto& run_id : run_ids) {
    transition(fixture.repository(), run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
               "workflow.status_changed");
    transition(fixture.repository(), run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
               "workflow.running");
    transition(fixture.repository(), run_id, centurion::store::run_status::running, centurion::store::run_status::completed, 3,
               "workflow.completed", R"({"ok":true})");
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < deadline) {
    {
      const std::scoped_lock lock(mutex);
      if (std::ranges::all_of(run_ids, [&](const auto& run_id) {
            return std::ranges::any_of(statuses,
                                       [&](const auto& status) { return status.run_id_ == run_id && status.terminal_; });
          }))
        break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  observers.stop();

  const std::scoped_lock lock(mutex);
  CHECK(errors.empty());
  for (const auto& run_id : run_ids)
    CHECK(std::ranges::any_of(statuses, [&](const auto& status) { return status.run_id_ == run_id && status.terminal_; }));
}

TEST_CASE("TUI observer ownership enforces one shared cap and deduplicates explicit replacement",
          "[cli][tui][linked-run][observer-limit][dedupe]") {
  SECTION("automatic observers share the sixteen-run cap") {
    cli_fixture                        fixture;
    centurion::cli::console_controller setup(fixture.config_directory());
    REQUIRE(setup.create_session("TUI active observer cap").has_value());
    for (std::size_t index = 0; index < 17U; ++index)
      REQUIRE(setup.submit(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id)).has_value());
    const auto rejected_run_id = setup.state().linked_runs_.back().run_id_;

    std::mutex                                       mutex;
    std::vector<std::pair<std::string, std::string>> errors;
    centurion::cli::linked_run_observers             observers(
        fixture.config_directory(), *setup.state().session_id_, [](const auto&) {},
        [&](std::string_view run_id, const auto& error) {
          const std::scoped_lock lock(mutex);
          errors.emplace_back(run_id, error.message_);
        });
    observers.observe(setup.state());
    observers.stop();
    const std::scoped_lock lock(mutex);
    CHECK(std::ranges::any_of(errors, [&](const auto& error) {
      return error.first == rejected_run_id && error.second.contains("observer limit reached");
    }));
  }

  SECTION("explicit cursor replaces automatic ownership without duplicate status") {
    cli_fixture                        fixture;
    centurion::cli::console_controller setup(fixture.config_directory());
    REQUIRE(setup.create_session("TUI explicit replacement").has_value());
    REQUIRE(setup.submit(std::format("/workflow run {}", centurion::store::builtin_workflow_definition_id)).has_value());
    const auto run_id = setup.state().linked_runs_.front().run_id_;

    std::mutex                                           mutex;
    std::vector<centurion::cli::console_run_status_view> statuses;
    centurion::cli::linked_run_observers                 observers(
        fixture.config_directory(), *setup.state().session_id_,
        [&](const auto& status) {
          const std::scoped_lock lock(mutex);
          statuses.push_back(status);
        },
        [](std::string_view, const auto&) {},
        {.maximum_attempts_ = 1, .initial_delay_ = std::chrono::milliseconds(1), .maximum_delay_ = std::chrono::milliseconds(1)});
    observers.observe(setup.state());
    const auto pending_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < pending_deadline) {
      {
        const std::scoped_lock lock(mutex);
        if (!statuses.empty())
          break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(setup.submit(std::format("/run follow {} 0", run_id)).has_value());
    observers.observe(setup.state());
    transition(fixture.repository(), run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
               "workflow.status_changed");
    const auto runnable_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < runnable_deadline) {
      {
        const std::scoped_lock lock(mutex);
        if (std::ranges::any_of(statuses, [](const auto& status) { return status.sequence_ == 2U; }))
          break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    observers.stop();
    const std::scoped_lock lock(mutex);
    CHECK(std::ranges::count_if(statuses, [](const auto& status) { return status.sequence_ == 1U; }) == 1);
    CHECK(std::ranges::count_if(statuses, [](const auto& status) { return status.sequence_ == 2U; }) == 1);
  }
}

TEST_CASE("terminal REPL restores active input while following delayed output across reconnect",
          "[cli][repl][terminal][follow][reconnect][tcp]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("terminal delayed output").has_value());
  const auto         session_id = *setup.state().session_id_;
  std::array<int, 2> input_pipe{};
  REQUIRE(::pipe(input_pipe.data()) == 0);

  concurrency_detecting_buffer output_buffer;
  std::ostream                 output(&output_buffer);
  std::ostringstream error;
  int                exit_code = -1;
  std::jthread       repl([&] {
    exit_code = centurion::cli::run_terminal_repl_io({.config_directory_ = fixture.config_directory(), .session_id_ = session_id},
                                                     input_pipe[0], output, error, 80);
  });

  const auto wait_for = [&](std::string_view needle) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!output_buffer.text().contains(needle) && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    INFO(output_buffer.text());
    REQUIRE(output_buffer.text().contains(needle));
  };

  constexpr std::string_view active_input = "still editing";
  REQUIRE(::write(input_pipe[1], active_input.data(), active_input.size()) == static_cast<ssize_t>(active_input.size()));
  wait_for("centurion> still editing");
  append_console_entry(fixture.database_path(), session_id, 1, "assistant_output", "terminal answer");
  wait_for("assistant: terminal answer");
  fixture.restart_listener();
  append_console_entry(fixture.database_path(), session_id, 2, "daemon_notice", "terminal notice");
  wait_for("notice: terminal notice");
  constexpr std::string_view quit = "\x03:quit\n";
  REQUIRE(::write(input_pipe[1], quit.data(), quit.size()) == static_cast<ssize_t>(quit.size()));
  REQUIRE(::close(input_pipe[1]) == 0);
  repl.join();
  REQUIRE(::close(input_pipe[0]) == 0);

  INFO(error.str());
  INFO(output_buffer.text());
  CHECK(exit_code == 0);
  CHECK(error.str().empty());
  const auto output_text = output_buffer.text();
  CHECK(output_text.find("assistant: terminal answer") != std::string::npos);
  CHECK(output_text.find("notice: terminal notice") != std::string::npos);
  CHECK(output_text.find("centurion> still editing") != std::string::npos);
  const auto answer = output_text.find("assistant: terminal answer");
  REQUIRE(answer != std::string::npos);
  CHECK(output_text.find("centurion> still editing", answer) != std::string::npos);
  CHECK(output_text.find("assistant: terminal answer", answer + 1) == std::string::npos);
  CHECK_FALSE(output_buffer.overlap());
}

TEST_CASE("terminal REPL restores raw terminal mode on EOF", "[cli][repl][terminal][raw-mode]") {
  cli_fixture fixture;
  int         master_fd{-1};
  int         slave_fd{-1};
  REQUIRE(::openpty(&master_fd, &slave_fd, nullptr, nullptr, nullptr) == 0);
  termios original{};
  REQUIRE(::tcgetattr(slave_fd, &original) == 0);

  std::ostringstream output;
  std::ostringstream error;
  int                exit_code{-1};
  std::jthread       repl([&] {
    exit_code =
        centurion::cli::run_terminal_repl_io({.config_directory_ = fixture.config_directory()}, slave_fd, output, error, 80);
  });

  termios    active{};
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  do {
    REQUIRE(::tcgetattr(slave_fd, &active) == 0);
    if ((active.c_lflag & (ICANON | ECHO | ISIG)) == 0) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  } while (std::chrono::steady_clock::now() < deadline);
  REQUIRE((active.c_lflag & (ICANON | ECHO | ISIG)) == 0);

  constexpr char eof = '\x04';
  REQUIRE(::write(master_fd, &eof, 1) == 1);
  repl.join();

  termios restored{};
  REQUIRE(::tcgetattr(slave_fd, &restored) == 0);
  CHECK(exit_code == 0);
  CHECK(error.str().empty());
  CHECK(restored.c_iflag == original.c_iflag);
  CHECK(restored.c_oflag == original.c_oflag);
  CHECK(restored.c_cflag == original.c_cflag);
  CHECK(restored.c_lflag == original.c_lflag);
  CHECK(std::ranges::equal(restored.c_cc, original.c_cc));
  REQUIRE(::close(master_fd) == 0);
  REQUIRE(::close(slave_fd) == 0);
}

TEST_CASE("terminal REPL slash detach restores raw mode without daemon submission",
          "[cli][repl][local-control][terminal][raw-mode]") {
  cli_fixture fixture;
  int         master_fd{-1};
  int         slave_fd{-1};
  REQUIRE(::openpty(&master_fd, &slave_fd, nullptr, nullptr, nullptr) == 0);
  termios original{};
  REQUIRE(::tcgetattr(slave_fd, &original) == 0);

  std::ostringstream output;
  std::ostringstream error;
  int                exit_code{-1};
  std::jthread       repl([&] {
    exit_code =
        centurion::cli::run_terminal_repl_io({.config_directory_ = fixture.config_directory()}, slave_fd, output, error, 80);
  });

  termios    active{};
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  do {
    REQUIRE(::tcgetattr(slave_fd, &active) == 0);
    if ((active.c_lflag & (ICANON | ECHO | ISIG)) == 0)
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  } while (std::chrono::steady_clock::now() < deadline);
  REQUIRE((active.c_lflag & (ICANON | ECHO | ISIG)) == 0);

  constexpr std::string_view detach = "  /exit  \r";
  REQUIRE(::write(master_fd, detach.data(), detach.size()) == static_cast<ssize_t>(detach.size()));
  repl.join();

  termios restored{};
  REQUIRE(::tcgetattr(slave_fd, &restored) == 0);
  CHECK(exit_code == 0);
  CHECK(error.str().empty());
  CHECK(restored.c_iflag == original.c_iflag);
  CHECK(restored.c_oflag == original.c_oflag);
  CHECK(restored.c_cflag == original.c_cflag);
  CHECK(restored.c_lflag == original.c_lflag);
  CHECK(std::ranges::equal(restored.c_cc, original.c_cc));
  REQUIRE(::close(master_fd) == 0);
  REQUIRE(::close(slave_fd) == 0);
}

TEST_CASE("stream REPL reports unknown and incomplete daemon commands with catalog help and continues",
          "[cli][repl][command-error][recoverable]") {
  cli_fixture        fixture;
  std::istringstream input("/does-not-exist\n/workflow\n/help\n:quit\n");
  std::ostringstream output;
  std::ostringstream error;

  CHECK(centurion::cli::run_repl(centurion::cli::repl_options{.config_directory_ = fixture.config_directory()}, input, output,
                                 error) == 0);
  CHECK(error.str().find("error: unknown command") != std::string::npos);
  CHECK(error.str().find("error: command prefix is incomplete or ambiguous") != std::string::npos);
  CHECK(error.str().find("hint: use /help") != std::string::npos);
  CHECK(error.str().find("commands:\n") != std::string::npos);
  CHECK(error.str().find("/workflow run <definition-id> [input-json]") != std::string::npos);
  CHECK(output.str().find("command: /help") != std::string::npos);
}

TEST_CASE("terminal REPL restores a rejected line at its cursor and submits only the corrected command",
          "[cli][repl][terminal][command-error][recoverable]") {
  cli_fixture        fixture;
  std::array<int, 2> input_pipe{};
  REQUIRE(::pipe(input_pipe.data()) == 0);
  std::ostringstream output;
  std::ostringstream error;
  int                exit_code{-1};
  std::jthread       repl([&] {
    exit_code =
        centurion::cli::run_terminal_repl_io({.config_directory_ = fixture.config_directory()}, input_pipe[0], output, error, 80);
  });

  constexpr std::string_view input = "/hep\x1b[D\nl\n:quit\n";
  REQUIRE(::write(input_pipe[1], input.data(), input.size()) == static_cast<ssize_t>(input.size()));
  REQUIRE(::close(input_pipe[1]) == 0);
  repl.join();
  REQUIRE(::close(input_pipe[0]) == 0);

  CHECK(exit_code == 0);
  CHECK(error.str().find("error: unknown command '/hep'") != std::string::npos);
  CHECK(error.str().find("commands:\n") != std::string::npos);
  CHECK(output.str().find("command: /help") != std::string::npos);
  const auto accepted = output.str().find("command: /help");
  REQUIRE(accepted != std::string::npos);
  CHECK(output.str().find("command: /help", accepted + 1) == std::string::npos);
}
