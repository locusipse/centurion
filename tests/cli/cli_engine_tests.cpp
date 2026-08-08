/**
 * @file
 * @brief Verifies the CLI engine, command parsing, and terminal state reduction against local fakes.
 *
 * Every case here runs without a daemon and without a pseudo-terminal: transport behaviour is exercised through
 * in-process gRPC and loopback socket fakes, so the suite links no daemon-private seam. Cases needing a real console
 * engine, listener, or terminal live in cli_tests.cpp.
 */
#include "client_test_support.hpp"
#include "console_ingress.hpp"
#include "grpc_ingress.hpp"
#include "ingress.hpp"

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
#include <sys/socket.h>
#include <unistd.h>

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
import centurion.test.process_warmup;
import std;

namespace {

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

class client_grpc_fixture {
  reconnecting_run_service&       _runs;
  std::filesystem::path           _socket_directory;
  std::unique_ptr<::grpc::Server> _server;

public:
  centurion::cli::grpc_endpoint endpoint_;

  explicit client_grpc_fixture(reconnecting_run_service& runs) : _runs(runs) {
    // `sockaddr_un` caps the path at 103 bytes. A raw steady-clock count grows
    // with machine uptime and pushes the path past that limit after roughly
    // eleven days, so the suffix is a fixed-width low-order slice of it: still
    // unique across the tests in one run, but never variable-length.
    static std::atomic<std::uint32_t> sequence{};
    _socket_directory =
        std::filesystem::temp_directory_path() /
        std::format("cent-grpc-{:06x}-{:04x}",
                    static_cast<std::uint32_t>(std::chrono::steady_clock::now().time_since_epoch().count()) & 0xFFFFFFU,
                    sequence.fetch_add(1) & 0xFFFFU);
    std::filesystem::create_directories(_socket_directory);
    std::filesystem::permissions(_socket_directory, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
    const auto            target = std::format("unix:{}", (_socket_directory / "client-test.sock").string());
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


// Duplicated rather than shared: it drives `centurion.cli`, and a module import
// cannot be carried by a header included ahead of the importing declarations.
auto run_cli(std::vector<std::string_view> arguments, std::string& out_text, std::string& err_text) -> int {
  std::ostringstream out;
  std::ostringstream err;
  const auto         code = centurion::cli::run_arguments(arguments, out, err);
  out_text                = out.str();
  err_text                = err.str();
  return code;
}


} // namespace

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
