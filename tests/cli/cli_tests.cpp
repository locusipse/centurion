/**
 * @file
 * @brief Verifies CLI parsing, ingress, console control, REPL, and TUI behavior.
 *
 * The suite composes private CLI and daemon seams to exercise command routing, transport failure mapping, reconnects,
 * local controls, model/workspace operations, state reduction, and terminal rendering.
 */
#include "console_engine.hpp"
#include "console_ingress.hpp"
#include "grpc_ingress.hpp"
#include "ingress.hpp"
#include "tcp_ingress.hpp"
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
#include <sys/un.h>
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

constexpr std::string_view valid_token = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

/// Marks a fixture listener non-blocking so a polled `accept` can never block.
/// See the note on `submit_disposition_server::serve` for why that matters.
auto make_non_blocking(int fd) -> bool {
  const auto flags = ::fcntl(fd, F_GETFL, 0);
  return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

/// Clears `O_NONBLOCK` on a socket returned by `accept`. BSD-derived stacks —
/// macOS among them — hand the accepted socket the *listener's* file status
/// flags, so without this the fixtures' blocking reads would fail with EAGAIN
/// instead of waiting for the request.
auto restore_blocking(int fd) -> void {
  const auto flags = ::fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    ::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  }
}

class reconnecting_run_service final : public ::centurion::v1::RunService::Service {
public:
  enum class behavior {
    reconnect,
    block_until_cancelled,
    progress_across_many_reconnects,
    server_cancelled,
    invalid_terminal,
    expired_terminal
  };

  explicit reconnecting_run_service(behavior selected = behavior::reconnect) : behavior_(selected) {
  }

  behavior                   behavior_;
  std::atomic<bool>          entered_{false};
  std::vector<std::uint64_t> requested_cursors_;

  auto WatchRun(::grpc::ServerContext* context, const ::centurion::v1::WatchRunRequest* request,
                ::grpc::ServerWriter<::centurion::v1::WatchRunResponse>* writer) -> ::grpc::Status override {
    requested_cursors_.push_back(request->after_sequence());
    entered_.store(true);
    if (behavior_ == behavior::block_until_cancelled) {
      while (!context->IsCancelled())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      return {::grpc::StatusCode::CANCELLED, "client cancelled active watch"};
    }
    if (behavior_ == behavior::server_cancelled)
      return {::grpc::StatusCode::CANCELLED, "server cancelled active watch"};
    ::centurion::v1::WatchRunResponse response;
    auto*                             event = response.mutable_event();
    event->set_run_id(request->run_id());
    if (behavior_ == behavior::invalid_terminal || behavior_ == behavior::expired_terminal) {
      event->set_sequence(request->after_sequence() + 1U);
      event->mutable_interaction_terminal()->set_status(behavior_ == behavior::invalid_terminal
                                                            ? ::centurion::v1::INTERACTION_STATUS_PENDING
                                                            : ::centurion::v1::INTERACTION_STATUS_EXPIRED);
      static_cast<void>(writer->Write(response));
      return ::grpc::Status::OK;
    }
    if (behavior_ == behavior::progress_across_many_reconnects) {
      event->set_sequence(request->after_sequence() + 1U);
      event->mutable_started();
      if (!writer->Write(response))
        return {::grpc::StatusCode::CANCELLED, "client stopped"};
      return event->sequence() < 13U ? ::grpc::Status(::grpc::StatusCode::UNAVAILABLE, "progressing reconnect")
                                     : ::grpc::Status::OK;
    }
    event->set_sequence(6U);
    event->mutable_started();
    if (!writer->Write(response))
      return {::grpc::StatusCode::CANCELLED, "client stopped"};
    if (requested_cursors_.size() == 1U)
      return {::grpc::StatusCode::UNAVAILABLE, "deliberate reconnect"};
    event->set_sequence(7U);
    if (!writer->Write(response))
      return {::grpc::StatusCode::CANCELLED, "client stopped"};
    return ::grpc::Status::OK;
  }
};

/**
 * @brief This binary hosts the TCP listener in-process, so it ignores SIGPIPE
 * as centuriond does. Several cases close a connection before reading its
 * response; on Linux the listener's write then raises SIGPIPE, which killed
 * this whole binary. Set once, before any case runs.
 */
[[maybe_unused]] const bool sigpipe_ignored = (::signal(SIGPIPE, SIG_IGN), true);

class client_grpc_fixture {
  reconnecting_run_service&       _runs;
  std::filesystem::path           _socket_directory;
  std::unique_ptr<::grpc::Server> _server;

public:
  centurion::cli::grpc_endpoint endpoint_;

  explicit client_grpc_fixture(reconnecting_run_service& runs) : _runs(runs) {
    // A fixed short root, not temp_directory_path(): a Unix socket path must
    // fit sun_path, and TMPDIR alone can exceed it on macOS (task 6921).
    // mkdtemp creates the directory owner-only and unique.
    std::string socket_template("/tmp/ccg-XXXXXX");
    REQUIRE(::mkdtemp(socket_template.data()) != nullptr);
    _socket_directory      = socket_template;
    const auto socket_path = (_socket_directory / "client-test.sock").string();
    INFO(socket_path);
    REQUIRE(socket_path.size() < sizeof(sockaddr_un{}.sun_path));
    const auto            target = std::format("unix:{}", socket_path);
    ::grpc::ServerBuilder builder;
    builder.AddListeningPort(target, ::grpc::InsecureServerCredentials());
    builder.RegisterService(&_runs);
    _server = builder.BuildAndStart();
    REQUIRE(_server != nullptr);
    endpoint_.target_   = target;
    endpoint_.deadline_ = std::chrono::seconds(2);
  }

  ~client_grpc_fixture() {
    _server->Shutdown();
    _server->Wait();
    std::error_code ignored;
    std::filesystem::remove_all(_socket_directory, ignored);
  }
};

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
class server_thread_failures {
  mutable std::mutex       _mutex;
  std::vector<std::string> _messages;

public:
  auto record(bool condition, std::string message) -> bool {
    if (!condition) {
      const std::scoped_lock lock(_mutex);
      _messages.push_back(std::move(message));
    }
    return condition;
  }

  auto record(std::string message) -> void {
    const std::scoped_lock lock(_mutex);
    _messages.push_back(std::move(message));
  }

  [[nodiscard]] auto messages() const -> std::vector<std::string> {
    const std::scoped_lock lock(_mutex);
    return _messages;
  }
};

/**
 * @brief Replay a joined server thread's recorded failures as test-thread assertions.
 *
 * `FAIL_CHECK` rather than `FAIL`: this runs from a fixture destructor, which may itself be running during stack
 * unwinding from an earlier failed assertion, and a throwing assertion there would terminate the process.
 */
auto replay_server_thread_failures(const server_thread_failures& failures) -> void {
  for (const auto& message : failures.messages()) {
    FAIL_CHECK(message);
  }
}

class submit_disposition_server {
  std::filesystem::path    _path;
  int                      _listener{-1};
  std::uint16_t            _port{};
  std::atomic<int>         _disposition;
  std::mutex               _mutex;
  std::vector<std::string> _submit_request_ids;
  server_thread_failures   _failures;
  std::jthread             _thread;

  static auto receive_all(int fd, void* buffer, std::size_t size) -> bool {
    auto* bytes = static_cast<unsigned char*>(buffer);
    while (size > 0) {
      const auto received = ::recv(fd, bytes, size, 0);
      if (received <= 0) {
        return false;
      }
      bytes += received;
      size -= static_cast<std::size_t>(received);
    }
    return true;
  }

  static auto send_all(int fd, const void* buffer, std::size_t size) -> bool {
    const auto* bytes = static_cast<const unsigned char*>(buffer);
    while (size > 0) {
      const auto written = ::send(fd, bytes, size, 0);
      if (written <= 0) {
        return false;
      }
      bytes += written;
      size -= static_cast<std::size_t>(written);
    }
    return true;
  }

  // Records rather than asserts: this runs on the server thread. See `server_thread_failures`.
  auto send_frame(int fd, std::uint8_t kind, const ::google::protobuf::MessageLite* message = nullptr) -> void {
    std::string payload;
    if (!_failures.record(message == nullptr || message->SerializeToString(&payload),
                          "fake projection server could not serialize a response")) {
      return;
    }
    std::array<unsigned char, 5> header{};
    header[0]         = kind;
    const auto length = static_cast<std::uint32_t>(payload.size());
    header[1]         = static_cast<unsigned char>((length >> 24U) & 0xffU);
    header[2]         = static_cast<unsigned char>((length >> 16U) & 0xffU);
    header[3]         = static_cast<unsigned char>((length >> 8U) & 0xffU);
    header[4]         = static_cast<unsigned char>(length & 0xffU);
    if (!_failures.record(send_all(fd, header.data(), header.size()),
                          "fake projection server could not send a frame header")) {
      return;
    }
    _failures.record(payload.empty() || send_all(fd, payload.data(), payload.size()),
                     "fake projection server could not send a frame payload");
  }

  static auto populate_session(::centurion::v1::ConsoleSession* session) -> void {
    session->set_id("019b0000-0000-7000-8000-0000000000f0");
    session->set_status(::centurion::v1::CONSOLE_SESSION_STATUS_OPEN);
  }

  auto handle(int fd) -> void {
    std::array<unsigned char, 5> header{};
    if (!receive_all(fd, header.data(), header.size())) {
      return;
    }
    const auto  length = (static_cast<std::uint32_t>(header[1]) << 24U) | (static_cast<std::uint32_t>(header[2]) << 16U) |
                         (static_cast<std::uint32_t>(header[3]) << 8U) | static_cast<std::uint32_t>(header[4]);
    std::string payload(length, '\0');
    if (!payload.empty() && !receive_all(fd, payload.data(), payload.size())) {
      return;
    }
    if (!_failures.record(payload.starts_with(valid_token), "fake projection server received an unauthenticated request")) {
      return;
    }
    const auto request = std::string_view(payload).substr(valid_token.size());
    switch (header[0]) {
    case 4: {
      ::centurion::v1::CreateConsoleSessionResponse response;
      populate_session(response.mutable_session());
      send_frame(fd, 1, &response);
      break;
    }
    case 5: {
      ::centurion::v1::GetConsoleSessionResponse response;
      populate_session(response.mutable_session());
      send_frame(fd, 1, &response);
      break;
    }
    case 8: {
      // A fully capable daemon: the REPL negotiates the `/workspace` controls once per connection and this fake
      // stands in for an ordinary daemon rather than a degraded one.
      ::centurion::v1::CheckResponse response;
      response.set_status(::centurion::v1::HEALTH_STATUS_SERVING);
      (*response.mutable_capabilities())["centurion.workspace.registry"]  = 1;
      (*response.mutable_capabilities())["centurion.workspace.selection"] = 1;
      send_frame(fd, 1, &response);
      break;
    }
    case 9: {
      ::centurion::v1::SubmitConsoleInputRequest parsed;
      if (!_failures.record(parsed.ParseFromArray(request.data(), static_cast<int>(request.size())),
                            "fake projection server could not parse a request")) {
        return;
      }
      {
        const std::scoped_lock lock(_mutex);
        _submit_request_ids.push_back(parsed.request_id());
      }
      ::centurion::v1::SubmitConsoleInputResponse response;
      response.mutable_result()->set_disposition(static_cast<::centurion::v1::ConsoleInputDisposition>(_disposition.load()));
      send_frame(fd, 1, &response);
      break;
    }
    case 10:
      send_frame(fd, 2);
      break;
    case 11: {
      ::centurion::v1::GetConsoleCommandCatalogResponse response;
      response.mutable_catalog()->set_version(1);
      send_frame(fd, 1, &response);
      break;
    }
    case 12: {
      ::centurion::v1::RefreshModelsRequest parsed;
      if (!_failures.record(parsed.ParseFromArray(request.data(), static_cast<int>(request.size())),
                            "fake projection server could not parse a request")) {
        return;
      }
      _failures.record(!parsed.request_id().empty(), "RefreshModels arrived without an idempotency key");
      ::centurion::v1::RefreshModelsResponse response;
      response.mutable_result()->set_catalog_revision(42U);
      send_frame(fd, 1, &response);
      break;
    }
    case 24: {
      ::centurion::v1::ListModelsRequest parsed;
      if (!_failures.record(parsed.ParseFromArray(request.data(), static_cast<int>(request.size())),
                            "fake projection server could not parse a request")) {
        return;
      }
      ::centurion::v1::ListModelsResponse response;
      const auto                          append_model = [&response](std::string provider, std::string model) {
        auto* entry = response.add_models();
        entry->set_provider(std::move(provider));
        entry->set_model(std::move(model));
        entry->set_selection_eligible(true);
      };
      append_model("openai", "gpt-safe");
      append_model("open\nai", "gpt-line-feed");
      append_model("openai", "gpt\rcarriage-return");
      append_model("openai", std::string("gpt-escape") + '\x1b' + "[2J");
      send_frame(fd, 1, &response);
      break;
    }
    default:
      _failures.record(std::format("unexpected fake console method {}", header[0]));
    }
  }

  // The listener is polled rather than blocked on, and is itself non-blocking.
  // The three sibling projection fixtures in this file share this shape and
  // refer back to this note.
  //
  // Polling is what lets the destructor join before it closes: `accept` is
  // entered only when a connection is already queued, so the descriptor is
  // never closed out from under a blocked call and its number is never freed
  // while this thread might still name it. Waking a blocked `accept` with
  // `::shutdown` is not an option — on macOS `shutdown` on a *listening* socket
  // fails with ENOTCONN and leaves `accept` blocked, and it was the `close`
  // that followed which actually unblocked it, which is exactly the descriptor
  // reuse window being removed here.
  //
  // `O_NONBLOCK` closes the hole that polling leaves behind. `poll` reporting
  // POLLIN is not a promise that `accept` will succeed: if the peer aborts in
  // between, Linux drops the connection from the accept queue and a blocking
  // `accept` waits forever — and with the join now ahead of the close, nothing
  // is left that can break it loose, so the failure mode is an unbounded hang.
  // Non-blocking, that race yields EAGAIN and the loop simply polls again.
  auto serve(std::stop_token stop) -> void {
    while (!stop.stop_requested()) {
      ::pollfd   waiting{.fd = _listener, .events = POLLIN, .revents = 0};
      const auto ready = ::poll(&waiting, 1, 20);
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        return;
      }
      if (ready == 0) {
        continue;
      }
      const auto fd = ::accept(_listener, nullptr, nullptr);
      if (fd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNABORTED) {
          continue;
        }
        return;
      }
      restore_blocking(fd);
      handle(fd);
      ::close(fd);
    }
  }

public:
  explicit submit_disposition_server(int disposition)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-cli-submit-fake-{}", std::chrono::steady_clock::now().time_since_epoch().count())),
        _disposition(disposition) {
    _listener = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(_listener >= 0);
    const int reuse = 1;
    REQUIRE(::setsockopt(_listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0);
    ::sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(_listener, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(_listener, 16) == 0);
    REQUIRE(make_non_blocking(_listener));
    ::socklen_t address_size = sizeof(address);
    REQUIRE(::getsockname(_listener, reinterpret_cast<::sockaddr*>(&address), &address_size) == 0);
    _port = ntohs(address.sin_port);

    std::filesystem::create_directories(config_directory());
    {
      std::ofstream config(config_directory() / "config", std::ios::binary | std::ios::trunc);
      config << std::format(R"({{"port":{}}})", _port);
    }
    {
      std::ofstream token(config_directory() / "token", std::ios::binary | std::ios::trunc);
      token << valid_token << '\n';
    }
    std::filesystem::permissions(config_directory() / "token",
                                 std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace);
    _thread = std::jthread([this](std::stop_token stop) { serve(stop); });
  }

  ~submit_disposition_server() {
    // Join before closing: `close` frees the fd *number*, which the kernel may
    // hand straight to another thread in this process. The stop request alone
    // ends `serve`, bounded by its poll interval.
    _thread.request_stop();
    _thread.join();
    ::close(_listener);
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
    // The server thread is joined, so its recording is complete and this is the
    // test thread: the only point at which its failures can be asserted safely.
    replay_server_thread_failures(_failures);
  }

  submit_disposition_server(const submit_disposition_server&)                    = delete;
  auto operator=(const submit_disposition_server&) -> submit_disposition_server& = delete;

  [[nodiscard]] auto config_directory() const -> std::filesystem::path {
    return _path / "config";
  }

  auto set_disposition(int disposition) -> void {
    _disposition.store(disposition);
  }

  [[nodiscard]] auto submit_request_ids() -> std::vector<std::string> {
    const std::scoped_lock lock(_mutex);
    return _submit_request_ids;
  }
};

class workspace_pagination_server {
  std::filesystem::path    _path;
  int                      _listener{-1};
  std::uint16_t            _port{};
  bool                     _repeat_second_token{};
  std::mutex               _mutex;
  std::vector<std::string> _page_tokens;
  server_thread_failures   _failures;
  std::jthread             _thread;

  static auto receive_all(int fd, void* buffer, std::size_t size) -> bool {
    auto* bytes = static_cast<unsigned char*>(buffer);
    while (size > 0) {
      const auto received = ::recv(fd, bytes, size, 0);
      if (received <= 0) {
        return false;
      }
      bytes += received;
      size -= static_cast<std::size_t>(received);
    }
    return true;
  }

  static auto send_all(int fd, const void* buffer, std::size_t size) -> bool {
    const auto* bytes = static_cast<const unsigned char*>(buffer);
    while (size > 0) {
      const auto written = ::send(fd, bytes, size, 0);
      if (written <= 0) {
        return false;
      }
      bytes += written;
      size -= static_cast<std::size_t>(written);
    }
    return true;
  }

  // Records rather than asserts: this runs on the server thread. See `server_thread_failures`.
  auto send_frame(int fd, const ::google::protobuf::MessageLite& message) -> void {
    std::string payload;
    if (!_failures.record(message.SerializeToString(&payload), "fake projection server could not serialize a response")) {
      return;
    }
    std::array<unsigned char, 5> header{};
    header[0]         = 1;
    const auto length = static_cast<std::uint32_t>(payload.size());
    header[1]         = static_cast<unsigned char>((length >> 24U) & 0xffU);
    header[2]         = static_cast<unsigned char>((length >> 16U) & 0xffU);
    header[3]         = static_cast<unsigned char>((length >> 8U) & 0xffU);
    header[4]         = static_cast<unsigned char>(length & 0xffU);
    if (!_failures.record(send_all(fd, header.data(), header.size()),
                          "fake projection server could not send a frame header")) {
      return;
    }
    _failures.record(send_all(fd, payload.data(), payload.size()), "fake projection server could not send a frame payload");
  }

  static auto append_workspace(::centurion::v1::ListWorkspacesResponse& response, std::size_t index) -> void {
    auto* workspace = response.add_workspaces();
    workspace->set_id(std::format("019b0000-0000-7000-8000-{:012x}", index));
    workspace->set_revision(index + 1U);
    workspace->set_display_name(std::format("Workspace {:03}", index));
    workspace->set_status(::centurion::v1::WORKSPACE_STATUS_ACTIVE);
    workspace->set_registration_mode(::centurion::v1::WORKSPACE_REGISTRATION_MODE_HOST_NATIVE);
    workspace->set_mount_mode(::centurion::v1::WORKSPACE_MOUNT_MODE_READ_WRITE);
  }

  auto handle(int fd) -> void {
    std::array<unsigned char, 5> header{};
    if (!receive_all(fd, header.data(), header.size())) {
      return;
    }
    const auto  length = (static_cast<std::uint32_t>(header[1]) << 24U) | (static_cast<std::uint32_t>(header[2]) << 16U) |
                         (static_cast<std::uint32_t>(header[3]) << 8U) | static_cast<std::uint32_t>(header[4]);
    std::string payload(length, '\0');
    if (!payload.empty() && !receive_all(fd, payload.data(), payload.size())) {
      return;
    }
    if (!_failures.record(payload.starts_with(valid_token), "fake projection server received an unauthenticated request")) {
      return;
    }
    const auto request = std::string_view(payload).substr(valid_token.size());
    switch (header[0]) {
    case 8: {
      ::centurion::v1::CheckResponse response;
      response.set_status(::centurion::v1::HEALTH_STATUS_SERVING);
      (*response.mutable_capabilities())["centurion.workspace.registry"]  = 1;
      (*response.mutable_capabilities())["centurion.workspace.selection"] = 1;
      send_frame(fd, response);
      break;
    }
    case 11: {
      ::centurion::v1::GetConsoleCommandCatalogResponse response;
      response.mutable_catalog()->set_version(1);
      send_frame(fd, response);
      break;
    }
    case 21: {
      ::centurion::v1::ListWorkspacesRequest parsed;
      if (!_failures.record(parsed.ParseFromArray(request.data(), static_cast<int>(request.size())),
                            "fake projection server could not parse a request")) {
        return;
      }
      _failures.record(parsed.page().page_size() == 100,
                       std::format("ListWorkspaces requested page size {} rather than 100", parsed.page().page_size()));
      {
        const std::scoped_lock lock(_mutex);
        _page_tokens.push_back(parsed.page().page_token());
      }
      ::centurion::v1::ListWorkspacesResponse response;
      if (parsed.page().page_token().empty()) {
        for (std::size_t index = 0; index < 100; ++index) {
          append_workspace(response, index);
        }
        response.mutable_page()->set_next_page_token("page-2");
      } else {
        _failures.record(parsed.page().page_token() == "page-2",
                         std::format("ListWorkspaces continued with page token '{}' rather than 'page-2'",
                                     parsed.page().page_token()));
        for (std::size_t index = 100; index < 105; ++index) {
          append_workspace(response, index);
        }
        if (_repeat_second_token) {
          response.mutable_page()->set_next_page_token("page-2");
        }
      }
      send_frame(fd, response);
      break;
    }
    default:
      _failures.record(std::format("unexpected workspace pagination method {}", header[0]));
    }
  }

  // Polled, non-blocking listener; see `submit_disposition_server::serve`.
  auto serve(std::stop_token stop) -> void {
    while (!stop.stop_requested()) {
      ::pollfd   waiting{.fd = _listener, .events = POLLIN, .revents = 0};
      const auto ready = ::poll(&waiting, 1, 20);
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        return;
      }
      if (ready == 0) {
        continue;
      }
      const auto fd = ::accept(_listener, nullptr, nullptr);
      if (fd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNABORTED) {
          continue;
        }
        return;
      }
      restore_blocking(fd);
      handle(fd);
      ::close(fd);
    }
  }

public:
  explicit workspace_pagination_server(bool repeat_second_token = false)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-cli-workspace-pages-{}", std::chrono::steady_clock::now().time_since_epoch().count())),
        _repeat_second_token(repeat_second_token) {
    _listener = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(_listener >= 0);
    const int reuse = 1;
    REQUIRE(::setsockopt(_listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0);
    ::sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(_listener, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(_listener, 16) == 0);
    REQUIRE(make_non_blocking(_listener));
    ::socklen_t address_size = sizeof(address);
    REQUIRE(::getsockname(_listener, reinterpret_cast<::sockaddr*>(&address), &address_size) == 0);
    _port = ntohs(address.sin_port);

    std::filesystem::create_directories(config_directory());
    {
      std::ofstream config(config_directory() / "config", std::ios::binary | std::ios::trunc);
      config << std::format(R"({{"port":{}}})", _port);
    }
    {
      std::ofstream token(config_directory() / "token", std::ios::binary | std::ios::trunc);
      token << valid_token << '\n';
    }
    std::filesystem::permissions(config_directory() / "token",
                                 std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace);
    _thread = std::jthread([this](std::stop_token stop) { serve(stop); });
  }

  ~workspace_pagination_server() {
    // Join before closing: `close` frees the fd *number*, which the kernel may
    // hand straight to another thread in this process. The stop request alone
    // ends `serve`, bounded by its poll interval.
    _thread.request_stop();
    _thread.join();
    ::close(_listener);
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
    // The server thread is joined, so its recording is complete and this is the
    // test thread: the only point at which its failures can be asserted safely.
    replay_server_thread_failures(_failures);
  }

  workspace_pagination_server(const workspace_pagination_server&)                    = delete;
  auto operator=(const workspace_pagination_server&) -> workspace_pagination_server& = delete;

  [[nodiscard]] auto config_directory() const -> std::filesystem::path {
    return _path / "config";
  }

  [[nodiscard]] auto page_tokens() -> std::vector<std::string> {
    const std::scoped_lock lock(_mutex);
    return _page_tokens;
  }
};

/**
 * @brief Exact health capability projection a fake daemon should publish.
 *
 * A key absent from @ref capabilities_ is never written to the response, which is how the daemon publishes an
 * unadvertised capability; a key present at `0` is written verbatim, which is how a degraded console-plane axis is
 * published. The two must be indistinguishable from "unavailable" to every client surface.
 */
struct health_projection {
  ::centurion::v1::HealthStatus        status_{::centurion::v1::HEALTH_STATUS_SERVING};
  std::map<std::string, std::uint32_t> capabilities_{};
};

/**
 * @brief Fake loopback daemon that answers `Check` with an operator-chosen capability projection.
 *
 * The server counts the workspace RPCs it receives so a test can prove the client refused *before* the wire rather
 * than after the daemon rejected it, and it can be told to stop serving the command catalog so a reconnect to a
 * differently-configured daemon can be observed.
 */
class capability_projection_server {
  std::filesystem::path    _path;
  int                      _listener{-1};
  std::uint16_t            _port{};
  health_projection        _projection;
  std::atomic<bool>        _catalog_served{true};
  std::atomic<std::size_t> _health_checks{};
  std::atomic<std::size_t> _workspace_calls{};
  server_thread_failures   _failures;
  std::jthread             _thread;

  static auto receive_all(int fd, void* buffer, std::size_t size) -> bool {
    auto* bytes = static_cast<unsigned char*>(buffer);
    while (size > 0) {
      const auto received = ::recv(fd, bytes, size, 0);
      if (received <= 0) {
        return false;
      }
      bytes += received;
      size -= static_cast<std::size_t>(received);
    }
    return true;
  }

  static auto send_all(int fd, const void* buffer, std::size_t size) -> bool {
    const auto* bytes = static_cast<const unsigned char*>(buffer);
    while (size > 0) {
      const auto written = ::send(fd, bytes, size, 0);
      if (written <= 0) {
        return false;
      }
      bytes += written;
      size -= static_cast<std::size_t>(written);
    }
    return true;
  }

  // Records rather than asserts: this runs on the server thread. See `server_thread_failures`.
  auto send_frame(int fd, const ::google::protobuf::MessageLite& message) -> void {
    std::string payload;
    if (!_failures.record(message.SerializeToString(&payload), "fake projection server could not serialize a response")) {
      return;
    }
    std::array<unsigned char, 5> header{};
    header[0]         = 1;
    const auto length = static_cast<std::uint32_t>(payload.size());
    header[1]         = static_cast<unsigned char>((length >> 24U) & 0xffU);
    header[2]         = static_cast<unsigned char>((length >> 16U) & 0xffU);
    header[3]         = static_cast<unsigned char>((length >> 8U) & 0xffU);
    header[4]         = static_cast<unsigned char>(length & 0xffU);
    if (!_failures.record(send_all(fd, header.data(), header.size()),
                          "fake projection server could not send a frame header")) {
      return;
    }
    _failures.record(send_all(fd, payload.data(), payload.size()), "fake projection server could not send a frame payload");
  }

  auto handle(int fd) -> void {
    std::array<unsigned char, 5> header{};
    if (!receive_all(fd, header.data(), header.size())) {
      return;
    }
    const auto  length = (static_cast<std::uint32_t>(header[1]) << 24U) | (static_cast<std::uint32_t>(header[2]) << 16U) |
                         (static_cast<std::uint32_t>(header[3]) << 8U) | static_cast<std::uint32_t>(header[4]);
    std::string payload(length, '\0');
    if (!payload.empty() && !receive_all(fd, payload.data(), payload.size())) {
      return;
    }
    if (!_failures.record(payload.starts_with(valid_token), "fake projection server received an unauthenticated request")) {
      return;
    }
    const auto request = std::string_view(payload).substr(valid_token.size());
    switch (header[0]) {
    case 8: {
      _health_checks.fetch_add(1);
      ::centurion::v1::CheckResponse response;
      response.set_status(_projection.status_);
      for (const auto& [key, version] : _projection.capabilities_) {
        (*response.mutable_capabilities())[key] = version;
      }
      send_frame(fd, response);
      break;
    }
    case 11: {
      if (!_catalog_served.load()) {
        return;
      }
      ::centurion::v1::GetConsoleCommandCatalogResponse response;
      response.mutable_catalog()->set_version(1);
      auto* command = response.mutable_catalog()->add_commands();
      command->set_key("run.pause");
      command->add_path("run");
      command->add_path("pause");
      command->set_summary("Pause a linked run.");
      command->set_usage("/run pause <run-id>");
      command->set_mutating(true);
      // `available` and `required_capability` are deliberately left unset: a daemon that omits them advertises
      // nothing, and the client must not synthesize availability from their absence.
      send_frame(fd, response);
      break;
    }
    case 21: {
      _workspace_calls.fetch_add(1);
      ::centurion::v1::ListWorkspacesResponse response;
      send_frame(fd, response);
      break;
    }
    case 23: {
      _workspace_calls.fetch_add(1);
      ::centurion::v1::SelectWorkspaceRequest parsed;
      if (!_failures.record(parsed.ParseFromArray(request.data(), static_cast<int>(request.size())),
                            "fake projection server could not parse a request")) {
        return;
      }
      ::centurion::v1::SelectWorkspaceResponse response;
      auto*                                    selection = response.mutable_result()->mutable_selection();
      selection->set_console_session_id(parsed.console_session_id());
      auto* workspace = selection->mutable_workspace();
      workspace->set_id(parsed.workspace_id());
      workspace->set_revision(parsed.expected_workspace_revision());
      workspace->set_status(::centurion::v1::WORKSPACE_STATUS_ACTIVE);
      workspace->set_registration_mode(::centurion::v1::WORKSPACE_REGISTRATION_MODE_HOST_NATIVE);
      workspace->set_mount_mode(::centurion::v1::WORKSPACE_MOUNT_MODE_READ_ONLY);
      send_frame(fd, response);
      break;
    }
    default:
      _failures.record(std::format("unexpected capability projection method {}", header[0]));
    }
  }

  // Polled, non-blocking listener; see `submit_disposition_server::serve`.
  auto serve(std::stop_token stop) -> void {
    while (!stop.stop_requested()) {
      ::pollfd   waiting{.fd = _listener, .events = POLLIN, .revents = 0};
      const auto ready = ::poll(&waiting, 1, 20);
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        return;
      }
      if (ready == 0) {
        continue;
      }
      const auto fd = ::accept(_listener, nullptr, nullptr);
      if (fd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNABORTED) {
          continue;
        }
        return;
      }
      restore_blocking(fd);
      handle(fd);
      ::close(fd);
    }
  }

public:
  explicit capability_projection_server(health_projection projection)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-cli-capability-{}", std::chrono::steady_clock::now().time_since_epoch().count())),
        _projection(std::move(projection)) {
    _listener = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(_listener >= 0);
    const int reuse = 1;
    REQUIRE(::setsockopt(_listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0);
    ::sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(_listener, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(_listener, 16) == 0);
    REQUIRE(make_non_blocking(_listener));
    ::socklen_t address_size = sizeof(address);
    REQUIRE(::getsockname(_listener, reinterpret_cast<::sockaddr*>(&address), &address_size) == 0);
    _port = ntohs(address.sin_port);

    std::filesystem::create_directories(config_directory());
    {
      std::ofstream config(config_directory() / "config", std::ios::binary | std::ios::trunc);
      config << std::format(R"({{"port":{}}})", _port);
    }
    {
      std::ofstream token(config_directory() / "token", std::ios::binary | std::ios::trunc);
      token << valid_token << '\n';
    }
    std::filesystem::permissions(config_directory() / "token",
                                 std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace);
    _thread = std::jthread([this](std::stop_token stop) { serve(stop); });
  }

  ~capability_projection_server() {
    // The listener is closed only after the serve thread has been joined.
    // `close` releases the fd *number*, which the kernel is then free to hand to
    // any thread in this process; closing before the join left a window in which
    // the serve thread's `accept` could target a descriptor that now belongs to
    // something else. The join is bounded by `serve`'s poll interval, which is
    // what makes the stop request sufficient on its own.
    _thread.request_stop();
    _thread.join();
    ::close(_listener);
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
    // The server thread is joined, so its recording is complete and this is the
    // test thread: the only point at which its failures can be asserted safely.
    replay_server_thread_failures(_failures);
  }

  capability_projection_server(const capability_projection_server&)                    = delete;
  auto operator=(const capability_projection_server&) -> capability_projection_server& = delete;

  [[nodiscard]] auto config_directory() const -> std::filesystem::path {
    return _path / "config";
  }

  [[nodiscard]] auto health_checks() const -> std::size_t {
    return _health_checks.load();
  }

  [[nodiscard]] auto workspace_calls() const -> std::size_t {
    return _workspace_calls.load();
  }

  auto stop_serving_catalog() -> void {
    _catalog_served.store(false);
  }
};

class linked_run_projection_server {
  static constexpr std::string_view session_id = "019b0000-0000-7000-8000-0000000000f1";
  static constexpr std::string_view run_id     = "019b0000-0000-7000-8000-0000000000f2";

  std::filesystem::path                             _path;
  int                                               _listener{-1};
  std::uint16_t                                     _port{};
  std::atomic<std::size_t>                          _get_run_calls{};
  mutable std::mutex                                _mutex;
  std::vector<std::uint64_t>                        _watch_cursors;
  std::optional<::centurion::v1::InteractionStatus> _interaction_terminal_status;
  bool                                              _explicit_reconnect{};
  std::vector<std::string>                          _watch_console_sessions;
  server_thread_failures                            _failures;
  std::jthread                                      _thread;

  static auto receive_all(int fd, void* buffer, std::size_t size) -> bool {
    auto* bytes = static_cast<unsigned char*>(buffer);
    while (size > 0) {
      const auto received = ::recv(fd, bytes, size, 0);
      if (received <= 0) {
        return false;
      }
      bytes += received;
      size -= static_cast<std::size_t>(received);
    }
    return true;
  }

  static auto send_all(int fd, const void* buffer, std::size_t size) -> bool {
    const auto* bytes = static_cast<const unsigned char*>(buffer);
    while (size > 0) {
      const auto written = ::send(fd, bytes, size, 0);
      if (written <= 0) {
        return false;
      }
      bytes += written;
      size -= static_cast<std::size_t>(written);
    }
    return true;
  }

  // Records rather than asserts: this runs on the server thread. See `server_thread_failures`.
  auto send_frame(int fd, std::uint8_t kind, const ::google::protobuf::MessageLite* message = nullptr) -> void {
    std::string payload;
    if (!_failures.record(message == nullptr || message->SerializeToString(&payload),
                          "fake projection server could not serialize a response")) {
      return;
    }
    std::array<unsigned char, 5> header{};
    header[0]         = kind;
    const auto length = static_cast<std::uint32_t>(payload.size());
    header[1]         = static_cast<unsigned char>((length >> 24U) & 0xffU);
    header[2]         = static_cast<unsigned char>((length >> 16U) & 0xffU);
    header[3]         = static_cast<unsigned char>((length >> 8U) & 0xffU);
    header[4]         = static_cast<unsigned char>(length & 0xffU);
    if (!_failures.record(send_all(fd, header.data(), header.size()),
                          "fake projection server could not send a frame header")) {
      return;
    }
    _failures.record(payload.empty() || send_all(fd, payload.data(), payload.size()),
                     "fake projection server could not send a frame payload");
  }

  auto handle(int fd) -> void {
    std::array<unsigned char, 5> header{};
    if (!receive_all(fd, header.data(), header.size())) {
      return;
    }
    const auto  length = (static_cast<std::uint32_t>(header[1]) << 24U) | (static_cast<std::uint32_t>(header[2]) << 16U) |
                         (static_cast<std::uint32_t>(header[3]) << 8U) | static_cast<std::uint32_t>(header[4]);
    std::string payload(length, '\0');
    if (!payload.empty() && !receive_all(fd, payload.data(), payload.size())) {
      return;
    }
    if (!_failures.record(payload.starts_with(valid_token), "fake projection server received an unauthenticated request")) {
      return;
    }
    const auto request = std::string_view(payload).substr(valid_token.size());
    switch (header[0]) {
    case 2: {
      _get_run_calls.fetch_add(1);
      ::centurion::v1::GetRunResponse response;
      response.mutable_run()->set_id(run_id);
      response.mutable_run()->set_status(::centurion::v1::RUN_STATUS_PENDING);
      response.mutable_run()->set_last_event_sequence(0);
      send_frame(fd, 1, &response);
      break;
    }
    case 3: {
      ::centurion::v1::WatchRunRequest parsed;
      if (!_failures.record(parsed.ParseFromArray(request.data(), static_cast<int>(request.size())),
                            "fake projection server could not parse a request")) {
        return;
      }
      std::size_t watch_index{};
      {
        const std::scoped_lock lock(_mutex);
        _watch_cursors.push_back(parsed.after_sequence());
        _watch_console_sessions.push_back(parsed.console_session_id());
        watch_index = _watch_cursors.size() - 1U;
      }
      ::centurion::v1::WatchRunResponse response;
      response.mutable_event()->set_run_id(run_id);
      response.mutable_event()->set_sequence(_explicit_reconnect ? parsed.after_sequence() + 1U : 1U);
      if (_explicit_reconnect) {
        constexpr std::array statuses{::centurion::v1::RUN_STATUS_PENDING,       ::centurion::v1::RUN_STATUS_RUNNABLE,
                                      ::centurion::v1::RUN_STATUS_RUNNING,       ::centurion::v1::RUN_STATUS_WAITING_ACTIVITY,
                                      ::centurion::v1::RUN_STATUS_WAITING_RETRY, ::centurion::v1::RUN_STATUS_WAITING_USER};
        if (!_failures.record(watch_index < statuses.size(),
                              std::format("watch {} exceeded the {} scripted statuses", watch_index, statuses.size()))) {
          return;
        }
        response.mutable_event()->mutable_status_changed()->set_current_status(statuses[watch_index]);
      } else if (_interaction_terminal_status) {
        auto* terminal = response.mutable_event()->mutable_interaction_terminal();
        terminal->set_interaction_id("019b0000-0000-7000-8000-0000000000f4");
        terminal->set_status(*_interaction_terminal_status);
      } else if (watch_index == 0) {
        auto* terminal = response.mutable_event()->mutable_interaction_terminal();
        terminal->set_interaction_id("019b0000-0000-7000-8000-0000000000f4");
        terminal->set_status(::centurion::v1::INTERACTION_STATUS_PENDING);
      } else {
        response.mutable_event()->mutable_completed();
      }
      send_frame(fd, 1, &response);
      if (!_explicit_reconnect)
        send_frame(fd, 2);
      break;
    }
    case 5: {
      ::centurion::v1::GetConsoleSessionResponse response;
      response.mutable_session()->set_id(session_id);
      response.mutable_session()->set_status(::centurion::v1::CONSOLE_SESSION_STATUS_OPEN);
      response.mutable_session()->set_last_entry_sequence(1);
      send_frame(fd, 1, &response);
      break;
    }
    case 10: {
      ::centurion::v1::WatchConsoleResponse response;
      auto*                                 entry = response.mutable_entry();
      entry->set_id("019b0000-0000-7000-8000-0000000000f3");
      entry->set_console_session_id(session_id);
      entry->set_sequence(1);
      entry->set_kind(::centurion::v1::CONSOLE_ENTRY_KIND_COMMAND_RESULT);
      auto* link = entry->add_run_links();
      link->set_console_session_id(session_id);
      link->set_run_id(run_id);
      link->set_source_entry_id(entry->id());
      link->set_relationship(::centurion::v1::CONSOLE_RUN_RELATIONSHIP_WORKFLOW_COMMAND);
      send_frame(fd, 1, &response);
      send_frame(fd, 2);
      break;
    }
    case 11: {
      ::centurion::v1::GetConsoleCommandCatalogResponse response;
      response.mutable_catalog()->set_version(1);
      send_frame(fd, 1, &response);
      break;
    }
    case 13: {
      ::centurion::v1::PrepareRunFollowRequest parsed;
      if (!_failures.record(parsed.ParseFromArray(request.data(), static_cast<int>(request.size())),
                            "fake projection server could not parse a request")) {
        return;
      }
      ::centurion::v1::PrepareRunFollowResponse response;
      response.mutable_result()->set_console_session_id(parsed.console_session_id());
      response.mutable_result()->set_run_id(parsed.run_id());
      response.mutable_result()->set_after_sequence(parsed.after_sequence());
      response.mutable_result()->set_current_sequence(6);
      send_frame(fd, 1, &response);
      break;
    }
    default:
      _failures.record(std::format("unexpected linked-run fake method {}", header[0]));
    }
  }

  // Polled, non-blocking listener; see `submit_disposition_server::serve`.
  auto serve(std::stop_token stop) -> void {
    while (!stop.stop_requested()) {
      ::pollfd   waiting{.fd = _listener, .events = POLLIN, .revents = 0};
      const auto ready = ::poll(&waiting, 1, 20);
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        return;
      }
      if (ready == 0) {
        continue;
      }
      const auto fd = ::accept(_listener, nullptr, nullptr);
      if (fd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNABORTED) {
          continue;
        }
        return;
      }
      restore_blocking(fd);
      handle(fd);
      ::close(fd);
    }
  }

public:
  explicit linked_run_projection_server(
      std::optional<::centurion::v1::InteractionStatus> interaction_terminal_status = std::nullopt,
      bool                                              explicit_reconnect          = false)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-cli-run-projection-fake-{}", std::chrono::steady_clock::now().time_since_epoch().count())),
        _interaction_terminal_status(interaction_terminal_status), _explicit_reconnect(explicit_reconnect) {
    _listener = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(_listener >= 0);
    const int reuse = 1;
    REQUIRE(::setsockopt(_listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0);
    ::sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(_listener, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(_listener, 16) == 0);
    REQUIRE(make_non_blocking(_listener));
    ::socklen_t address_size = sizeof(address);
    REQUIRE(::getsockname(_listener, reinterpret_cast<::sockaddr*>(&address), &address_size) == 0);
    _port = ntohs(address.sin_port);

    std::filesystem::create_directories(config_directory());
    {
      std::ofstream config(config_directory() / "config", std::ios::binary | std::ios::trunc);
      config << std::format(R"({{"port":{}}})", _port);
    }
    {
      std::ofstream token(config_directory() / "token", std::ios::binary | std::ios::trunc);
      token << valid_token << '\n';
    }
    std::filesystem::permissions(config_directory() / "token",
                                 std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace);
    _thread = std::jthread([this](std::stop_token stop) { serve(stop); });
  }

  ~linked_run_projection_server() {
    // Join before closing: `close` frees the fd *number*, which the kernel may
    // hand straight to another thread in this process. The stop request alone
    // ends `serve`, bounded by its poll interval.
    _thread.request_stop();
    _thread.join();
    ::close(_listener);
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
    // The server thread is joined, so its recording is complete and this is the
    // test thread: the only point at which its failures can be asserted safely.
    replay_server_thread_failures(_failures);
  }

  [[nodiscard]] auto config_directory() const -> std::filesystem::path {
    return _path / "config";
  }

  [[nodiscard]] auto linked_run_id() const -> std::string_view {
    return run_id;
  }

  [[nodiscard]] auto console_session_id() const -> std::string_view {
    return session_id;
  }

  [[nodiscard]] auto get_run_calls() const -> std::size_t {
    return _get_run_calls.load();
  }

  [[nodiscard]] auto watch_cursors() const -> std::vector<std::uint64_t> {
    const std::scoped_lock lock(_mutex);
    return _watch_cursors;
  }

  [[nodiscard]] auto watch_console_sessions() const -> std::vector<std::string> {
    const std::scoped_lock lock(_mutex);
    return _watch_console_sessions;
  }
};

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

class concurrency_detecting_buffer : public std::streambuf {
  std::atomic_flag  _writing = ATOMIC_FLAG_INIT;
  std::atomic<bool> _overlap{};
  std::mutex        _text_mutex;
  std::string       _text;

  auto append(const char* text, std::size_t size) -> void {
    if (_writing.test_and_set()) {
      _overlap = true;
    }
    std::this_thread::yield();
    {
      const std::scoped_lock lock(_text_mutex);
      _text.append(text, size);
    }
    _writing.clear();
  }

protected:
  auto xsputn(const char* text, std::streamsize size) -> std::streamsize override {
    append(text, static_cast<std::size_t>(size));
    return size;
  }

  auto overflow(int_type character) -> int_type override {
    if (!traits_type::eq_int_type(character, traits_type::eof())) {
      const auto byte = traits_type::to_char_type(character);
      append(&byte, 1);
    }
    return character;
  }

public:
  [[nodiscard]] auto overlap() const noexcept -> bool {
    return _overlap.load();
  }

  [[nodiscard]] auto text() -> std::string {
    const std::scoped_lock lock(_text_mutex);
    return _text;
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

TEST_CASE("gRPC run watch reconnects from only the last sink-accepted durable cursor",
          "[cli][grpc][cursor][reconnect][no-local-execution]") {
  reconnecting_run_service      runs;
  client_grpc_fixture           fixture(runs);
  std::vector<std::uint64_t>    accepted;

  const auto watched = centurion::cli::watch_run_over_grpc(
      fixture.endpoint_, {.run_id_ = "run-1", .after_sequence_ = 5U, .console_session_id_ = "console-1"},
      [&accepted](const centurion::cli::watch_run_line& line) -> std::expected<void, centurion::cli::ingress_error> {
        accepted.push_back(line.sequence_);
        return {};
      },
      {});

  INFO((watched.has_value() ? std::string{} : watched.error().message_));
  REQUIRE(watched.has_value());
  CHECK(runs.requested_cursors_ == std::vector<std::uint64_t>{5U, 6U});
  CHECK(accepted == std::vector<std::uint64_t>{6U, 7U});
}

TEST_CASE("the gRPC fixture serves under a TMPDIR too deep for a Unix socket path", "[cli][grpc][fixture][6921]") {
  // macOS points TMPDIR at a ~49-byte per-user folder, and a socket path built
  // beneath it overran sun_path's 103 bytes: every case using this fixture
  // failed for anyone without TMPDIR=/tmp. Recreate a deeper one and require
  // the fixture to start anyway, so the socket location cannot drift back to
  // depending on the environment.
  std::string deep_template("/tmp/ctd-XXXXXX");
  REQUIRE(::mkdtemp(deep_template.data()) != nullptr);
  const std::filesystem::path deep_root(deep_template);
  const auto                  deep = deep_root / std::string(90, 'd');
  std::filesystem::create_directories(deep);

  // Restored on every exit, including a failed REQUIRE, so a direct run of
  // this binary does not carry the deep TMPDIR into later cases.
  struct tmpdir_override {
    std::optional<std::string> previous_;
    explicit tmpdir_override(const std::filesystem::path& value) {
      if (const char* const current = std::getenv("TMPDIR"); current != nullptr) {
        previous_ = current;
      }
      REQUIRE(::setenv("TMPDIR", value.c_str(), 1) == 0);
    }
    tmpdir_override(const tmpdir_override&)                    = delete;
    auto operator=(const tmpdir_override&) -> tmpdir_override& = delete;
    ~tmpdir_override() {
      if (previous_) {
        ::setenv("TMPDIR", previous_->c_str(), 1);
      } else {
        ::unsetenv("TMPDIR");
      }
    }
  };

  {
    const tmpdir_override override_tmpdir(deep);
    REQUIRE(std::filesystem::temp_directory_path() == deep);
    reconnecting_run_service runs;
    client_grpc_fixture      fixture(runs);
    CHECK(fixture.endpoint_.target_.size() - std::string_view("unix:").size() < sizeof(sockaddr_un{}.sun_path));
  }

  std::error_code ignored;
  std::filesystem::remove_all(deep_root, ignored);
}

TEST_CASE("active gRPC run watch observes stop cancellation without waiting for its deadline",
          "[cli][grpc][cancel][deadline][no-local-execution]") {
  reconnecting_run_service      runs(reconnecting_run_service::behavior::block_until_cancelled);
  client_grpc_fixture           fixture(runs);
  fixture.endpoint_.deadline_ = std::chrono::seconds(2);
  std::optional<std::expected<void, centurion::cli::ingress_error>> watched;
  std::stop_source                                                  stop;
  const auto                                                        started = std::chrono::steady_clock::now();
  std::jthread                                                      worker([&] {
    watched = centurion::cli::watch_run_over_grpc(
        fixture.endpoint_, {.run_id_ = "run-1", .after_sequence_ = 11U, .console_session_id_ = "console-1"},
        [](const centurion::cli::watch_run_line&) -> std::expected<void, centurion::cli::ingress_error> { return {}; },
        stop.get_token());
  });
  while (!runs.entered_.load())
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  stop.request_stop();
  worker.join();

  REQUIRE(watched.has_value());
  CHECK(watched->has_value());
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(1));
  CHECK(runs.requested_cursors_ == std::vector<std::uint64_t>{11U});
}

TEST_CASE("active gRPC run watch applies the configured deadline to every reconnect attempt",
          "[cli][grpc][deadline][reconnect][no-local-execution]") {
  reconnecting_run_service      runs(reconnecting_run_service::behavior::block_until_cancelled);
  client_grpc_fixture           fixture(runs);
  fixture.endpoint_.deadline_ = std::chrono::milliseconds(10);

  const auto watched = centurion::cli::watch_run_over_grpc(
      fixture.endpoint_, {.run_id_ = "run-1", .after_sequence_ = 17U, .console_session_id_ = "console-1"},
      [](const centurion::cli::watch_run_line&) -> std::expected<void, centurion::cli::ingress_error> { return {}; }, {});

  REQUIRE_FALSE(watched.has_value());
  CHECK(watched.error().code_ == centurion::cli::ingress_error_code::deadline_exceeded);
  REQUIRE_FALSE(runs.requested_cursors_.empty());
  CHECK(runs.requested_cursors_.size() <= 6U);
  CHECK(std::ranges::all_of(runs.requested_cursors_, [](std::uint64_t cursor) { return cursor == 17U; }));
}

TEST_CASE("gRPC run watch resets its reconnect budget after each durable forward-progress event",
          "[cli][grpc][deadline][cursor][reconnect][no-local-execution]") {
  reconnecting_run_service      runs(reconnecting_run_service::behavior::progress_across_many_reconnects);
  client_grpc_fixture           fixture(runs);
  std::vector<std::uint64_t>    accepted;

  const auto watched = centurion::cli::watch_run_over_grpc(
      fixture.endpoint_, {.run_id_ = "run-1", .after_sequence_ = 5U, .console_session_id_ = "console-1"},
      [&accepted](const centurion::cli::watch_run_line& line) -> std::expected<void, centurion::cli::ingress_error> {
        accepted.push_back(line.sequence_);
        return {};
      },
      {});

  INFO((watched.has_value() ? std::string{} : watched.error().message_));
  REQUIRE(watched.has_value());
  CHECK(runs.requested_cursors_.size() == 8U);
  CHECK(accepted == std::vector<std::uint64_t>{6U, 7U, 8U, 9U, 10U, 11U, 12U, 13U});
}

TEST_CASE("gRPC run watch distinguishes local stop from a server-side cancelled result",
          "[cli][grpc][cancel][no-local-execution]") {
  reconnecting_run_service      runs(reconnecting_run_service::behavior::server_cancelled);
  client_grpc_fixture           fixture(runs);

  const auto watched = centurion::cli::watch_run_over_grpc(
      fixture.endpoint_, {.run_id_ = "run-1", .after_sequence_ = 5U, .console_session_id_ = "console-1"},
      [](const centurion::cli::watch_run_line&) -> std::expected<void, centurion::cli::ingress_error> { return {}; }, {});

  REQUIRE_FALSE(watched.has_value());
  CHECK(watched.error().code_ == centurion::cli::ingress_error_code::cancelled);
}

TEST_CASE("gRPC run watch rejects a non-terminal interaction status in terminal event projection",
          "[cli][grpc][projection][no-local-execution]") {
  reconnecting_run_service      runs(reconnecting_run_service::behavior::invalid_terminal);
  client_grpc_fixture           fixture(runs);

  const auto watched = centurion::cli::watch_run_over_grpc(
      fixture.endpoint_, {.run_id_ = "run-1", .after_sequence_ = 5U, .console_session_id_ = "console-1"},
      [](const centurion::cli::watch_run_line&) -> std::expected<void, centurion::cli::ingress_error> { return {}; }, {});

  REQUIRE_FALSE(watched.has_value());
  CHECK(watched.error().code_ == centurion::cli::ingress_error_code::internal);
  CHECK(watched.error().message_.find("non-terminal interaction status") != std::string::npos);
}

TEST_CASE("gRPC run watch uses the loopback-normalized interaction terminal discriminator",
          "[cli][grpc][projection][no-local-execution]") {
  reconnecting_run_service                      runs(reconnecting_run_service::behavior::expired_terminal);
  client_grpc_fixture                           fixture(runs);
  std::optional<centurion::cli::watch_run_line> projected;

  const auto watched = centurion::cli::watch_run_over_grpc(
      fixture.endpoint_, {.run_id_ = "run-1", .after_sequence_ = 5U, .console_session_id_ = "console-1"},
      [&projected](const centurion::cli::watch_run_line& line) -> std::expected<void, centurion::cli::ingress_error> {
        projected = line;
        return {};
      },
      {});

  REQUIRE(watched.has_value());
  REQUIRE(projected.has_value());
  CHECK(projected->event_type_ == "interaction.expired");
  CHECK(projected->payload_json_.find("interaction_terminal") != std::string::npos);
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

// A root-declared global option may be written on either side of the verb
// (ADR-0029), so a leading flag no longer implies a bare TUI launch. The two
// routes are told apart by their distinct connect diagnostics: the verb route
// names the resolved endpoint, the TUI route does not.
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

TEST_CASE("workspace CLI parsing requires explicit authority, identity, session, and revision", "[cli][workspace]") {
  using centurion::cli::parse_arguments;
  using centurion::cli::subcommand;

  const std::array list_args{std::string_view("workspace"), std::string_view("list")};
  REQUIRE(parse_arguments(list_args).has_value());
  CHECK(parse_arguments(list_args)->command_ == subcommand::workspace_list);

  const std::array select_args{std::string_view("workspace"),  std::string_view("select"),
                               std::string_view("--session"),  std::string_view("019b0000-0000-7000-8000-000000000001"),
                               std::string_view("--id"),       std::string_view("019b0000-0000-7000-8000-000000000002"),
                               std::string_view("--revision"), std::string_view("2")};
  const auto       select = parse_arguments(select_args);
  REQUIRE(select.has_value());
  CHECK(select->command_ == subcommand::workspace_select);
  CHECK(select->workspace_revision_ == 2);

  const std::array implicit_register{std::string_view("workspace"), std::string_view("register"), std::string_view("--path"),
                                     std::string_view(".")};
  CHECK_FALSE(parse_arguments(implicit_register).has_value());

  const std::array installed_register{
      std::string_view("workspace"),     std::string_view("register"),
      std::string_view("--mode"),        std::string_view("installed-stack"),
      std::string_view("--path"),        std::string_view("/tmp/project"),
      std::string_view("--daemon-path"), std::string_view("/workspaces/019b0000-0000-7000-8000-000000000003"),
      std::string_view("--id"),          std::string_view("019b0000-0000-7000-8000-000000000003"),
      std::string_view("--request-id"),  std::string_view("019b0000-0000-7000-8000-000000000004"),
  };
  const auto installed = parse_arguments(installed_register);
  REQUIRE(installed.has_value());
  CHECK(installed->command_ == subcommand::workspace_register);
  CHECK(installed->workspace_id_ == "019b0000-0000-7000-8000-000000000003");
}

TEST_CASE("workspace CLI routes installed mapping mutations to centurion-stack without contacting the daemon",
          "[cli][workspace][authority]") {
  const std::array arguments{std::string_view("workspace"),       std::string_view("register"), std::string_view("--mode"),
                             std::string_view("installed-stack"), std::string_view("--path"),   std::string_view("/tmp/project")};
  std::ostringstream out;
  std::ostringstream err;
  CHECK(centurion::cli::run_arguments(arguments, out, err) == 5);
  CHECK(out.str().empty());
  CHECK(err.str().contains("centurion-stack workspace add"));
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

TEST_CASE("workspace listing follows every authorized page into root CLI and shared controller state",
          "[cli][workspace][pagination][integration]") {
  workspace_pagination_server server;
  const auto                  config = server.config_directory();
  const std::array            arguments{std::string_view("workspace"), std::string_view("list"), std::string_view("--config-dir"),
                                        std::string_view(config.c_str())};
  std::ostringstream          output;
  std::ostringstream          errors;
  REQUIRE(centurion::cli::run_arguments(arguments, output, errors) == 0);
  CHECK(errors.str().empty());

  const auto first_id = std::string("019b0000-0000-7000-8000-000000000000");
  const auto last_id  = std::string("019b0000-0000-7000-8000-000000000068");
  REQUIRE(output.str().contains(first_id));
  REQUIRE(output.str().contains(last_id));
  CHECK(output.str().find(first_id) < output.str().find(last_id));
  std::size_t rendered_count{};
  for (std::size_t offset = 0; (offset = output.str().find("workspace_id: ", offset)) != std::string::npos;
       offset += std::string_view("workspace_id: ").size()) {
    ++rendered_count;
  }
  CHECK(rendered_count == 105);

  centurion::cli::console_controller controller(config);
  REQUIRE(controller.connect().has_value());
  auto listed = controller.list_workspaces();
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 105);
  REQUIRE(controller.state().workspaces_.size() == 105);
  CHECK(listed->front().id_ == first_id);
  CHECK(listed->back().id_ == last_id);
  CHECK(controller.state().workspaces_.front().id_ == first_id);
  CHECK(controller.state().workspaces_.back().id_ == last_id);
  CHECK(server.page_tokens() == std::vector<std::string>{"", "page-2", "", "page-2"});
}

TEST_CASE("workspace listing rejects a repeated non-advancing page token without partial output",
          "[cli][workspace][pagination][error]") {
  workspace_pagination_server server(true);
  const auto                  config = server.config_directory();
  const std::array            arguments{std::string_view("workspace"), std::string_view("list"), std::string_view("--config-dir"),
                                        std::string_view(config.c_str())};
  std::ostringstream          output;
  std::ostringstream          errors;
  CHECK(centurion::cli::run_arguments(arguments, output, errors) == 1);
  CHECK(output.str().empty());
  CHECK(errors.str() == "daemon repeated a workspace-list page token\n");
  CHECK(server.page_tokens() == std::vector<std::string>{"", "page-2"});
}

TEST_CASE("workspace capability projection is read from the daemon and never synthesized locally",
          "[cli][workspace][capability][fail-closed]") {
  constexpr std::string_view registry  = "centurion.workspace.registry";
  constexpr std::string_view selection = "centurion.workspace.selection";

  SECTION("an omitted key projects as version zero rather than as an assumed capability") {
    capability_projection_server server({.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {}});
    const auto                   endpoint = centurion::cli::resolve_tcp_endpoint(server.config_directory());
    REQUIRE(endpoint.has_value());
    const auto projected = centurion::cli::workspace_capabilities_over_tcp(*endpoint);
    REQUIRE(projected.has_value());
    CHECK(projected->serving_);
    CHECK(projected->registry_version_ == 0U);
    CHECK(projected->selection_version_ == 0U);
  }

  SECTION("a key present at zero projects as zero rather than as present-and-therefore-available") {
    capability_projection_server server({.status_       = ::centurion::v1::HEALTH_STATUS_SERVING,
                                         .capabilities_ = {{std::string(registry), 0U}, {std::string(selection), 0U}}});
    const auto                   endpoint = centurion::cli::resolve_tcp_endpoint(server.config_directory());
    REQUIRE(endpoint.has_value());
    const auto projected = centurion::cli::workspace_capabilities_over_tcp(*endpoint);
    REQUIRE(projected.has_value());
    CHECK(projected->serving_);
    CHECK(projected->registry_version_ == 0U);
    CHECK(projected->selection_version_ == 0U);
  }

  SECTION("an advertised key projects its exact daemon version") {
    capability_projection_server server({.status_       = ::centurion::v1::HEALTH_STATUS_SERVING,
                                         .capabilities_ = {{std::string(registry), 1U}, {std::string(selection), 1U}}});
    const auto                   endpoint = centurion::cli::resolve_tcp_endpoint(server.config_directory());
    REQUIRE(endpoint.has_value());
    const auto projected = centurion::cli::workspace_capabilities_over_tcp(*endpoint);
    REQUIRE(projected.has_value());
    CHECK(projected->serving_);
    CHECK(projected->registry_version_ == 1U);
    CHECK(projected->selection_version_ == 1U);
  }
}

TEST_CASE("root CLI workspace commands refuse before the wire unless the daemon advertises the capability",
          "[cli][workspace][capability][fail-closed]") {
  const std::string registry  = "centurion.workspace.registry";
  const std::string selection = "centurion.workspace.selection";

  const auto list_exit = [](const std::filesystem::path& config, std::string& errors) {
    const std::array   arguments{std::string_view("workspace"), std::string_view("list"), std::string_view("--config-dir"),
                                 std::string_view(config.c_str())};
    std::ostringstream out;
    std::ostringstream err;
    const auto         code = centurion::cli::run_arguments(arguments, out, err);
    errors                  = err.str();
    return code;
  };
  const auto select_exit = [](const std::filesystem::path& config, std::string& errors) {
    const std::array   arguments{std::string_view("workspace"),    std::string_view("select"),
                                 std::string_view("--session"),    std::string_view("019b0000-0000-7000-8000-0000000000f0"),
                                 std::string_view("--id"),         std::string_view("019b0000-0000-7000-8000-000000000001"),
                                 std::string_view("--revision"),   std::string_view("1"),
                                 std::string_view("--config-dir"), std::string_view(config.c_str())};
    std::ostringstream out;
    std::ostringstream err;
    const auto         code = centurion::cli::run_arguments(arguments, out, err);
    errors                  = err.str();
    return code;
  };

  SECTION("both keys omitted") {
    capability_projection_server server({.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {}});
    std::string                  errors;
    CHECK(list_exit(server.config_directory(), errors) == 1);
    CHECK(errors == "daemon workspace capability is unavailable or degraded\n");
    CHECK(select_exit(server.config_directory(), errors) == 1);
    CHECK(errors == "daemon workspace capability is unavailable or degraded\n");
    CHECK(server.health_checks() == 2);
    CHECK(server.workspace_calls() == 0);
  }

  SECTION("both keys present at zero") {
    capability_projection_server server(
        {.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {{registry, 0U}, {selection, 0U}}});
    std::string errors;
    CHECK(list_exit(server.config_directory(), errors) == 1);
    CHECK(errors == "daemon workspace capability is unavailable or degraded\n");
    CHECK(select_exit(server.config_directory(), errors) == 1);
    CHECK(errors == "daemon workspace capability is unavailable or degraded\n");
    CHECK(server.workspace_calls() == 0);
  }

  SECTION("each axis is gated independently rather than by the other axis") {
    capability_projection_server registry_only(
        {.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {{registry, 1U}, {selection, 0U}}});
    std::string errors;
    CHECK(list_exit(registry_only.config_directory(), errors) == 0);
    CHECK(errors.empty());
    CHECK(select_exit(registry_only.config_directory(), errors) == 1);
    CHECK(errors == "daemon workspace capability is unavailable or degraded\n");
    CHECK(registry_only.workspace_calls() == 1);
  }

  SECTION("a not-serving daemon is refused even when both keys are advertised at version one") {
    capability_projection_server degraded(
        {.status_ = ::centurion::v1::HEALTH_STATUS_NOT_SERVING, .capabilities_ = {{registry, 1U}, {selection, 1U}}});
    std::string errors;
    CHECK(list_exit(degraded.config_directory(), errors) == 1);
    CHECK(errors == "daemon workspace capability is unavailable or degraded\n");
    CHECK(degraded.workspace_calls() == 0);
  }

  SECTION("advertised capabilities admit the command") {
    capability_projection_server advertised(
        {.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {{registry, 1U}, {selection, 1U}}});
    std::string errors;
    CHECK(list_exit(advertised.config_directory(), errors) == 0);
    CHECK(errors.empty());
    CHECK(select_exit(advertised.config_directory(), errors) == 0);
    CHECK(errors.empty());
    CHECK(advertised.workspace_calls() == 2);
  }
}

TEST_CASE("console controller workspace operations refuse an omitted or zeroed capability",
          "[cli][console][workspace][capability][fail-closed]") {
  const std::string registry  = "centurion.workspace.registry";
  const std::string selection = "centurion.workspace.selection";

  SECTION("omitted registry key") {
    capability_projection_server       server({.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {}});
    centurion::cli::console_controller controller(server.config_directory());
    REQUIRE(controller.connect().has_value());
    const auto listed = controller.list_workspaces();
    REQUIRE_FALSE(listed.has_value());
    CHECK(listed.error().code_ == centurion::cli::ingress_error_code::unavailable);
    CHECK(listed.error().message_ == "daemon workspace registry capability is unavailable or degraded");
    CHECK(server.workspace_calls() == 0);
    CHECK(controller.state().workspaces_.empty());
  }

  SECTION("registry key present at zero") {
    capability_projection_server server(
        {.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {{registry, 0U}, {selection, 1U}}});
    centurion::cli::console_controller controller(server.config_directory());
    REQUIRE(controller.connect().has_value());
    const auto listed = controller.list_workspaces();
    REQUIRE_FALSE(listed.has_value());
    CHECK(listed.error().code_ == centurion::cli::ingress_error_code::unavailable);
    CHECK(server.workspace_calls() == 0);
  }

  SECTION("advertised registry key admits the projection") {
    capability_projection_server server(
        {.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {{registry, 1U}, {selection, 1U}}});
    centurion::cli::console_controller controller(server.config_directory());
    REQUIRE(controller.connect().has_value());
    const auto listed = controller.list_workspaces();
    REQUIRE(listed.has_value());
    CHECK(listed->empty());
    CHECK(server.workspace_calls() == 1);
  }
}

TEST_CASE("a daemon command catalog that omits availability advertises nothing the client may execute",
          "[cli][console][catalog][capability][fail-closed]") {
  capability_projection_server       server({.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {}});
  centurion::cli::console_controller controller(server.config_directory());
  REQUIRE(controller.connect().has_value());
  REQUIRE(controller.state().commands_.size() == 1);
  const auto& command = controller.state().commands_.front();
  CHECK(command.key_ == "run.pause");
  CHECK_FALSE(command.available_);
  CHECK_FALSE(command.required_capability_.has_value());

  std::ostringstream                 repl;
  centurion::cli::console_entry_view help;
  help.kind_                  = "CONSOLE_ENTRY_KIND_COMMAND_RESULT";
  help.status_                = "ok";
  help.shows_command_catalog_ = true;
  centurion::cli::render_repl_entry(repl, help, controller.state().commands_);
  CHECK(repl.str().contains("[unavailable]"));
  CHECK(centurion::cli::render_tui_entry_text(help, controller.state().commands_).contains("[unavailable]"));

  centurion::cli::tui_state state;
  state.daemon_.console_              = controller.state();
  state.daemon_.console_.linked_runs_ = {{.run_id_ = "run-a", .relationship_ = "workflow"}};
  auto       focus                    = centurion::cli::tui_focus::runs;
  const auto reduced =
      centurion::cli::reduce_tui_input(state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::run_pause));
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::none);
  REQUIRE(reduced.state_.presentation_.transient_error_.has_value());
  CHECK(reduced.state_.presentation_.transient_error_->contains("unavailable"));
}

TEST_CASE("a failed reconnect retains no command advertised by the previously connected daemon",
          "[cli][console][catalog][capability][reconnect][fail-closed]") {
  capability_projection_server       server({.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {}});
  centurion::cli::console_controller controller(server.config_directory());
  REQUIRE(controller.connect().has_value());
  REQUIRE(controller.state().commands_.size() == 1);
  CHECK(controller.state().command_catalog_version_ == 1U);

  server.stop_serving_catalog();
  CHECK_FALSE(controller.connect().has_value());
  CHECK(controller.state().commands_.empty());
  CHECK(controller.state().command_catalog_version_ == 0U);
}

// The case above drives the *last* of connect()'s failure paths — the catalog
// RPC. That alone cannot distinguish the fix that ships (clearing the catalog at
// the top of connect(), before the first fallible step) from a clearing placed
// just around the catalog call, which would leave the previous daemon's commands
// advertised whenever an earlier step fails. This case drives the earliest
// reachable failure path instead: a client profile that selects a non-loopback
// transport is rejected before endpoint resolution and before any socket is
// opened, so it passes only if the clear really does precede every fallible
// step.
TEST_CASE("a reconnect that fails before the daemon is contacted retains no previously advertised command",
          "[cli][console][catalog][capability][reconnect][fail-closed]") {
  capability_projection_server       server({.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {}});
  centurion::cli::console_controller controller(server.config_directory());
  REQUIRE(controller.connect().has_value());
  REQUIRE(controller.state().commands_.size() == 1);
  CHECK(controller.state().command_catalog_version_ == 1U);

  // The server keeps serving; only the client's selected transport changes, so a
  // reachable daemon cannot mask the assertion.
  {
    std::ofstream profile(server.config_directory() / "client.json", std::ios::binary | std::ios::trunc);
    profile << R"json({"schema_version":1,"transport":"unix","target":"unix:/definitely/not/a/daemon.sock"})json";
  }

  const auto reconnected = controller.connect();
  REQUIRE_FALSE(reconnected.has_value());
  CHECK(reconnected.error().code_ == centurion::cli::ingress_error_code::failed_precondition);
  CHECK(controller.state().commands_.empty());
  CHECK(controller.state().command_catalog_version_ == 0U);
  // failed_precondition is the transport check's own code, which is what pins
  // the failure to that early path rather than to a later one: endpoint
  // resolution reports invalid_argument and the catalog RPC reports unavailable.
  CHECK(controller.state().last_error_.has_value());
}

// The two cases above cover the *display* half of the failed-reconnect invariant:
// a failed connect() advertises no command belonging to the previous daemon. This
// is the execution half, and it is the consequential one. `require_endpoint`
// returns a retained `_endpoint` without reconnecting, so an endpoint surviving a
// failed reconnect does not merely describe the previous daemon — it keeps sending
// RPCs to it. Only the catalog-RPC path used to reset it, which left the four
// earlier failure paths pointed at a daemon this controller is no longer connected
// to.
TEST_CASE("a reconnect that fails before the daemon is contacted retains no previously resolved endpoint",
          "[cli][console][workspace][reconnect][fail-closed]") {
  const std::string            registry  = "centurion.workspace.registry";
  const std::string            selection = "centurion.workspace.selection";
  capability_projection_server server(
      {.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {{registry, 1U}, {selection, 1U}}});
  centurion::cli::console_controller controller(server.config_directory());
  REQUIRE(controller.connect().has_value());
  // The endpoint is live and reaches the wire, so a later refusal cannot be an
  // artefact of the controller never having had a usable endpoint.
  REQUIRE(controller.list_workspaces().has_value());
  REQUIRE(server.workspace_calls() == 1);

  // Same early failure path as the case above: the transport check rejects this
  // profile before endpoint resolution and before any socket is opened.
  {
    std::ofstream profile(server.config_directory() / "client.json", std::ios::binary | std::ios::trunc);
    profile << R"json({"schema_version":1,"transport":"unix","target":"unix:/definitely/not/a/daemon.sock"})json";
  }
  REQUIRE_FALSE(controller.connect().has_value());

  // The fake daemon is still listening and still advertising both keys, so a
  // retained endpoint would carry this call through to the wire and raise the
  // workspace count. `require_endpoint` must instead find no endpoint held,
  // attempt a reconnect, and surface that reconnect's failure.
  const auto listed = controller.list_workspaces();
  REQUIRE_FALSE(listed.has_value());
  CHECK(listed.error().code_ == centurion::cli::ingress_error_code::failed_precondition);
  CHECK(server.workspace_calls() == 1);
}

// Task 5773's title is "render only advertised capabilities". The `/workspace`
// entries are client-owned rather than catalog commands, so no daemon-computed
// `available_` flag reaches them and they were printed unconditionally: a user on
// a daemon that omits `centurion.workspace.registry` was told the affordance
// existed and learned otherwise only on refusal. Execution was already gated, so
// this narrows what is *shown* and never widens what is admitted — the rendered
// availability is computed from the same predicate `list_workspaces` and
// `select_workspace` refuse on.
TEST_CASE("the REPL renders the workspace controls only as far as the connected daemon advertises them",
          "[cli][repl][console][workspace][capability][fail-closed]") {
  const std::string registry  = "centurion.workspace.registry";
  const std::string selection = "centurion.workspace.selection";

  constexpr std::string_view list_offered   = "  /workspace list — list safe daemon workspace projections\n";
  constexpr std::string_view list_withheld  = "  /workspace list — list safe daemon workspace projections [unavailable: "
                                              "requires centurion.workspace.registry]\n";
  constexpr std::string_view select_offered = "  /workspace select <id> <revision> — explicitly select a daemon workspace "
                                              "for this session\n";
  constexpr std::string_view select_withheld =
      "  /workspace select <id> <revision> — explicitly select a daemon workspace for this session [unavailable: requires "
      "centurion.workspace.selection]\n";

  const auto rendered_help = [](capability_projection_server& server) {
    centurion::cli::console_controller controller(server.config_directory());
    REQUIRE(controller.connect().has_value());
    centurion::cli::console_entry_view help;
    help.kind_                  = "CONSOLE_ENTRY_KIND_COMMAND_RESULT";
    help.status_                = "ok";
    help.shows_command_catalog_ = true;
    std::ostringstream out;
    centurion::cli::render_repl_entry(out, help, controller.state().commands_, controller.workspace_controls());
    return out.str();
  };

  SECTION("an unadvertised axis is rendered unavailable rather than hidden") {
    capability_projection_server server({.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {}});
    const auto                   help = rendered_help(server);
    // Listed, in the same `[unavailable: requires X]` idiom the catalog uses, so
    // the help text stays a complete inventory of the client's controls.
    CHECK(help.contains(list_withheld));
    CHECK(help.contains(select_withheld));
    CHECK_FALSE(help.contains(list_offered));
    CHECK_FALSE(help.contains(select_offered));
  }

  SECTION("a key present at zero is withheld exactly as an omitted key is") {
    capability_projection_server server(
        {.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {{registry, 0U}, {selection, 0U}}});
    const auto help = rendered_help(server);
    CHECK(help.contains(list_withheld));
    CHECK(help.contains(select_withheld));
  }

  SECTION("each axis is rendered independently of the other") {
    capability_projection_server server(
        {.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {{registry, 1U}, {selection, 0U}}});
    const auto help = rendered_help(server);
    CHECK(help.contains(list_offered));
    CHECK(help.contains(select_withheld));
  }

  SECTION("a not-serving daemon withholds both axes even at version one") {
    capability_projection_server server(
        {.status_ = ::centurion::v1::HEALTH_STATUS_NOT_SERVING, .capabilities_ = {{registry, 1U}, {selection, 1U}}});
    const auto help = rendered_help(server);
    CHECK(help.contains(list_withheld));
    CHECK(help.contains(select_withheld));
  }

  SECTION("advertised capabilities are offered without qualification") {
    capability_projection_server server(
        {.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {{registry, 1U}, {selection, 1U}}});
    const auto help = rendered_help(server);
    CHECK(help.contains(list_offered));
    CHECK(help.contains(select_offered));
  }

  SECTION("a renderer given no negotiated projection offers nothing") {
    // The default argument is the fail-closed one: a caller that negotiated
    // nothing must not render the affordance as offered.
    centurion::cli::console_entry_view help;
    help.kind_                  = "CONSOLE_ENTRY_KIND_COMMAND_RESULT";
    help.status_                = "ok";
    help.shows_command_catalog_ = true;
    std::ostringstream out;
    centurion::cli::render_repl_entry(out, help);
    CHECK(out.str().contains(list_withheld));
    CHECK(out.str().contains(select_withheld));
  }
}

// The completion half of the same narrowing (task 5911). e704ddb3 gated the REPL
// catalog, which lists an unadvertised control and marks it `[unavailable: ...]`
// so the help text stays a complete inventory. A completion candidate has no such
// idiom — offering a string the operator can only tab into and be refused for is
// not an inventory, it is a false affordance — so here the narrowing is to
// withhold the candidate outright. Both axes are gated independently, from the
// projection the controller already holds, with no extra round trip.
TEST_CASE("the workspace tab-completions are offered only as far as the connected daemon advertises them",
          "[cli][console-controller][console][workspace][capability][completion][fail-closed]") {
  const std::string registry  = "centurion.workspace.registry";
  const std::string selection = "centurion.workspace.selection";

  const std::string list_usage   = "/workspace list";
  const std::string select_usage = "/workspace select <id> <revision>";

  const auto completions = [](capability_projection_server& server, std::string_view input) {
    centurion::cli::console_controller controller(server.config_directory());
    REQUIRE(controller.connect().has_value());
    return controller.completions(input);
  };

  SECTION("an unadvertised axis is withheld rather than offered") {
    capability_projection_server server({.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {}});
    const auto                   offered = completions(server, "/workspace");
    CHECK(std::ranges::find(offered, list_usage) == offered.end());
    CHECK(std::ranges::find(offered, select_usage) == offered.end());
  }

  SECTION("a key present at zero is withheld exactly as an omitted key is") {
    capability_projection_server server(
        {.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {{registry, 0U}, {selection, 0U}}});
    const auto offered = completions(server, "/workspace");
    CHECK(std::ranges::find(offered, list_usage) == offered.end());
    CHECK(std::ranges::find(offered, select_usage) == offered.end());
  }

  SECTION("each axis is completed independently of the other") {
    capability_projection_server server(
        {.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {{registry, 1U}, {selection, 0U}}});
    const auto offered = completions(server, "/workspace");
    CHECK(std::ranges::find(offered, list_usage) != offered.end());
    CHECK(std::ranges::find(offered, select_usage) == offered.end());
  }

  SECTION("a not-serving daemon withholds both axes even at version one") {
    capability_projection_server server(
        {.status_ = ::centurion::v1::HEALTH_STATUS_NOT_SERVING, .capabilities_ = {{registry, 1U}, {selection, 1U}}});
    const auto offered = completions(server, "/workspace");
    CHECK(std::ranges::find(offered, list_usage) == offered.end());
    CHECK(std::ranges::find(offered, select_usage) == offered.end());
  }

  SECTION("advertised capabilities are completed") {
    capability_projection_server server(
        {.status_ = ::centurion::v1::HEALTH_STATUS_SERVING, .capabilities_ = {{registry, 1U}, {selection, 1U}}});
    const auto offered = completions(server, "/workspace");
    CHECK(std::ranges::find(offered, list_usage) != offered.end());
    CHECK(std::ranges::find(offered, select_usage) != offered.end());
  }

  SECTION("the free function given no negotiated projection completes nothing") {
    // The default argument is the fail-closed one, matching the value-initialised
    // `console_workspace_controls_view` the console controller starts every connection at. The TUI does not rely on
    // this default — it passes an explicitly ungated view — so this pins the REPL's fail-closed floor only.
    CHECK(centurion::cli::workspace_control_completions("/workspace").empty());
    CHECK(centurion::cli::workspace_control_completions("").empty());
  }
}

TEST_CASE("CLI exit-code mapping is exhaustive", "[cli][exit-code][unit]") {
  using centurion::cli::exit_code_for;
  using centurion::cli::ingress_error_code;
  CHECK(exit_code_for(ingress_error_code::invalid_argument) == 2);
  CHECK(exit_code_for(ingress_error_code::not_found) == 3);
  CHECK(exit_code_for(ingress_error_code::conflict) == 4);
  CHECK(exit_code_for(ingress_error_code::failed_precondition) == 5);
  CHECK(exit_code_for(ingress_error_code::resource_exhausted) == 5);
  CHECK(exit_code_for(ingress_error_code::unavailable) == 1);
  CHECK(exit_code_for(ingress_error_code::cancelled) == 1);
  CHECK(exit_code_for(ingress_error_code::internal) == 1);
}

TEST_CASE("CLI accepts only daemon protocol transport options", "[cli][dispatch][protocol-only]") {
  std::string out;
  std::string err;
  CHECK(run_cli({"run", "start", "--database", "legacy.db"}, out, err) == 2);
  CHECK(out.empty());
  CHECK(err.find("unknown option") != std::string::npos);
  CHECK(err.find("--database") != std::string::npos);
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

TEST_CASE("CLI compatibility diagnostics preserve their pre-REPL bytes and exit status", "[cli][compatibility][golden]") {
  for (const auto& invocation : std::vector<std::vector<std::string_view>>{{}, {"unknown"}, {"run"}}) {
    std::string out;
    std::string err;
    CHECK(run_cli(invocation, out, err) == 2);
    CHECK(out.empty());
    CHECK(err == "usage: centurion run <start|show|watch> [--config-dir <path>] [flags]\n");
  }

  std::string out;
  std::string err;
  CHECK(run_cli({"run", "start", "--input"}, out, err) == 2);
  CHECK(out.empty());
  CHECK(err == "option '--input' expects a value\n");
}

TEST_CASE("CLI installer probes preserve stable interactive usage diagnostics", "[cli][compatibility][installer]") {
  for (const auto& [verb, expected] : std::array{
           std::pair{std::string_view("repl"),
                     std::string_view("usage: centurion repl [--config-dir <path>] [--session <id>]\n")},
           std::pair{std::string_view("tui"), std::string_view("usage: centurion tui [--config-dir <path>] [--session <id>]\n")},
       }) {
    std::string out;
    std::string err;
    CHECK(run_cli({verb, "--centurion-install-probe"}, out, err) == 2);
    CHECK(out.empty());
    CHECK(err == expected);
  }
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

TEST_CASE("CLI watch bridge maps terminal interaction statuses exactly", "[cli][run-watch][interaction][bridge]") {
  for (const auto [status, expected] :
       {std::pair{::centurion::v1::INTERACTION_STATUS_EXPIRED, std::string_view{"interaction.expired"}},
        std::pair{::centurion::v1::INTERACTION_STATUS_CANCELLED, std::string_view{"interaction.cancelled"}}}) {
    linked_run_projection_server server(status);
    auto                         endpoint = centurion::cli::resolve_tcp_endpoint(server.config_directory());
    REQUIRE(endpoint.has_value());
    std::vector<centurion::cli::watch_run_line> events;
    auto                                        watched = centurion::cli::watch_run_over_tcp(
        *endpoint, {.run_id_ = std::string(server.linked_run_id()), .after_sequence_ = 0, .console_session_id_ = std::nullopt},
        [&events](const centurion::cli::watch_run_line& event) -> std::expected<void, centurion::cli::ingress_error> {
          events.push_back(event);
          return {};
        },
        {});
    REQUIRE(watched.has_value());
    REQUIRE(events.size() == 1U);
    CHECK(events.front().event_type_ == expected);
  }
}

TEST_CASE("CLI watch bridge rejects non-terminal statuses in terminal interaction payloads",
          "[cli][run-watch][interaction][bridge][error]") {
  for (const auto status : {::centurion::v1::INTERACTION_STATUS_UNSPECIFIED, ::centurion::v1::INTERACTION_STATUS_PENDING,
                            ::centurion::v1::INTERACTION_STATUS_ANSWERED}) {
    linked_run_projection_server server(status);
    auto                         endpoint = centurion::cli::resolve_tcp_endpoint(server.config_directory());
    REQUIRE(endpoint.has_value());
    std::size_t delivered{};
    auto        rejected = centurion::cli::watch_run_over_tcp(
        *endpoint, {.run_id_ = std::string(server.linked_run_id()), .after_sequence_ = 0, .console_session_id_ = std::nullopt},
        [&delivered](const centurion::cli::watch_run_line&) -> std::expected<void, centurion::cli::ingress_error> {
          ++delivered;
          return {};
        },
        {});
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code_ == centurion::cli::ingress_error_code::internal);
    CHECK(rejected.error().message_ == "daemon returned a non-terminal interaction status in a terminal event");
    CHECK(delivered == 0U);
  }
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

TEST_CASE("console reconnect delay is deterministic and bounded", "[cli][console-controller][unit]") {
  const centurion::cli::console_reconnect_policy policy{
      .maximum_attempts_ = 5,
      .initial_delay_    = std::chrono::milliseconds(25),
      .maximum_delay_    = std::chrono::milliseconds(100),
  };
  CHECK(centurion::cli::console_reconnect_delay(policy, 0) == std::chrono::milliseconds(25));
  CHECK(centurion::cli::console_reconnect_delay(policy, 1) == std::chrono::milliseconds(50));
  CHECK(centurion::cli::console_reconnect_delay(policy, 2) == std::chrono::milliseconds(100));
  CHECK(centurion::cli::console_reconnect_delay(policy, 20) == std::chrono::milliseconds(100));
  const auto maximum = std::chrono::milliseconds::max();
  CHECK(centurion::cli::console_reconnect_delay(
            {.maximum_attempts_ = 1, .initial_delay_ = maximum / 2 + std::chrono::milliseconds(1), .maximum_delay_ = maximum},
            1) == maximum);
}

TEST_CASE("TUI reducer deterministically separates controller and presentation state", "[cli][tui][state][unit]") {
  centurion::cli::tui_state initial{
      .daemon_       = {},
      .presentation_ = {.transcript_scroll_            = 7,
                        .follow_transcript_            = false,
                        .selected_session_index_       = 0,
                        .selected_run_id_              = "run-1",
                        .selected_interaction_id_      = std::nullopt,
                        .transient_error_              = "earlier",
                        .input_                        = {},
                        .input_cursor_                 = 0,
                        .completions_                  = {},
                        .completion_index_             = 0,
                        .viewport_columns_             = 120,
                        .viewport_rows_                = 40,
                        .theme_id_                     = "darkened",
                        .theme_picker_open_            = false,
                        .theme_picker_index_           = 0,
                        .theme_picker_original_id_     = {},
                        .model_picker_open_            = false,
                        .model_picker_search_          = {},
                        .model_picker_search_cursor_   = 0,
                        .model_picker_provider_filter_ = {},
                        .model_picker_state_filter_    = {},
                        .model_picker_index_           = 0,
                        .model_picker_detail_open_     = false},
  };
  centurion::cli::console_view_state console;
  console.session_id_ = "session-1";
  console.cursor_     = 4;
  console.linked_runs_.push_back({.run_id_ = "run-1", .relationship_ = "child"});
  const centurion::cli::tui_controller_event snapshot = centurion::cli::tui_console_snapshot_event{.state_ = console};

  const auto first  = centurion::cli::reduce_tui_state(initial, snapshot);
  const auto second = centurion::cli::reduce_tui_state(initial, snapshot);

  CHECK(first.daemon_.console_.session_id_ == "session-1");
  CHECK(first.daemon_.console_.cursor_ == 4);
  CHECK(first.presentation_.transcript_scroll_ == 7);
  CHECK_FALSE(first.presentation_.follow_transcript_);
  CHECK(first.presentation_.selected_run_id_ == "run-1");
  CHECK(first.presentation_.transient_error_ == "earlier");
  CHECK(second.daemon_.console_.cursor_ == first.daemon_.console_.cursor_);
  CHECK(second.presentation_.transcript_scroll_ == first.presentation_.transcript_scroll_);
  CHECK(initial.daemon_.console_.session_id_ == std::nullopt);
}

TEST_CASE("TUI reducer retains only current linked-run projections and ignores stale status", "[cli][tui][state][unit]") {
  centurion::cli::console_view_state console;
  console.linked_runs_.push_back({.run_id_ = "run-1", .relationship_ = "child"});
  auto state = centurion::cli::reduce_tui_state(
      {}, centurion::cli::tui_controller_event{centurion::cli::tui_console_snapshot_event{.state_ = console}});
  state.presentation_.selected_run_id_ = "run-1";

  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_controller_event{centurion::cli::tui_run_status_event{
                 .status_ = {.run_id_ = "run-1", .status_ = "RUN_STATUS_RUNNING", .sequence_ = 5}}});
  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_controller_event{centurion::cli::tui_run_status_event{
                 .status_ = {.run_id_ = "run-1", .status_ = "RUN_STATUS_PENDING", .sequence_ = 4}}});
  REQUIRE(state.daemon_.run_statuses_.size() == 1);
  CHECK(state.daemon_.run_statuses_.front().status_ == "RUN_STATUS_RUNNING");
  CHECK(state.daemon_.run_statuses_.front().sequence_ == 5);

  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_controller_event{centurion::cli::tui_run_status_event{
                 .status_ = {.run_id_ = "run-1", .status_ = "RUN_STATUS_FAILED", .sequence_ = 5, .terminal_ = true}}});
  CHECK(state.daemon_.run_statuses_.front().status_ == "RUN_STATUS_RUNNING");

  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_controller_event{centurion::cli::tui_run_status_event{
                 .status_ = {.run_id_ = "unlinked", .status_ = "RUN_STATUS_COMPLETED", .sequence_ = 99}}});
  CHECK(state.daemon_.run_statuses_.size() == 1);

  state =
      centurion::cli::reduce_tui_state(state, centurion::cli::tui_controller_event{centurion::cli::tui_console_snapshot_event{}});
  CHECK(state.daemon_.run_statuses_.empty());
  CHECK_FALSE(state.presentation_.selected_run_id_.has_value());
}

TEST_CASE("TUI controller errors affect only ephemeral presentation state", "[cli][tui][state][unit]") {
  centurion::cli::tui_state state;
  state.daemon_.console_.session_id_ = "session-1";
  state.daemon_.console_.cursor_     = 8;

  const auto reduced = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_controller_event{centurion::cli::tui_controller_error_event{.message_ = "offline"}});

  CHECK(reduced.presentation_.transient_error_ == "offline");
  CHECK(reduced.daemon_.console_.session_id_ == "session-1");
  CHECK(reduced.daemon_.console_.cursor_ == 8);
}

TEST_CASE("TUI model reducer publishes only complete bounded snapshot-consistent catalog pages",
          "[cli][tui][model-picker][state][pagination][unit]") {
  centurion::cli::tui_state state;
  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_model_rehydrated_event{
                 .catalog_   = {.rows_                  = {{.provider_           = "openai",
                                                            .model_              = "old-model",
                                                            .state_              = "unavailable",
                                                            .reason_             = "stale_refresh",
                                                            .selection_eligible_ = true}},
                                .snapshot_key_          = "snapshot-old",
                                .catalog_sequence_      = 4,
                                .availability_evidence_ = "stale"},
                 .selection_ = {.revision_ = 1, .mode_ = "auto", .provider_ = std::nullopt, .model_ = std::nullopt}});

  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_model_operation_started_event{.operation_id_ = 1,
                                                               .kind_ = centurion::cli::tui_model_operation_kind::load_catalog});
  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_model_catalog_page_event{.operation_id_          = 1,
                                                          .page_token_            = {},
                                                          .next_page_token_       = "page-2",
                                                          .rows_                  = {{.provider_           = "openai",
                                                                                      .model_              = "gpt-5.4",
                                                                                      .state_              = "qualified",
                                                                                      .reason_             = "compatibility_contract_passed",
                                                                                      .selection_eligible_ = true}},
                                                          .snapshot_key_          = "snapshot-new",
                                                          .catalog_sequence_      = 5,
                                                          .availability_evidence_ = "current"});
  REQUIRE(state.daemon_.model_picker_.visible_catalog_.rows_.size() == 1U);
  CHECK(state.daemon_.model_picker_.visible_catalog_.rows_.front().model_ == "old-model");

  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_model_catalog_page_event{.operation_id_          = 1,
                                                          .page_token_            = "page-2",
                                                          .next_page_token_       = {},
                                                          .rows_                  = {{.provider_           = "anthropic",
                                                                                      .model_              = "gpt-5.4",
                                                                                      .state_              = "inventory_only",
                                                                                      .reason_             = "compatibility_fixtures_pending",
                                                                                      .selection_eligible_ = false}},
                                                          .snapshot_key_          = "snapshot-new",
                                                          .catalog_sequence_      = 5,
                                                          .availability_evidence_ = "current"});
  const auto& picker = state.daemon_.model_picker_;
  REQUIRE(picker.visible_catalog_.rows_.size() == 2U);
  CHECK(picker.visible_catalog_.rows_[0].provider_ == "openai");
  CHECK(picker.visible_catalog_.rows_[1].provider_ == "anthropic");
  CHECK(picker.visible_catalog_.snapshot_key_ == "snapshot-new");
  CHECK(picker.visible_catalog_.catalog_sequence_ == 5U);
  CHECK(picker.status_ == centurion::cli::tui_model_picker_status::ready);

  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_model_operation_started_event{
                 .operation_id_ = 2, .kind_ = centurion::cli::tui_model_operation_kind::refresh_catalog});
  state =
      centurion::cli::reduce_tui_state(state, centurion::cli::tui_model_catalog_page_event{.operation_id_          = 2,
                                                                                           .page_token_            = {},
                                                                                           .next_page_token_       = "next",
                                                                                           .rows_                  = {},
                                                                                           .snapshot_key_          = "boundary-a",
                                                                                           .catalog_sequence_      = 6,
                                                                                           .availability_evidence_ = "current"});
  state =
      centurion::cli::reduce_tui_state(state, centurion::cli::tui_model_catalog_page_event{.operation_id_          = 2,
                                                                                           .page_token_            = "next",
                                                                                           .next_page_token_       = {},
                                                                                           .rows_                  = {},
                                                                                           .snapshot_key_          = "boundary-b",
                                                                                           .catalog_sequence_      = 6,
                                                                                           .availability_evidence_ = "current"});
  CHECK(state.daemon_.model_picker_.status_ == centurion::cli::tui_model_picker_status::error);
  CHECK(state.daemon_.model_picker_.visible_catalog_.snapshot_key_ == "snapshot-new");
  CHECK(state.daemon_.model_picker_.error_ == "daemon mixed model catalog snapshot boundaries across pages");

  std::vector<centurion::cli::tui_model_catalog_row> oversized_page;
  for (std::size_t index = 0; index <= centurion::cli::maximum_tui_model_catalog_page_size; ++index) {
    oversized_page.push_back({.provider_           = "provider",
                              .model_              = std::format("model-{}", index),
                              .state_              = "inventory_only",
                              .reason_             = "compatibility_fixtures_pending",
                              .selection_eligible_ = false});
  }
  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_model_operation_started_event{.operation_id_ = 3,
                                                               .kind_ = centurion::cli::tui_model_operation_kind::load_catalog});
  state =
      centurion::cli::reduce_tui_state(state, centurion::cli::tui_model_catalog_page_event{.operation_id_    = 3,
                                                                                           .page_token_      = {},
                                                                                           .next_page_token_ = {},
                                                                                           .rows_ = std::move(oversized_page),
                                                                                           .snapshot_key_          = "oversized",
                                                                                           .catalog_sequence_      = 7,
                                                                                           .availability_evidence_ = "current"});
  CHECK(state.daemon_.model_picker_.status_ == centurion::cli::tui_model_picker_status::error);
  CHECK(state.daemon_.model_picker_.error_ == "daemon returned an invalid or unbounded model catalog page");
  CHECK(state.daemon_.model_picker_.visible_catalog_.snapshot_key_ == "snapshot-new");

  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_model_operation_started_event{
                 .operation_id_ = 4, .kind_ = centurion::cli::tui_model_operation_kind::refresh_catalog});
  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_model_operation_error_event{.operation_id_ = 4, .message_ = "refresh_failed"});
  CHECK(state.daemon_.model_picker_.error_ == "refresh_failed");
  CHECK(state.daemon_.model_picker_.visible_catalog_.availability_evidence_ == "current");
}

TEST_CASE("TUI model intents are revision fenced and stale or cancelled completions cannot select",
          "[cli][tui][model-picker][state][selection][stale][unit]") {
  centurion::cli::tui_state state;
  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_model_rehydrated_event{
                 .catalog_   = {.rows_                  = {{.provider_           = "anthropic",
                                                            .model_              = "claude-opus-4-6",
                                                            .state_              = "qualified",
                                                            .reason_             = "compatibility_contract_passed",
                                                            .selection_eligible_ = true}},
                                .snapshot_key_          = "snapshot-7",
                                .catalog_sequence_      = 7,
                                .availability_evidence_ = "current"},
                 .selection_ = {.revision_ = 7, .mode_ = "auto", .provider_ = std::nullopt, .model_ = std::nullopt}});

  auto requested = centurion::cli::request_tui_model_selection(state, 10, "anthropic", "claude-opus-4-6");
  CHECK(requested.intent_.kind_ == centurion::cli::tui_intent_kind::select_model);
  CHECK(requested.intent_.operation_id_ == 10U);
  CHECK(requested.intent_.expected_revision_ == 7U);
  CHECK(requested.intent_.provider_ == "anthropic");
  CHECK(requested.intent_.model_ == "claude-opus-4-6");
  REQUIRE(requested.state_.daemon_.model_picker_.selection_.has_value());
  CHECK(requested.state_.daemon_.model_picker_.selection_->revision_ == 7U);

  state = centurion::cli::reduce_tui_state(
      requested.state_,
      centurion::cli::tui_model_selection_committed_event{
          .operation_id_ = 9, .selection_ = {.revision_ = 8, .mode_ = "pinned", .provider_ = "openai", .model_ = "wrong"}});
  CHECK(state.daemon_.model_picker_.selection_->revision_ == 7U);
  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_model_selection_committed_event{
                 .operation_id_ = 10,
                 .selection_    = {.revision_ = 8, .mode_ = "pinned", .provider_ = "anthropic", .model_ = "claude-opus-4-6"}});
  REQUIRE(state.daemon_.model_picker_.selection_.has_value());
  CHECK(state.daemon_.model_picker_.selection_->revision_ == 8U);
  CHECK(state.daemon_.model_picker_.selection_->provider_ == "anthropic");

  requested = centurion::cli::request_tui_model_selection(state, 11);
  CHECK(requested.intent_.expected_revision_ == 8U);
  CHECK_FALSE(requested.intent_.provider_.has_value());
  state = centurion::cli::reduce_tui_state(requested.state_,
                                           centurion::cli::tui_model_operation_cancelled_event{.operation_id_ = 11});
  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_model_selection_committed_event{
                 .operation_id_ = 11,
                 .selection_    = {.revision_ = 9, .mode_ = "auto", .provider_ = std::nullopt, .model_ = std::nullopt}});
  CHECK(state.daemon_.model_picker_.selection_->revision_ == 8U);
  CHECK(state.daemon_.model_picker_.selection_->mode_ == "pinned");
}

TEST_CASE("TUI model watch and reconnect state rehydrate only from complete daemon projections",
          "[cli][tui][model-picker][state][watch][reconnect][unit]") {
  centurion::cli::tui_state state;
  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_model_rehydrated_event{
                 .catalog_   = {.rows_                  = {},
                                .snapshot_key_          = "empty-catalog",
                                .catalog_sequence_      = 20,
                                .availability_evidence_ = "current"},
                 .selection_ = {.revision_ = 1, .mode_ = "auto", .provider_ = std::nullopt, .model_ = std::nullopt}});
  state = centurion::cli::reduce_tui_state(state, centurion::cli::tui_model_catalog_revision_event{.sequence_ = 21});
  CHECK(state.daemon_.model_picker_.catalog_reload_required_);
  CHECK(state.daemon_.model_picker_.announced_catalog_sequence_ == 21U);

  auto requested = centurion::cli::request_tui_model_catalog(state, 1, true);
  CHECK(requested.intent_.kind_ == centurion::cli::tui_intent_kind::refresh_models);
  CHECK(requested.state_.daemon_.model_picker_.status_ == centurion::cli::tui_model_picker_status::refreshing);
  state = centurion::cli::reduce_tui_state(
      requested.state_, centurion::cli::tui_model_rehydrated_event{
                            .catalog_   = {.rows_                  = {{.provider_           = "openai",
                                                                       .model_              = "gpt-5.4-mini",
                                                                       .state_              = "qualified",
                                                                       .reason_             = "compatibility_contract_passed",
                                                                       .selection_eligible_ = true}},
                                           .snapshot_key_          = "reconnected-catalog",
                                           .catalog_sequence_      = 21,
                                           .availability_evidence_ = "current"},
                            .selection_ = {.revision_ = 1, .mode_ = "auto", .provider_ = std::nullopt, .model_ = std::nullopt}});
  CHECK_FALSE(state.daemon_.model_picker_.catalog_reload_required_);
  CHECK(state.daemon_.model_picker_.active_operation_id_ == 0U);
  REQUIRE(state.daemon_.model_picker_.selection_.has_value());
  CHECK(state.daemon_.model_picker_.selection_->revision_ == 1U);
  CHECK(state.daemon_.model_picker_.selection_->mode_ == "auto");

  state =
      centurion::cli::reduce_tui_state(state, centurion::cli::tui_model_catalog_page_event{.operation_id_    = 1,
                                                                                           .page_token_      = {},
                                                                                           .next_page_token_ = {},
                                                                                           .rows_            = {},
                                                                                           .snapshot_key_    = "stale-completion",
                                                                                           .catalog_sequence_      = 19,
                                                                                           .availability_evidence_ = "stale"});
  CHECK(state.daemon_.model_picker_.visible_catalog_.snapshot_key_ == "reconnected-catalog");
}

TEST_CASE("TUI Ctrl-P model picker searches exact variants and applies only eligible daemon choices",
          "[cli][tui][model-picker][floating][controls][selection][unit]") {
  centurion::cli::tui_state state;
  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_model_rehydrated_event{
                 .catalog_   = {.rows_                  = {{.provider_           = "openai",
                                                            .model_              = "gpt-5.4",
                                                            .state_              = "qualified",
                                                            .reason_             = "compatibility_contract_passed",
                                                            .selection_eligible_ = true},
                                                           {.provider_           = "anthropic",
                                                            .model_              = "gpt-5.4",
                                                            .state_              = "qualified",
                                                            .reason_             = "compatibility_contract_passed",
                                                            .selection_eligible_ = true},
                                                           {.provider_           = "openai",
                                                            .model_              = "gpt-image-2",
                                                            .state_              = "unsupported",
                                                            .reason_             = "image modality is not eligible for chat",
                                                            .selection_eligible_ = false}},
                                .snapshot_key_          = "picker-catalog",
                                .catalog_sequence_      = 8,
                                .availability_evidence_ = "current"},
                 .selection_ = {.revision_ = 4, .mode_ = "auto", .provider_ = std::nullopt, .model_ = std::nullopt}});
  centurion::cli::tui_focus focus = centurion::cli::tui_focus::runs;

  const auto binding = centurion::cli::normalize_tui_terminal_input("\x10");
  REQUIRE(binding.has_value());
  CHECK(binding->key_ == centurion::cli::tui_key::model_picker);
  auto reduced = centurion::cli::reduce_tui_input(state, focus, *binding);
  REQUIRE(reduced.state_.presentation_.model_picker_open_);
  CHECK(focus == centurion::cli::tui_focus::input);
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::load_models);
  CHECK(reduced.intent_.operation_id_ == 1U);

  const auto provider_binding = centurion::cli::normalize_tui_terminal_input("\x16");
  const auto state_binding    = centurion::cli::normalize_tui_terminal_input("\x0e");
  const auto refresh_binding  = centurion::cli::normalize_tui_terminal_input("\x04");
  REQUIRE(provider_binding.has_value());
  REQUIRE(state_binding.has_value());
  REQUIRE(refresh_binding.has_value());
  CHECK(provider_binding->key_ == centurion::cli::tui_key::model_provider_filter);
  CHECK(state_binding->key_ == centurion::cli::tui_key::model_state_filter);
  CHECK(refresh_binding->key_ == centurion::cli::tui_key::model_refresh);

  centurion::cli::tui_state closed;
  closed.presentation_.input_ = "draft";
  auto closed_focus           = centurion::cli::tui_focus::input;
  for (const auto* picker_binding : {&*provider_binding, &*state_binding, &*refresh_binding}) {
    const auto outside_picker = centurion::cli::reduce_tui_input(closed, closed_focus, *picker_binding);
    CHECK_FALSE(outside_picker.state_.presentation_.model_picker_open_);
    CHECK(outside_picker.state_.presentation_.input_ == "draft");
    CHECK(outside_picker.intent_.kind_ == centurion::cli::tui_intent_kind::none);
  }

  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus, *provider_binding);
  CHECK(reduced.state_.presentation_.model_picker_provider_filter_ == "anthropic");
  CHECK(centurion::cli::tui_model_picker_choices(reduced.state_).size() == 2U);
  for (std::size_t index = 0; index < 2U; ++index) {
    reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                               centurion::cli::tui_input_event(centurion::cli::tui_key::model_provider_filter));
  }
  CHECK(reduced.state_.presentation_.model_picker_provider_filter_.empty());
  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus, *state_binding);
  CHECK(reduced.state_.presentation_.model_picker_state_filter_ == "qualified");
  for (std::size_t index = 0; index < 2U; ++index) {
    reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                               centurion::cli::tui_input_event(centurion::cli::tui_key::model_state_filter));
  }
  CHECK(reduced.state_.presentation_.model_picker_state_filter_.empty());

  for (const auto character : std::string("image")) {
    reduced = centurion::cli::reduce_tui_input(
        reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::character, std::string(1U, character)));
  }
  const auto disabled = centurion::cli::tui_model_picker_choices(reduced.state_);
  REQUIRE(disabled.size() == 1U);
  CHECK(disabled.front().provider_ == "openai");
  CHECK_FALSE(disabled.front().selection_eligible_);
  reduced =
      centurion::cli::reduce_tui_input(reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::enter));
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::none);
  CHECK(reduced.state_.presentation_.model_picker_detail_open_);
  REQUIRE(reduced.state_.daemon_.model_picker_.selection_.has_value());
  CHECK(reduced.state_.daemon_.model_picker_.selection_->revision_ == 4U);

  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                             centurion::cli::tui_input_event(centurion::cli::tui_key::model_picker));
  CHECK_FALSE(reduced.state_.presentation_.model_picker_open_);
  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                             centurion::cli::tui_input_event(centurion::cli::tui_key::model_picker));
  for (const auto character : std::string("anthropic/gpt-5.4")) {
    reduced = centurion::cli::reduce_tui_input(
        reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::character, std::string(1U, character)));
  }
  const auto exact = centurion::cli::tui_model_picker_choices(reduced.state_);
  REQUIRE(exact.size() == 1U);
  CHECK(exact.front().provider_ == "anthropic");
  reduced =
      centurion::cli::reduce_tui_input(reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::enter));
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::select_model);
  CHECK(reduced.intent_.expected_revision_ == 4U);
  CHECK(reduced.intent_.provider_ == "anthropic");
  CHECK(reduced.intent_.model_ == "gpt-5.4");
  CHECK(reduced.state_.daemon_.model_picker_.selection_->mode_ == "auto");

  state = centurion::cli::reduce_tui_state(
      reduced.state_, centurion::cli::tui_model_selection_committed_event{
                          .operation_id_ = reduced.intent_.operation_id_,
                          .selection_    = {.revision_ = 5, .mode_ = "pinned", .provider_ = "anthropic", .model_ = "gpt-5.4"}});
  CHECK_FALSE(state.presentation_.model_picker_open_);
  CHECK(state.daemon_.model_picker_.selection_->revision_ == 5U);
}

TEST_CASE("TUI floating model picker renders filters details disabled rows and safe exact Unicode",
          "[cli][tui][model-picker][floating][render][security][unit]") {
  centurion::cli::tui_state state;
  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_model_rehydrated_event{
                 .catalog_   = {.rows_                  = {{.provider_           = "anthropic",
                                                            .model_              = "claude-λ-long-variation",
                                                            .state_              = "qualified",
                                                            .reason_             = "reviewed tool-capable chat route",
                                                            .selection_eligible_ = true},
                                                           {.provider_           = "antigravity",
                                                            .model_              = "gemini-3.1-flash-image\x1b[2J",
                                                            .state_              = "unsupported",
                                                            .reason_             = "image-only\nnot chat",
                                                            .selection_eligible_ = false}},
                                .snapshot_key_          = "render-catalog",
                                .catalog_sequence_      = 9,
                                .availability_evidence_ = "current"},
                 .selection_ = {.revision_ = 1, .mode_ = "auto", .provider_ = std::nullopt, .model_ = std::nullopt}});
  state.presentation_.model_picker_open_        = true;
  state.presentation_.model_picker_index_       = 2U;
  state.presentation_.model_picker_detail_open_ = true;

  const auto frame = centurion::cli::render_tui_frame(state, {.columns_ = 120, .rows_ = 34});
  CHECK(frame.contains("Models"));
  CHECK(frame.contains("Auto"));
  CHECK(frame.contains("anthropic/claude-λ-long-variation"));
  CHECK(frame.contains("antigravity/gemini-3.1-flash-image\\x1b[2J"));
  CHECK(frame.contains("disabled — explanation only"));
  CHECK(frame.contains("image-only\\x0anot"));
  CHECK(frame.contains("chat"));
  CHECK(frame.contains("Ctrl-V provider"));
  CHECK(frame.contains("Ctrl-N state"));
  CHECK(frame.contains("Ctrl-D refresh"));
  CHECK_FALSE(frame.contains("F3 provider"));
  CHECK_FALSE(frame.contains("\x1b[2J"));

  state.presentation_.model_picker_open_ = false;
  const auto ordinary                    = centurion::cli::render_tui_frame(state, {.columns_ = 120, .rows_ = 34});
  CHECK(ordinary.contains("Ctrl-P models"));
}

TEST_CASE("TUI model picker cancel fences refresh and compact resize retains keyboard controls",
          "[cli][tui][model-picker][floating][cancel][resize][unit]") {
  centurion::cli::tui_state state;
  state = centurion::cli::reduce_tui_state(
      state, centurion::cli::tui_model_rehydrated_event{
                 .catalog_   = {.rows_                  = {{.provider_           = "openai",
                                                            .model_              = "gpt-5.4-mini",
                                                            .state_              = "qualified",
                                                            .reason_             = "compatibility_contract_passed",
                                                            .selection_eligible_ = true}},
                                .snapshot_key_          = "stable-catalog",
                                .catalog_sequence_      = 3,
                                .availability_evidence_ = "current"},
                 .selection_ = {.revision_ = 2, .mode_ = "auto", .provider_ = std::nullopt, .model_ = std::nullopt}});
  centurion::cli::tui_focus focus = centurion::cli::tui_focus::input;
  auto                      reduced =
      centurion::cli::reduce_tui_input(state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::model_picker));
  const auto refresh_binding = centurion::cli::normalize_tui_terminal_input("\x04");
  REQUIRE(refresh_binding.has_value());
  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus, *refresh_binding);
  REQUIRE(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::refresh_models);
  const auto refresh_operation = reduced.intent_.operation_id_;
  const auto escape            = centurion::cli::normalize_tui_terminal_input("\x1b");
  REQUIRE(escape.has_value());
  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus, *escape);
  CHECK_FALSE(reduced.state_.presentation_.model_picker_open_);
  CHECK(reduced.state_.daemon_.model_picker_.active_operation_id_ == 0U);
  CHECK(reduced.state_.daemon_.model_picker_.selection_->revision_ == 2U);

  state = centurion::cli::reduce_tui_state(reduced.state_,
                                           centurion::cli::tui_model_catalog_page_event{.operation_id_     = refresh_operation,
                                                                                        .page_token_       = {},
                                                                                        .next_page_token_  = {},
                                                                                        .rows_             = {},
                                                                                        .snapshot_key_     = "late-catalog",
                                                                                        .catalog_sequence_ = 4,
                                                                                        .availability_evidence_ = "current"});
  CHECK(state.daemon_.model_picker_.visible_catalog_.snapshot_key_ == "stable-catalog");

  reduced =
      centurion::cli::reduce_tui_input(state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::model_picker));
  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                             centurion::cli::tui_input_event(centurion::cli::tui_key::resize, {}, 58, 13));
  CHECK(centurion::cli::tui_uses_compact_layout(reduced.state_));
  const auto compact = centurion::cli::render_tui_frame(reduced.state_, {.columns_ = 58, .rows_ = 13});
  CHECK(compact.contains("Enter apply"));
  CHECK(compact.contains("Esc cancel"));
  CHECK(compact.contains("Ctrl-D refresh"));
}

TEST_CASE("TUI chat tab lays out the reference-inspired conversation composer and compact activity context",
          "[cli][tui][layout][tabs][chat][unit]") {
  centurion::cli::tui_state state;
  state.daemon_.console_.connection_                  = centurion::cli::console_connection_state::connected;
  state.daemon_.console_.session_id_                  = "session-019b";
  state.daemon_.console_.session_status_              = "CONSOLE_SESSION_STATUS_OPEN";
  state.daemon_.console_.cursor_                      = 7;
  state.daemon_.console_.session_last_entry_sequence_ = 8;
  state.daemon_.console_.active_turn_status_          = "running";

  centurion::cli::console_entry_view entry;
  entry.id_                        = "entry-019b";
  entry.sequence_                  = 7;
  entry.kind_                      = "CONSOLE_ENTRY_KIND_COMMAND_RESULT";
  entry.text_                      = "Waiting for approval";
  entry.run_id_                    = "run-019b";
  entry.pending_interaction_count_ = 2;
  entry.run_links_.push_back({.run_id_ = "run-019b", .relationship_ = "chat_turn"});
  state.daemon_.console_.transcript_.push_back(entry);
  state.daemon_.console_.linked_runs_.push_back({.run_id_ = "run-019b", .relationship_ = "chat_turn"});
  state.daemon_.run_statuses_.push_back(
      {.run_id_ = "run-019b", .status_ = "RUN_STATUS_WAITING", .sequence_ = 12, .actionable_ = true, .terminal_ = false});
  state.presentation_.input_        = "approve";
  state.presentation_.input_cursor_ = 7;

  const auto frame = centurion::cli::render_tui_frame(state, {.columns_ = 120, .rows_ = 40});

  CHECK(frame.contains("CENTURION"));
  CHECK(frame.contains("Chat"));
  CHECK(frame.contains("Runs"));
  CHECK(frame.contains("Waiting for approval"));
  CHECK(frame.contains("approve"));
  CHECK(frame.contains("session-019b"));
  CHECK(frame.contains("running"));
  CHECK(frame.contains("RUN_STATUS_WAITING"));
  CHECK(frame.contains("run-019b"));
  CHECK(frame.contains("2 pending"));
  CHECK(frame.contains("Enter send"));
}

TEST_CASE("TUI frame renders the authorized session catalog and keyboard selection", "[cli][tui][layout][sessions][unit]") {
  centurion::cli::tui_state state;
  state.daemon_.console_.sessions_ = {
      {.id_ = "session-a", .title_ = "first", .status_ = "OPEN", .last_entry_sequence_ = 2},
      {.id_ = "session-b", .title_ = "second", .status_ = "OPEN", .last_entry_sequence_ = 7},
  };
  state.presentation_.selected_session_index_ = 1;

  const auto frame = centurion::cli::render_tui_frame(state, {.columns_ = 120, .rows_ = 40});
  CHECK(frame.contains("sessions"));
  CHECK(frame.contains("› session-b (second)"));
  CHECK(frame.contains("2 total"));
}

TEST_CASE("TUI tabs switch deterministically and the runs tab separates active work from history",
          "[cli][tui][layout][tabs][runs][controls][unit]") {
  centurion::cli::tui_state state;
  state.daemon_.console_.connection_  = centurion::cli::console_connection_state::connected;
  state.daemon_.console_.linked_runs_ = {{.run_id_ = "run-active", .relationship_ = "workflow"},
                                         {.run_id_ = "run-history", .relationship_ = "chat_turn"}};
  state.daemon_.run_statuses_         = {
      {.run_id_ = "run-active", .status_ = "RUN_STATUS_RUNNING", .sequence_ = 4, .actionable_ = false, .terminal_ = false},
      {.run_id_ = "run-history", .status_ = "RUN_STATUS_COMPLETED", .sequence_ = 9, .actionable_ = false, .terminal_ = true},
  };
  state.presentation_.selected_run_id_ = "run-active";
  centurion::cli::tui_focus focus      = centurion::cli::tui_focus::input;

  const auto reduced =
      centurion::cli::reduce_tui_input(state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::next_tab));
  CHECK(reduced.state_.presentation_.active_tab_ == centurion::cli::tui_tab::runs);
  CHECK(focus == centurion::cli::tui_focus::runs);

  const auto frame = centurion::cli::render_tui_frame(reduced.state_, {.columns_ = 120, .rows_ = 40});
  CHECK(frame.contains("Workflow runs"));
  CHECK(frame.contains("1 active"));
  CHECK(frame.contains("1 historical"));
  CHECK(frame.contains("Running"));
  CHECK(frame.contains("RUN_STATUS_RUNNING"));
  CHECK(frame.contains("run-active"));
  CHECK(frame.contains("History"));
  CHECK(frame.contains("RUN_STATUS_COMPLETED"));
  CHECK(frame.contains("run-history"));

  const auto returned = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                                         centurion::cli::tui_input_event(centurion::cli::tui_key::previous_tab));
  CHECK(returned.state_.presentation_.active_tab_ == centurion::cli::tui_tab::chat);
  CHECK(focus == centurion::cli::tui_focus::input);
}

TEST_CASE("TUI Tab and Shift-Tab traverse the same completion ring in opposite directions",
          "[cli][tui][controls][completion][reverse][unit]") {
  centurion::cli::tui_state state;
  state.presentation_.input_        = "/";
  state.presentation_.input_cursor_ = 1;
  centurion::cli::tui_focus focus   = centurion::cli::tui_focus::input;

  auto reduced =
      centurion::cli::reduce_tui_input(state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::complete_previous));
  REQUIRE(reduced.state_.presentation_.completions_.size() == 4U);
  CHECK(reduced.state_.presentation_.completion_index_ == 3U);

  reduced =
      centurion::cli::reduce_tui_input(reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::complete));
  CHECK(reduced.state_.presentation_.completion_index_ == 0U);
}

TEST_CASE("TUI rendering makes hostile and malformed terminal content inert and bounded",
          "[cli][tui][security][unit][security-gate]") {
  const auto hostile = std::string("title\x1b]52;c;secret\x07\n") + "\xc2\x9b" + "31m" + "\xe2\x80\xae" + "abc" +
                       std::string("\xf0\x28\x8c\x28", 4);
  const auto safe    = centurion::cli::terminal_safe_text(hostile);
  CHECK(safe.contains("\\x1b]52;c;secret\\x07\\x0a"));
  CHECK(safe.contains("\\u{009b}31m"));
  CHECK(safe.contains("\\u{202e}abc"));
  CHECK(safe.contains("\\xf0("));
  CHECK_FALSE(safe.contains('\x1b'));
  CHECK_FALSE(safe.contains('\x07'));

  centurion::cli::tui_state state;
  state.daemon_.console_.session_id_ = hostile;
  state.daemon_.console_.last_error_ = hostile;
  centurion::cli::console_entry_view entry;
  entry.id_   = hostile;
  entry.kind_ = hostile;
  entry.text_ = hostile;
  state.daemon_.console_.transcript_.push_back(std::move(entry));
  const auto frame = centurion::cli::render_tui_frame(state, {.columns_ = 120, .rows_ = 40});
  CHECK_FALSE(frame.contains("\x1b]52;c;secret"));
  CHECK_FALSE(frame.contains('\x07'));
  CHECK(frame.contains("\\u{009b}"));

  const auto oversized = centurion::cli::terminal_safe_text(std::string(20U * 1024U, 'x'));
  CHECK(oversized.size() < 17U * 1024U);
  CHECK(oversized.ends_with("[4096 bytes truncated]"));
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

TEST_CASE("TUI terminal bindings keep completion, pane focus, and catalog query shortcuts reachable",
          "[cli][tui][adapter][bindings]") {
  const auto tab = centurion::cli::normalize_tui_terminal_input("\x09");
  REQUIRE(tab.has_value());
  CHECK(tab->key_ == centurion::cli::tui_key::complete);
  const auto forward = centurion::cli::normalize_tui_terminal_input("\x06");
  REQUIRE(forward.has_value());
  CHECK(forward->key_ == centurion::cli::tui_key::next_focus);
  const auto backward = centurion::cli::normalize_tui_terminal_input("\x02");
  REQUIRE(backward.has_value());
  CHECK(backward->key_ == centurion::cli::tui_key::previous_focus);
  const auto reverse_completion = centurion::cli::normalize_tui_terminal_input("\x1b[Z");
  REQUIRE(reverse_completion.has_value());
  CHECK(reverse_completion->key_ == centurion::cli::tui_key::complete_previous);
  const auto next_tab = centurion::cli::normalize_tui_terminal_input("\x1d");
  REQUIRE(next_tab.has_value());
  CHECK(next_tab->key_ == centurion::cli::tui_key::next_tab);
  const auto previous_tab = centurion::cli::normalize_tui_terminal_input("\x1b");
  REQUIRE(previous_tab.has_value());
  CHECK(previous_tab->key_ == centurion::cli::tui_key::previous_tab);
  const auto themes = centurion::cli::normalize_tui_terminal_input("\x14");
  REQUIRE(themes.has_value());
  CHECK(themes->key_ == centurion::cli::tui_key::theme_picker);
  const auto run_list = centurion::cli::normalize_tui_terminal_input("\x0c");
  REQUIRE(run_list.has_value());
  CHECK(run_list->key_ == centurion::cli::tui_key::run_list);
  const auto run_show = centurion::cli::normalize_tui_terminal_input("\x0f");
  REQUIRE(run_show.has_value());
  CHECK(run_show->key_ == centurion::cli::tui_key::run_show);
  const auto run_follow = centurion::cli::normalize_tui_terminal_input("\x07");
  REQUIRE(run_follow.has_value());
  CHECK(run_follow->key_ == centurion::cli::tui_key::run_follow);
  const auto interaction_list = centurion::cli::normalize_tui_terminal_input("\x15");
  REQUIRE(interaction_list.has_value());
  CHECK(interaction_list->key_ == centurion::cli::tui_key::interaction_list);
}

TEST_CASE("TUI theme catalog ships every supported upstream variation", "[cli][tui][theme][unit]") {
  const auto catalog = centurion::cli::tui_theme_catalog();
  REQUIRE(catalog.size() == 15);
  const std::vector<std::string_view> expected{
      "darkened",       "catppuccin-latte", "catppuccin-frappe", "catppuccin-macchiato", "catppuccin-mocha",
      "kanagawa-wave",  "kanagawa-dragon",  "kanagawa-lotus",    "rose-pine-main",       "rose-pine-moon",
      "rose-pine-dawn", "tokyonight-night", "tokyonight-storm",  "tokyonight-day",       "tokyonight-moon",
  };
  CHECK(std::ranges::equal(catalog | std::views::transform(&centurion::cli::tui_theme::id_), expected));
  CHECK(std::ranges::count(catalog, true, &centurion::cli::tui_theme::light_) == 4);
  CHECK(centurion::cli::resolve_tui_theme("unknown").id_ == "darkened");
}

TEST_CASE("TUI theme picker previews, cancels, and emits persistence only on apply", "[cli][tui][theme][controls][unit]") {
  centurion::cli::tui_state state;
  centurion::cli::tui_focus focus = centurion::cli::tui_focus::runs;
  auto                      reduced =
      centurion::cli::reduce_tui_input(state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::theme_picker));
  REQUIRE(reduced.state_.presentation_.theme_picker_open_);
  CHECK(reduced.state_.presentation_.theme_id_ == "darkened");
  CHECK(focus == centurion::cli::tui_focus::input);

  reduced =
      centurion::cli::reduce_tui_input(reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::down));
  CHECK(reduced.state_.presentation_.theme_id_ == "catppuccin-latte");
  const auto preview = centurion::cli::render_tui_frame(reduced.state_, {.columns_ = 100, .rows_ = 32});
  CHECK(preview.contains("Catppuccin Latte"));
  CHECK(preview.contains("Enter apply"));

  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                             centurion::cli::tui_input_event(centurion::cli::tui_key::previous_tab));
  CHECK_FALSE(reduced.state_.presentation_.theme_picker_open_);
  CHECK(reduced.state_.presentation_.theme_id_ == "darkened");
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::none);

  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                             centurion::cli::tui_input_event(centurion::cli::tui_key::theme_picker));
  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                             centurion::cli::tui_input_event(centurion::cli::tui_key::character, "k"));
  CHECK(reduced.state_.presentation_.theme_id_ == "tokyonight-moon");
  reduced =
      centurion::cli::reduce_tui_input(reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::enter));
  CHECK_FALSE(reduced.state_.presentation_.theme_picker_open_);
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::persist_theme);
  CHECK(reduced.intent_.value_ == "tokyonight-moon");
}

TEST_CASE("TUI theme settings round-trip and malformed values fall back safely", "[cli][tui][theme][persistence][unit]") {
  const auto directory = std::filesystem::temp_directory_path() / std::format("centurion-theme-test-{}", ::getpid());
  std::filesystem::remove_all(directory);
  CHECK(centurion::cli::load_tui_theme_id(directory) == "darkened");
  REQUIRE(centurion::cli::save_tui_theme_id(directory, "rose-pine-dawn").has_value());
  CHECK(centurion::cli::load_tui_theme_id(directory) == "rose-pine-dawn");
  CHECK_FALSE(centurion::cli::save_tui_theme_id(directory, "not-a-theme").has_value());
  {
    std::ofstream output(directory / "tui.json", std::ios::binary | std::ios::trunc);
    output << R"({"theme": 7})";
  }
  CHECK(centurion::cli::load_tui_theme_id(directory) == "darkened");
  std::filesystem::remove_all(directory);
}

TEST_CASE("local detach aliases accept only exact input after outer ASCII whitespace", "[cli][local-control][unit]") {
  for (const auto input : {"/quit", "/exit", ":quit", "  /quit\t", "\r\n/exit\f"})
    CHECK(centurion::cli::is_local_detach_input(input));
  for (const auto input : {"/quit now", "/exit-now", "prefix /quit", "\"/quit\"", "/quit/", ":exit", "/qui"})
    CHECK_FALSE(centurion::cli::is_local_detach_input(input));
  CHECK(centurion::cli::local_control_completions("/q") == std::vector<std::string>{"/quit"});
  CHECK(centurion::cli::local_control_completions(":q") == std::vector<std::string>{":quit"});
}

TEST_CASE("TUI input reducer emits local detach before daemon submission", "[cli][tui][local-control][unit]") {
  centurion::cli::tui_state state;
  state.presentation_.input_        = " \t/exit\r ";
  state.presentation_.input_cursor_ = state.presentation_.input_.size();
  auto       focus                  = centurion::cli::tui_focus::input;
  const auto reduced =
      centurion::cli::reduce_tui_input(state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::enter));
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::local_detach);
  CHECK(reduced.state_.presentation_.input_.empty());

  state.presentation_.input_        = "/quit now";
  state.presentation_.input_cursor_ = state.presentation_.input_.size();
  const auto ordinary =
      centurion::cli::reduce_tui_input(state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::enter));
  CHECK(ordinary.intent_.kind_ == centurion::cli::tui_intent_kind::submit_input);
  CHECK(ordinary.intent_.value_ == "/quit now");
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

TEST_CASE("TUI keyboard reducer navigates every pane and preserves Unicode editor boundaries", "[cli][tui][controls][unit]") {
  centurion::cli::tui_state state;
  state.presentation_.input_        = "a🙂b";
  state.presentation_.input_cursor_ = state.presentation_.input_.size();
  centurion::cli::tui_focus focus   = centurion::cli::tui_focus::input;

  auto reduced = centurion::cli::reduce_tui_input(state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::left));
  CHECK(reduced.state_.presentation_.input_cursor_ == std::string("a🙂").size());
  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                             centurion::cli::tui_input_event(centurion::cli::tui_key::backspace));
  CHECK(reduced.state_.presentation_.input_ == "ab");
  CHECK(reduced.state_.presentation_.input_cursor_ == 1);

  for (int index = 0; index < 5; ++index) {
    reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                               centurion::cli::tui_input_event(centurion::cli::tui_key::next_focus));
  }
  CHECK(focus == centurion::cli::tui_focus::input);
  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                             centurion::cli::tui_input_event(centurion::cli::tui_key::previous_focus));
  CHECK(focus == centurion::cli::tui_focus::interactions);
}

TEST_CASE("TUI editor moves and deletes complete extended grapheme sequences", "[cli][tui][controls][unicode][unit]") {
  for (const auto& cluster : {std::string("e\xcc\x81"), std::string("❤️"), std::string("👍🏽"), std::string("👩‍💻")}) {
    DYNAMIC_SECTION("cluster bytes=" << cluster.size()) {
      centurion::cli::tui_state state;
      state.presentation_.input_        = std::format("A{}B", cluster);
      state.presentation_.input_cursor_ = 1 + cluster.size();
      centurion::cli::tui_focus focus   = centurion::cli::tui_focus::input;

      auto reduced =
          centurion::cli::reduce_tui_input(state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::left));
      CHECK(reduced.state_.presentation_.input_cursor_ == 1);
      reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                                 centurion::cli::tui_input_event(centurion::cli::tui_key::right));
      CHECK(reduced.state_.presentation_.input_cursor_ == 1 + cluster.size());
      reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                                 centurion::cli::tui_input_event(centurion::cli::tui_key::backspace));
      CHECK(reduced.state_.presentation_.input_ == "AB");
      CHECK(reduced.state_.presentation_.input_cursor_ == 1);

      state.presentation_.input_cursor_ = 1;
      reduced = centurion::cli::reduce_tui_input(state, focus,
                                                 centurion::cli::tui_input_event(centurion::cli::tui_key::delete_forward));
      CHECK(reduced.state_.presentation_.input_ == "AB");
      CHECK(reduced.state_.presentation_.input_cursor_ == 1);
    }
  }
}

TEST_CASE("TUI completion session selection and workflow controls emit only controller intents", "[cli][tui][controls][intent]") {
  centurion::cli::tui_state state;
  state.daemon_.console_.commands_ = {
      {.key_                 = "run.list",
       .path_                = {"run", "list"},
       .summary_             = {},
       .usage_               = "/run list [page-token]",
       .mutating_            = false,
       .available_           = true,
       .required_capability_ = std::nullopt,
       .arguments_           = {}},
      {.key_                 = "run.show",
       .path_                = {"run", "show"},
       .summary_             = {},
       .usage_               = "/run show <run-id>",
       .mutating_            = false,
       .available_           = true,
       .required_capability_ = std::nullopt,
       .arguments_           = {}},
      {.key_                 = "run.follow",
       .path_                = {"run", "follow"},
       .summary_             = {},
       .usage_               = "/run follow <run-id> <after-sequence>",
       .mutating_            = false,
       .available_           = true,
       .required_capability_ = std::nullopt,
       .arguments_           = {}},
      {.key_                 = "run.pause",
       .path_                = {"run", "pause"},
       .summary_             = {},
       .usage_               = "/run pause <run-id>",
       .mutating_            = true,
       .available_           = true,
       .required_capability_ = std::nullopt,
       .arguments_           = {}},
      {.key_                 = "run.resume",
       .path_                = {"run", "resume"},
       .summary_             = {},
       .usage_               = "/run resume <run-id>",
       .mutating_            = true,
       .available_           = true,
       .required_capability_ = std::nullopt,
       .arguments_           = {}},
      {.key_                 = "run.cancel",
       .path_                = {"run", "cancel"},
       .summary_             = {},
       .usage_               = "/run cancel <run-id>",
       .mutating_            = true,
       .available_           = true,
       .required_capability_ = std::nullopt,
       .arguments_           = {}},
      {.key_                 = "interaction.answer",
       .path_                = {"interaction", "answer"},
       .summary_             = {},
       .usage_               = "/interaction answer <interaction-id> <answer>",
       .mutating_            = true,
       .available_           = true,
       .required_capability_ = std::nullopt,
       .arguments_           = {}},
      {.key_                 = "interaction.list",
       .path_                = {"interaction", "list"},
       .summary_             = {},
       .usage_               = "/interaction list [status] [page-token]",
       .mutating_            = false,
       .available_           = true,
       .required_capability_ = std::nullopt,
       .arguments_           = {}},
      {.key_                 = "workflow.run",
       .path_                = {"workflow", "run"},
       .summary_             = {},
       .usage_               = "/workflow run <definition-id>",
       .mutating_            = true,
       .available_           = true,
       .required_capability_ = std::nullopt,
       .arguments_           = {}},
  };
  state.daemon_.console_.sessions_ = {{.id_ = "session-a", .title_ = std::nullopt, .status_ = "open", .last_entry_sequence_ = 0},
                                      {.id_ = "session-b", .title_ = std::nullopt, .status_ = "open", .last_entry_sequence_ = 0}};
  state.daemon_.console_.linked_runs_ = {{.run_id_ = "run-a", .relationship_ = "workflow"},
                                         {.run_id_ = "run-b", .relationship_ = "workflow"}};
  centurion::cli::tui_focus focus     = centurion::cli::tui_focus::input;

  state.presentation_.input_        = "/wo";
  state.presentation_.input_cursor_ = 3;
  auto reduced =
      centurion::cli::reduce_tui_input(state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::complete));
  REQUIRE(reduced.state_.presentation_.completions_.size() == 3);
  reduced =
      centurion::cli::reduce_tui_input(reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::enter));
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::none);
  CHECK(reduced.state_.presentation_.input_ == "/workflow run ");

  focus = centurion::cli::tui_focus::sessions;
  reduced =
      centurion::cli::reduce_tui_input(reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::down));
  reduced =
      centurion::cli::reduce_tui_input(reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::enter));
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::select_session);
  CHECK(reduced.intent_.value_ == "session-b");

  focus = centurion::cli::tui_focus::runs;
  reduced =
      centurion::cli::reduce_tui_input(reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::down));
  reduced =
      centurion::cli::reduce_tui_input(reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::enter));
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::submit_input);
  CHECK(reduced.intent_.value_ == "/run show run-b");

  reduced =
      centurion::cli::reduce_tui_input(reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::run_list));
  CHECK(reduced.intent_.value_ == "/run list");
  reduced =
      centurion::cli::reduce_tui_input(reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::run_show));
  CHECK(reduced.intent_.value_ == "/run show run-b");
  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                             centurion::cli::tui_input_event(centurion::cli::tui_key::run_follow));
  CHECK(reduced.intent_.value_ == "/run follow run-b 0");
  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                             centurion::cli::tui_input_event(centurion::cli::tui_key::run_pause));
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::submit_input);
  CHECK(reduced.intent_.value_ == "/run pause run-b");

  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                             centurion::cli::tui_input_event(centurion::cli::tui_key::run_resume));
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::submit_input);
  CHECK(reduced.intent_.value_ == "/run resume run-b");
  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                             centurion::cli::tui_input_event(centurion::cli::tui_key::run_cancel));
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::submit_input);
  CHECK(reduced.intent_.value_ == "/run cancel run-b");

  reduced = centurion::cli::reduce_tui_input(reduced.state_, focus,
                                             centurion::cli::tui_input_event(centurion::cli::tui_key::interaction_list));
  CHECK(reduced.intent_.value_ == "/interaction list");

  reduced = centurion::cli::reduce_tui_input(
      reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::answer_interaction, "interaction-7"));
  CHECK(focus == centurion::cli::tui_focus::input);
  CHECK(reduced.state_.presentation_.input_ == "/interaction answer interaction-7 ");
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::none);
}

TEST_CASE("TUI workspace controls survive snapshots published by a controller that never negotiated",
          "[cli][tui][state][workspace][completion][unit]") {
  // `run_tui` publishes snapshots from more than one controller, and a controller that never read the daemon's health
  // projection carries an unnegotiated, all-false workspace view. Those snapshots arrive on the first follow and again
  // on every console entry, so a wholesale overwrite of `workspace_controls_` would erase a negotiated advertisement
  // in steady state rather than merely after a reconnect. No TUI controller negotiates today — the TUI completions are
  // ungated pending the M2 asynchronous negotiation — so this pins the reducer's merge directly, which is the
  // precondition that work builds on.
  centurion::cli::tui_state state;
  state.daemon_.console_.workspace_controls_ = {.negotiated_ = true, .list_available_ = true, .select_available_ = true};

  centurion::cli::console_view_state follower_projection;
  follower_projection.connection_ = centurion::cli::console_connection_state::connected;
  follower_projection.session_id_ = "session-a";
  REQUIRE_FALSE(follower_projection.workspace_controls_.negotiated_);

  auto reduced =
      centurion::cli::reduce_tui_state(state, centurion::cli::tui_console_snapshot_event{.state_ = follower_projection});
  // The rest of the projection is still a wholesale overwrite.
  CHECK(reduced.daemon_.console_.session_id_ == "session-a");
  CHECK(reduced.daemon_.console_.workspace_controls_.negotiated_);
  CHECK(reduced.daemon_.console_.workspace_controls_.list_available_);
  CHECK(reduced.daemon_.console_.workspace_controls_.select_available_);

  // Repeated republication — one per incoming console entry — must not erode the advertisement either.
  reduced = centurion::cli::reduce_tui_state(reduced, centurion::cli::tui_console_snapshot_event{.state_ = follower_projection});
  CHECK(reduced.daemon_.console_.workspace_controls_.negotiated_);
  CHECK(reduced.daemon_.console_.workspace_controls_.list_available_);
  CHECK(reduced.daemon_.console_.workspace_controls_.select_available_);

  // A controller that did negotiate remains authoritative in both directions, so a daemon that stops advertising an
  // axis still revokes the affordance.
  auto revoking              = follower_projection;
  revoking.workspace_controls_ = {.negotiated_ = true, .list_available_ = false, .select_available_ = false};
  const auto revoked = centurion::cli::reduce_tui_state(reduced, centurion::cli::tui_console_snapshot_event{.state_ = revoking});
  CHECK_FALSE(revoked.daemon_.console_.workspace_controls_.list_available_);
  CHECK_FALSE(revoked.daemon_.console_.workspace_controls_.select_available_);
}

TEST_CASE("TUI catalog shortcuts fail closed when daemon capabilities are absent or degraded",
          "[cli][tui][controls][catalog][degraded]") {
  centurion::cli::tui_state state;
  state.daemon_.console_.linked_runs_ = {{.run_id_ = "run-a", .relationship_ = "workflow"}};
  state.daemon_.console_.commands_    = {
      {.key_                 = "run.pause",
       .path_                = {"run", "pause"},
       .summary_             = {},
       .usage_               = "/run pause <run-id>",
       .mutating_            = true,
       .available_           = false,
       .required_capability_ = "centurion.console.run_control",
       .arguments_           = {}},
  };
  auto focus = centurion::cli::tui_focus::runs;

  auto reduced =
      centurion::cli::reduce_tui_input(state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::run_pause));
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::none);
  REQUIRE(reduced.state_.presentation_.transient_error_.has_value());
  CHECK(reduced.state_.presentation_.transient_error_->contains("centurion.console.run_control"));

  reduced =
      centurion::cli::reduce_tui_input(reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::run_list));
  CHECK(reduced.intent_.kind_ == centurion::cli::tui_intent_kind::none);
  REQUIRE(reduced.state_.presentation_.transient_error_.has_value());
  CHECK(reduced.state_.presentation_.transient_error_->contains("not advertised"));
}

TEST_CASE("REPL and TUI render catalog capability and structured continuation fields safely",
          "[cli][tui][repl][parity][structured]") {
  const std::vector<centurion::cli::console_command_view> commands{
      {.key_                 = "run.cancel",
       .path_                = {"run", "cancel"},
       .summary_             = "Cancel a linked run.",
       .usage_               = "/run cancel <run-id>",
       .mutating_            = true,
       .available_           = false,
       .required_capability_ = "centurion.console.run_control",
       .arguments_           = {}},
  };
  centurion::cli::console_entry_view help;
  help.kind_                  = "CONSOLE_ENTRY_KIND_COMMAND_RESULT";
  help.status_                = "ok";
  help.shows_command_catalog_ = true;

  std::ostringstream repl_help;
  centurion::cli::render_repl_entry(repl_help, help, commands);
  const auto tui_help = centurion::cli::render_tui_entry_text(help, commands);
  for (const auto expected : {std::string_view("/run cancel <run-id>"), std::string_view("Cancel a linked run."),
                              std::string_view("unavailable: requires centurion.console.run_control")}) {
    CHECK(repl_help.str().contains(expected));
    CHECK(tui_help.contains(expected));
  }

  centurion::cli::console_entry_view query;
  query.kind_              = "CONSOLE_ENTRY_KIND_COMMAND_RESULT";
  query.status_            = "ok";
  query.structured_fields_ = {{"runs", R"([{"id":"run-1"}])"}, {"next_page_token", "run1.secret\x1b[2J"}};
  std::ostringstream repl_query;
  centurion::cli::render_repl_entry(repl_query, query, commands);
  const auto tui_query = centurion::cli::render_tui_entry_text(query, commands);
  CHECK(repl_query.str().contains("runs: [{\"id\":\"run-1\"}]"));
  CHECK(tui_query.contains("runs: [{\"id\":\"run-1\"}]"));
  CHECK(repl_query.str().contains("next_page_token: run1.secret\\x1b[2J"));
  CHECK(tui_query.contains("next_page_token: run1.secret\\x1b[2J"));
  CHECK_FALSE(repl_query.str().contains('\x1b'));
  CHECK_FALSE(tui_query.contains('\x1b'));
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

TEST_CASE("REPL model completion drops hostile identities without suppressing safe candidates",
          "[cli][repl][models][completion][security]") {
  submit_disposition_server          server(0);
  centurion::cli::console_controller controller(server.config_directory());
  REQUIRE(controller.connect().has_value());

  for (const auto prefix : {std::string_view("/models explain open"), std::string_view("/models select open")}) {
    const auto candidates = controller.completions(prefix);
    REQUIRE_FALSE(candidates.empty());
    CHECK(candidates == std::vector<std::string>{"openai/gpt-safe"});
    CHECK(std::ranges::all_of(candidates, [](const auto& candidate) {
      return !candidate.contains('\n') && !candidate.contains('\r') && !candidate.contains('\x1b');
    }));

    std::string terminal_lines;
    for (const auto& candidate : candidates) {
      terminal_lines += std::format("  {}\n", candidate);
    }
    CHECK(terminal_lines == "  openai/gpt-safe\n");
    CHECK_FALSE(terminal_lines.contains('\r'));
    CHECK_FALSE(terminal_lines.contains('\x1b'));
  }
}

TEST_CASE("model refresh controller uses authenticated typed transport and returns the committed cursor",
          "[cli][models][picker][refresh][transport]") {
  submit_disposition_server          server(0);
  centurion::cli::console_controller controller(server.config_directory());
  REQUIRE(controller.connect().has_value());
  const auto refreshed = controller.refresh_models();
  REQUIRE(refreshed.has_value());
  CHECK(*refreshed == 42U);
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

TEST_CASE("TUI resize reducer and frame retain essential controls in compact terminals", "[cli][tui][controls][resize]") {
  centurion::cli::tui_state state;
  state.daemon_.console_.connection_ = centurion::cli::console_connection_state::connected;
  state.daemon_.console_.session_id_ = "session-narrow";
  state.daemon_.console_.linked_runs_.push_back({.run_id_ = "run-narrow", .relationship_ = "workflow"});
  state.presentation_.input_      = "answer";
  centurion::cli::tui_focus focus = centurion::cli::tui_focus::input;

  const auto reduced = centurion::cli::reduce_tui_input(
      state, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::resize, {}, 60, 14));
  CHECK(centurion::cli::tui_uses_compact_layout(reduced.state_));
  CHECK(reduced.state_.presentation_.viewport_columns_ == 60);
  CHECK(reduced.state_.presentation_.viewport_rows_ == 14);

  const auto frame = centurion::cli::render_tui_frame(reduced.state_, {.columns_ = 60, .rows_ = 14});
  CHECK(frame.contains("CENTURION"));
  CHECK(frame.contains("Chat"));
  CHECK(frame.contains("Tab complete"));
  CHECK(frame.contains("session-narrow"));
  CHECK(frame.contains("answer"));
  CHECK(frame.contains("Enter send"));

  const auto expanded = centurion::cli::reduce_tui_input(
      reduced.state_, focus, centurion::cli::tui_input_event(centurion::cli::tui_key::resize, {}, 100, 30));
  CHECK_FALSE(centurion::cli::tui_uses_compact_layout(expanded.state_));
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

TEST_CASE("linked-run projection failure reconnects without advancing past an unprojected terminal event",
          "[cli][console-controller][linked-run][projection][fault]") {
  linked_run_projection_server       server;
  centurion::cli::console_controller controller(server.config_directory());
  REQUIRE(controller.connect().has_value());
  REQUIRE(controller.select_session(server.console_session_id()).has_value());
  REQUIRE(controller.state().linked_runs_.size() == 1);

  std::vector<centurion::cli::console_run_status_view> statuses;
  const centurion::cli::console_reconnect_policy       policy{
      .maximum_attempts_ = 2,
      .initial_delay_    = std::chrono::milliseconds(1),
      .maximum_delay_    = std::chrono::milliseconds(2),
  };
  auto followed = controller.follow_linked_run(server.linked_run_id(), policy, {},
                                               [&statuses](const auto& status) { statuses.push_back(status); });

  REQUIRE(followed.has_value());
  REQUIRE(statuses.size() == 2);
  CHECK(statuses[0].status_ == "RUN_STATUS_PENDING");
  CHECK(statuses[0].sequence_ == 0);
  CHECK(statuses[1].status_ == "RUN_STATUS_COMPLETED");
  CHECK(statuses[1].sequence_ == 1);
  CHECK(server.get_run_calls() == 1);
  CHECK(server.watch_cursors() == std::vector<std::uint64_t>{0, 0});
}

TEST_CASE("console submit rejects non-authoritative dispositions without losing its pending identity",
          "[cli][console-controller][submit-protocol][fault]") {
  auto exercise = [](int invalid_disposition, int recovery_disposition) {
    submit_disposition_server          server(invalid_disposition);
    auto                               request_sequence = std::make_shared<std::uint64_t>(1);
    centurion::cli::console_controller controller(server.config_directory(), [request_sequence] {
      return std::format("019b0000-0000-7000-8000-{:012x}", (*request_sequence)++);
    });

    REQUIRE(controller.create_session("protocol validation").has_value());
    const auto session_id = *controller.state().session_id_;
    auto       rejected   = controller.submit("/help");
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code_ == centurion::cli::ingress_error_code::internal);
    CHECK(rejected.error().message_.find("invalid SubmitConsoleInput disposition") != std::string::npos);
    REQUIRE(controller.pending_mutation().has_value());
    const auto pending_request_id = controller.pending_mutation()->request_id_;
    CHECK(controller.pending_mutation()->session_id_ == session_id);
    CHECK(controller.pending_mutation()->input_ == "/help");
    CHECK(controller.state().cursor_ == 0);
    CHECK(controller.state().transcript_.empty());
    CHECK(*request_sequence == 3);

    const auto rejected_ids = server.submit_request_ids();
    REQUIRE(rejected_ids.size() == 6);
    CHECK(std::ranges::all_of(rejected_ids, [&pending_request_id](const auto& id) { return id == pending_request_id; }));

    server.set_disposition(recovery_disposition);
    REQUIRE(controller.submit("/help").has_value());
    CHECK_FALSE(controller.pending_mutation().has_value());
    CHECK(controller.state().cursor_ == 0);
    CHECK(controller.state().transcript_.empty());
    CHECK(*request_sequence == 3);
    const auto recovered_ids = server.submit_request_ids();
    REQUIRE(recovered_ids.size() == 7);
    CHECK(std::ranges::all_of(recovered_ids, [&pending_request_id](const auto& id) { return id == pending_request_id; }));
  };

  SECTION("unspecified") {
    exercise(::centurion::v1::CONSOLE_INPUT_DISPOSITION_UNSPECIFIED, ::centurion::v1::CONSOLE_INPUT_DISPOSITION_NO_OP);
  }
  SECTION("unknown numeric") {
    exercise(77, ::centurion::v1::CONSOLE_INPUT_DISPOSITION_COMMAND);
  }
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

TEST_CASE("explicit console follow reconnects five times from consecutive authorized cursors",
          "[cli][console-controller][run-follow][reconnect][fault]") {
  linked_run_projection_server       server(std::nullopt, true);
  centurion::cli::console_controller controller(server.config_directory());
  REQUIRE(controller.connect().has_value());
  REQUIRE(controller.select_session(server.console_session_id()).has_value());
  REQUIRE(controller.state().linked_runs_.size() == 1U);

  std::vector<centurion::cli::console_run_status_view> observed;
  const auto                                           followed = controller.follow_linked_run(
      server.linked_run_id(), 0,
      {.maximum_attempts_ = 5, .initial_delay_ = std::chrono::milliseconds(1), .maximum_delay_ = std::chrono::milliseconds(1)},
      {}, [&observed](const auto& status) { observed.push_back(status); });

  REQUIRE_FALSE(followed.has_value());
  CHECK(followed.error().code_ == centurion::cli::ingress_error_code::internal);
  REQUIRE(observed.size() == 6U);
  for (std::size_t index = 0; index < observed.size(); ++index)
    CHECK(observed[index].sequence_ == index + 1U);
  CHECK(server.watch_cursors() == std::vector<std::uint64_t>{0, 1, 2, 3, 4, 5});
  const auto selected_consoles = server.watch_console_sessions();
  REQUIRE(selected_consoles.size() == 6U);
  CHECK(std::ranges::all_of(selected_consoles,
                            [&server](const auto& selected) { return selected == server.console_session_id(); }));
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

TEST_CASE("REPL line editor supports insertion, interruption, and bounded history", "[cli][repl][editor]") {
  centurion::cli::repl_line_editor editor(2);
  CHECK(editor.feed('a') == centurion::cli::edit_result::pending);
  CHECK(editor.feed('c') == centurion::cli::edit_result::pending);
  CHECK(editor.feed('\x1b') == centurion::cli::edit_result::pending);
  CHECK(editor.feed('[') == centurion::cli::edit_result::pending);
  CHECK(editor.feed('D') == centurion::cli::edit_result::pending);
  CHECK(editor.feed('b') == centurion::cli::edit_result::pending);
  CHECK(editor.line() == "abc");
  CHECK(editor.feed('\n') == centurion::cli::edit_result::submitted);
  CHECK(editor.take_line() == "abc");

  for (const auto text : {std::string_view("second"), std::string_view("third")}) {
    for (const auto byte : text) {
      static_cast<void>(editor.feed(byte));
    }
    static_cast<void>(editor.feed('\n'));
    static_cast<void>(editor.take_line());
  }
  CHECK(editor.history_size() == 2);
  static_cast<void>(editor.feed('\x1b'));
  static_cast<void>(editor.feed('['));
  static_cast<void>(editor.feed('A'));
  CHECK(editor.line() == "third");
  CHECK(editor.feed('\x03') == centurion::cli::edit_result::interrupted);
  CHECK(editor.line().empty());
  CHECK(editor.feed('\x04') == centurion::cli::edit_result::end_of_input);

  for (const auto byte : std::string("aé")) {
    static_cast<void>(editor.feed(byte));
  }
  static_cast<void>(editor.feed('\x1b'));
  static_cast<void>(editor.feed('['));
  static_cast<void>(editor.feed('D'));
  static_cast<void>(editor.feed('\x7f'));
  CHECK(editor.line() == "é");
}

TEST_CASE("REPL terminal cursor placement uses Unicode display cells", "[cli][repl][unicode][render]") {
  auto feed = [](centurion::cli::repl_line_editor& editor, std::string_view text) {
    for (const auto byte : text) {
      static_cast<void>(editor.feed(byte));
    }
  };
  auto left = [](centurion::cli::repl_line_editor& editor) {
    static_cast<void>(editor.feed('\x1b'));
    static_cast<void>(editor.feed('['));
    static_cast<void>(editor.feed('D'));
  };
  auto right = [](centurion::cli::repl_line_editor& editor) {
    static_cast<void>(editor.feed('\x1b'));
    static_cast<void>(editor.feed('['));
    static_cast<void>(editor.feed('C'));
  };

  SECTION("multibyte and wide glyphs") {
    centurion::cli::repl_line_editor       editor;
    centurion::cli::repl_terminal_renderer renderer(80);
    std::ostringstream                     output;
    feed(editor, "aé");
    renderer.redraw(output, editor);
    CHECK(output.str() == "centurion> aé\r\033[13C");

    left(editor);
    renderer.redraw(output, editor);
    CHECK(output.str().ends_with("\r\033[0Jcenturion> aé\r\033[12C"));

    editor.clear();
    feed(editor, "a界b");
    left(editor);
    static_cast<void>(editor.feed('\x7f'));
    CHECK(editor.line() == "ab");
    renderer.redraw(output, editor);
    CHECK(output.str().ends_with("\r\033[0Jcenturion> ab\r\033[12C"));
  }

  SECTION("combining sequences move and delete as one grapheme") {
    centurion::cli::repl_line_editor       editor;
    centurion::cli::repl_terminal_renderer renderer(80);
    std::ostringstream                     output;
    feed(editor, std::string_view{"e\xcc\x81", 3});
    renderer.redraw(output, editor);
    CHECK(output.str() == std::string("centurion> e\xcc\x81\r\033[12C"));
    left(editor);
    renderer.redraw(output, editor);
    CHECK(output.str().ends_with(std::string("\r\033[0Jcenturion> e\xcc\x81\r\033[11C")));
    right(editor);
    static_cast<void>(editor.feed('\x7f'));
    CHECK(editor.line().empty());
  }

  SECTION("zero-width joiner sequences occupy one terminal glyph") {
    centurion::cli::repl_line_editor       editor;
    centurion::cli::repl_terminal_renderer renderer(80);
    std::ostringstream                     output;
    feed(editor, "👩‍💻");
    renderer.redraw(output, editor);
    CHECK(output.str() == "centurion> 👩‍💻\r\033[13C");
    left(editor);
    renderer.redraw(output, editor);
    CHECK(output.str().ends_with("\r\033[0Jcenturion> 👩‍💻\r\033[11C"));
  }

  SECTION("invalid UTF-8 remains bounded and placeable") {
    centurion::cli::repl_line_editor       editor;
    centurion::cli::repl_terminal_renderer renderer(80);
    std::ostringstream                     output;
    feed(editor, std::string_view{"\xffx", 2});
    left(editor);
    renderer.redraw(output, editor);
    CHECK(output.str().ends_with("\r\033[12C"));
    static_cast<void>(editor.feed('\x7f'));
    CHECK(editor.line() == "x");
  }
}

TEST_CASE("REPL renderer clears wrapped input and restores it after multiline events", "[cli][repl][narrow][render]") {
  centurion::cli::repl_line_editor editor;
  for (const auto byte : std::string("界")) {
    static_cast<void>(editor.feed(byte));
  }
  centurion::cli::repl_terminal_renderer renderer(12);
  std::ostringstream                     output;
  renderer.redraw(output, editor);
  CHECK(output.str() == "centurion> 界\r\033[2C");

  const std::array entries{centurion::cli::console_entry_view{
      .id_                            = "entry-1",
      .sequence_                      = 1,
      .kind_                          = "CONSOLE_ENTRY_KIND_ASSISTANT_OUTPUT",
      .content_json_                  = R"({"text":"first\nsecond"})",
      .turn_status_                   = std::nullopt,
      .run_links_                     = {},
      .text_                          = "first\nsecond",
      .status_                        = std::nullopt,
      .summary_                       = std::nullopt,
      .run_id_                        = std::nullopt,
      .follow_directive_              = std::nullopt,
      .shows_command_catalog_         = false,
      .pending_interaction_count_     = std::nullopt,
      .pending_interaction_ids_       = {},
      .replaces_pending_interactions_ = false,
      .resolved_interaction_id_       = std::nullopt,
      .structured_fields_             = {},
      .terminal_interaction_ids_      = {},
  }};
  renderer.render_entries(output, entries);
  CHECK(output.str().find("\r\033[1A\033[0J[1] assistant: first\n  second\ncenturion> 界\r\033[2C") != std::string::npos);
}

TEST_CASE("REPL renderer finishes below wrapped input when the cursor is mid-buffer", "[cli][repl][narrow][finish]") {
  centurion::cli::repl_line_editor editor;
  for (const auto byte : std::string("abcdefghij")) {
    static_cast<void>(editor.feed(byte));
  }
  for (std::size_t index = 0; index < 10; ++index) {
    static_cast<void>(editor.feed('\x1b'));
    static_cast<void>(editor.feed('['));
    static_cast<void>(editor.feed('D'));
  }

  centurion::cli::repl_terminal_renderer renderer(12);
  std::ostringstream                     output;
  renderer.redraw(output, editor);
  renderer.finish_line(output);
  const std::array entries{centurion::cli::console_entry_view{
      .id_                            = "entry-1",
      .sequence_                      = 1,
      .kind_                          = "CONSOLE_ENTRY_KIND_DAEMON_NOTICE",
      .content_json_                  = R"({"text":"transcript"})",
      .turn_status_                   = std::nullopt,
      .run_links_                     = {},
      .text_                          = "transcript",
      .status_                        = std::nullopt,
      .summary_                       = std::nullopt,
      .run_id_                        = std::nullopt,
      .follow_directive_              = std::nullopt,
      .shows_command_catalog_         = false,
      .pending_interaction_count_     = std::nullopt,
      .pending_interaction_ids_       = {},
      .replaces_pending_interactions_ = false,
      .resolved_interaction_id_       = std::nullopt,
      .structured_fields_             = {},
      .terminal_interaction_ids_      = {},
  }};
  renderer.render_entries(output, entries);

  CHECK(output.str().ends_with("\r\033[1B\033[9C\n[1] notice: transcript\n"));
}

TEST_CASE("REPL renderer serializes concurrent terminal writers", "[cli][repl][render][concurrency]") {
  centurion::cli::repl_line_editor editor;
  static_cast<void>(editor.feed('x'));
  centurion::cli::repl_terminal_renderer renderer(80);
  concurrency_detecting_buffer           buffer;
  std::ostream                           output(&buffer);
  renderer.redraw(output, editor);
  const std::array entries{centurion::cli::console_entry_view{
      .id_                            = "entry-1",
      .sequence_                      = 1,
      .kind_                          = "CONSOLE_ENTRY_KIND_DAEMON_NOTICE",
      .content_json_                  = R"({"text":"transcript"})",
      .turn_status_                   = std::nullopt,
      .run_links_                     = {},
      .text_                          = "transcript",
      .status_                        = std::nullopt,
      .summary_                       = std::nullopt,
      .run_id_                        = std::nullopt,
      .follow_directive_              = std::nullopt,
      .shows_command_catalog_         = false,
      .pending_interaction_count_     = std::nullopt,
      .pending_interaction_ids_       = {},
      .replaces_pending_interactions_ = false,
      .resolved_interaction_id_       = std::nullopt,
      .structured_fields_             = {},
      .terminal_interaction_ids_      = {},
  }};

  std::latch   start(2);
  std::jthread transcript([&] {
    start.arrive_and_wait();
    for (std::size_t index = 0; index < 50; ++index) {
      renderer.render_entries(output, entries);
    }
  });
  std::jthread completion([&] {
    start.arrive_and_wait();
    for (std::size_t index = 0; index < 50; ++index) {
      renderer.write(output, output, "completion\n");
    }
  });
  transcript.join();
  completion.join();

  CHECK_FALSE(buffer.overlap());
  CHECK(std::ranges::count(buffer.text(), '\n') == 100);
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

TEST_CASE("REPL renders structured command, run, interaction, and safe terminal state", "[cli][repl][structured]") {
  const std::vector<centurion::cli::console_command_view> commands{
      {.key_                 = "help",
       .path_                = {"help"},
       .summary_             = "Show daemon help.",
       .usage_               = "/help [command]",
       .mutating_            = false,
       .available_           = true,
       .required_capability_ = std::nullopt,
       .arguments_           = {}},
  };
  std::ostringstream output;
  centurion::cli::render_repl_entry(output,
                                    {.id_                            = "entry-help",
                                     .sequence_                      = 1,
                                     .kind_                          = "CONSOLE_ENTRY_KIND_COMMAND_RESULT",
                                     .content_json_                  = "{}",
                                     .turn_status_                   = std::nullopt,
                                     .run_links_                     = {},
                                     .text_                          = std::nullopt,
                                     .status_                        = "ok",
                                     .summary_                       = std::nullopt,
                                     .run_id_                        = std::nullopt,
                                     .follow_directive_              = std::nullopt,
                                     .shows_command_catalog_         = true,
                                     .pending_interaction_count_     = std::nullopt,
                                     .pending_interaction_ids_       = {},
                                     .replaces_pending_interactions_ = false,
                                     .resolved_interaction_id_       = std::nullopt,
                                     .structured_fields_             = {},
                                     .terminal_interaction_ids_      = {}},
                                    commands);
  centurion::cli::render_repl_entry(output, {.id_               = "entry-run",
                                             .sequence_         = 2,
                                             .kind_             = "CONSOLE_ENTRY_KIND_COMMAND_RESULT",
                                             .content_json_     = "{}",
                                             .turn_status_      = "CONSOLE_TURN_STATUS_WAITING",
                                             .run_links_        = {{.run_id_ = "run-1", .relationship_ = "WORKFLOW_COMMAND"}},
                                             .text_             = std::nullopt,
                                             .status_           = "ok",
                                             .summary_          = std::nullopt,
                                             .run_id_           = "run-1",
                                             .follow_directive_ = std::nullopt,
                                             .shows_command_catalog_         = false,
                                             .pending_interaction_count_     = std::nullopt,
                                             .pending_interaction_ids_       = {},
                                             .replaces_pending_interactions_ = false,
                                             .resolved_interaction_id_       = std::nullopt,
                                             .structured_fields_             = {},
                                             .terminal_interaction_ids_      = {}});
  centurion::cli::render_repl_entry(output, {.id_                            = "entry-pending",
                                             .sequence_                      = 3,
                                             .kind_                          = "CONSOLE_ENTRY_KIND_COMMAND_RESULT",
                                             .content_json_                  = "{}",
                                             .turn_status_                   = std::nullopt,
                                             .run_links_                     = {},
                                             .text_                          = std::nullopt,
                                             .status_                        = "ok",
                                             .summary_                       = std::nullopt,
                                             .run_id_                        = std::nullopt,
                                             .follow_directive_              = std::nullopt,
                                             .shows_command_catalog_         = false,
                                             .pending_interaction_count_     = 2,
                                             .pending_interaction_ids_       = {},
                                             .replaces_pending_interactions_ = false,
                                             .resolved_interaction_id_       = std::nullopt,
                                             .structured_fields_             = {},
                                             .terminal_interaction_ids_      = {}});
  centurion::cli::render_repl_run_status(
      output,
      {.run_id_ = "run-1", .status_ = "RUN_STATUS_WAITING_USER", .sequence_ = 4, .actionable_ = true, .terminal_ = false});
  centurion::cli::render_repl_text(output, "notice: ", "unsafe\x1b[2J\rtext");

  CHECK(output.str().find("/help [command] — Show daemon help.") != std::string::npos);
  CHECK(output.str().find("ok: run run-1") != std::string::npos);
  CHECK(output.str().find("turn: CONSOLE_TURN_STATUS_WAITING") != std::string::npos);
  CHECK(output.str().find("run: run-1 (WORKFLOW_COMMAND)") != std::string::npos);
  CHECK(output.str().find("run run-1: RUN_STATUS_WAITING_USER [action required]") != std::string::npos);
  CHECK(output.str().find("2 pending interaction(s)") != std::string::npos);
  CHECK(output.str().find("\\x1b[2J\\x0dtext") != std::string::npos);
  CHECK(output.str().find('\x1b') == std::string::npos);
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

TEST_CASE("stream REPL exits on an unrecoverable submit protocol failure without changing request identity",
          "[cli][repl][command-error][unrecoverable]") {
  submit_disposition_server server(77);
  std::istringstream        input("/help\n/help\n");
  std::ostringstream        output;
  std::ostringstream        error;

  CHECK(centurion::cli::run_repl({.config_directory_ = server.config_directory()}, input, output, error) == 1);
  CHECK(error.str().find("invalid SubmitConsoleInput disposition 77") != std::string::npos);
  const auto request_ids = server.submit_request_ids();
  REQUIRE(request_ids.size() == 6);
  CHECK(std::ranges::all_of(request_ids, [&](const auto& id) { return id == request_ids.front(); }));
}

TEST_CASE("REPL continuation rendering keeps multiline transcript output aligned", "[cli][repl][render]") {
  std::ostringstream output;
  centurion::cli::render_repl_text(output, "assistant: ", "first\nsecond\n");
  CHECK(output.str() == "assistant: first\n  second\n  \n");
}

TEST_CASE("noninteractive no-argument parsing returns usage without consuming input", "[cli][repl][noninteractive]") {
  std::string out;
  std::string err;
  CHECK(run_cli({}, out, err) == 2);
  CHECK(out.empty());
  CHECK(err == "usage: centurion run <start|show|watch> [--config-dir <path>] [flags]\n");
}
