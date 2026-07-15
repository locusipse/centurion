#include "console_engine.hpp"
#include "console_ingress.hpp"
#include "ingress.hpp"
#include "tcp_listener.hpp"

#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <centurion/v1/console.pb.h>
#include <centurion/v1/run.pb.h>
#include <sqlite3.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>

import centurion.async;
import centurion.cli;
import centurion.cli.console_controller;
import centurion.cli.repl;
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
};

class submit_disposition_server {
  std::filesystem::path    _path;
  int                      _listener{-1};
  std::uint16_t            _port{};
  std::atomic<int>         _disposition;
  std::mutex               _mutex;
  std::vector<std::string> _submit_request_ids;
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

  static auto send_frame(int fd, std::uint8_t kind, const ::google::protobuf::MessageLite* message = nullptr) -> void {
    std::string payload;
    REQUIRE((message == nullptr || message->SerializeToString(&payload)));
    std::array<unsigned char, 5> header{};
    header[0]         = kind;
    const auto length = static_cast<std::uint32_t>(payload.size());
    header[1]         = static_cast<unsigned char>((length >> 24U) & 0xffU);
    header[2]         = static_cast<unsigned char>((length >> 16U) & 0xffU);
    header[3]         = static_cast<unsigned char>((length >> 8U) & 0xffU);
    header[4]         = static_cast<unsigned char>(length & 0xffU);
    REQUIRE(send_all(fd, header.data(), header.size()));
    REQUIRE((payload.empty() || send_all(fd, payload.data(), payload.size())));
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
    REQUIRE(payload.starts_with(valid_token));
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
    case 9: {
      ::centurion::v1::SubmitConsoleInputRequest parsed;
      REQUIRE(parsed.ParseFromArray(request.data(), static_cast<int>(request.size())));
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
    default:
      FAIL(std::format("unexpected fake console method {}", header[0]));
    }
  }

  auto serve(std::stop_token stop) -> void {
    while (!stop.stop_requested()) {
      const auto fd = ::accept(_listener, nullptr, nullptr);
      if (fd < 0) {
        return;
      }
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
    _thread.request_stop();
    ::shutdown(_listener, SHUT_RDWR);
    ::close(_listener);
    _thread.join();
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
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

class linked_run_projection_server {
  static constexpr std::string_view session_id = "019b0000-0000-7000-8000-0000000000f1";
  static constexpr std::string_view run_id     = "019b0000-0000-7000-8000-0000000000f2";

  std::filesystem::path      _path;
  int                        _listener{-1};
  std::uint16_t              _port{};
  std::atomic<std::size_t>   _get_run_calls{};
  mutable std::mutex         _mutex;
  std::vector<std::uint64_t> _watch_cursors;
  std::jthread               _thread;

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

  static auto send_frame(int fd, std::uint8_t kind, const ::google::protobuf::MessageLite* message = nullptr) -> void {
    std::string payload;
    REQUIRE((message == nullptr || message->SerializeToString(&payload)));
    std::array<unsigned char, 5> header{};
    header[0]         = kind;
    const auto length = static_cast<std::uint32_t>(payload.size());
    header[1]         = static_cast<unsigned char>((length >> 24U) & 0xffU);
    header[2]         = static_cast<unsigned char>((length >> 16U) & 0xffU);
    header[3]         = static_cast<unsigned char>((length >> 8U) & 0xffU);
    header[4]         = static_cast<unsigned char>(length & 0xffU);
    REQUIRE(send_all(fd, header.data(), header.size()));
    REQUIRE((payload.empty() || send_all(fd, payload.data(), payload.size())));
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
    REQUIRE(payload.starts_with(valid_token));
    const auto request = std::string_view(payload).substr(valid_token.size());
    switch (header[0]) {
    case 2: {
      const auto call = _get_run_calls.fetch_add(1) + 1;
      if (call == 2) {
        return;
      }
      ::centurion::v1::GetRunResponse response;
      response.mutable_run()->set_id(run_id);
      response.mutable_run()->set_status(call == 1 ? ::centurion::v1::RUN_STATUS_PENDING : ::centurion::v1::RUN_STATUS_COMPLETED);
      response.mutable_run()->set_last_event_sequence(call == 1 ? 0 : 1);
      send_frame(fd, 1, &response);
      break;
    }
    case 3: {
      ::centurion::v1::WatchRunRequest parsed;
      REQUIRE(parsed.ParseFromArray(request.data(), static_cast<int>(request.size())));
      {
        const std::scoped_lock lock(_mutex);
        _watch_cursors.push_back(parsed.after_sequence());
      }
      ::centurion::v1::WatchRunResponse response;
      response.mutable_event()->set_run_id(run_id);
      response.mutable_event()->set_sequence(1);
      response.mutable_event()->mutable_completed();
      send_frame(fd, 1, &response);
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
    default:
      FAIL(std::format("unexpected linked-run fake method {}", header[0]));
    }
  }

  auto serve(std::stop_token stop) -> void {
    while (!stop.stop_requested()) {
      const auto fd = ::accept(_listener, nullptr, nullptr);
      if (fd < 0) {
        return;
      }
      handle(fd);
      ::close(fd);
    }
  }

public:
  linked_run_projection_server()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-cli-run-projection-fake-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    _listener = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(_listener >= 0);
    const int reuse = 1;
    REQUIRE(::setsockopt(_listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0);
    ::sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(_listener, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(_listener, 16) == 0);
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
    _thread.request_stop();
    ::shutdown(_listener, SHUT_RDWR);
    ::close(_listener);
    _thread.join();
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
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
};

class blocking_input_buffer : public std::streambuf {
  std::mutex              _mutex;
  std::condition_variable _ready;
  std::deque<char>        _bytes;
  char                    _current{};
  bool                    _closed{};

protected:
  auto underflow() -> int_type override {
    std::unique_lock lock(_mutex);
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

} // namespace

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
  CHECK(err.find("unknown flag '--database'") != std::string::npos);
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
  CHECK(err == "--input requires a JSON string\n");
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
  CHECK(server.get_run_calls() == 3);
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
  CHECK(controller.state().command_catalog_version_ == 1U);
  CHECK(controller.state().commands_.size() == 16U);
  CHECK(controller.completions("/wo") == std::vector<std::string>{"/workflow list", "/workflow run <definition-id> [input-json]",
                                                                  "/workflow show <definition-id>"});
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
      .id_                        = "entry-1",
      .sequence_                  = 1,
      .kind_                      = "CONSOLE_ENTRY_KIND_ASSISTANT_OUTPUT",
      .content_json_              = R"({"text":"first\nsecond"})",
      .turn_status_               = std::nullopt,
      .run_links_                 = {},
      .text_                      = "first\nsecond",
      .status_                    = std::nullopt,
      .summary_                   = std::nullopt,
      .run_id_                    = std::nullopt,
      .shows_command_catalog_     = false,
      .pending_interaction_count_ = std::nullopt,
      .structured_fields_         = {},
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
      .id_                        = "entry-1",
      .sequence_                  = 1,
      .kind_                      = "CONSOLE_ENTRY_KIND_DAEMON_NOTICE",
      .content_json_              = R"({"text":"transcript"})",
      .turn_status_               = std::nullopt,
      .run_links_                 = {},
      .text_                      = "transcript",
      .status_                    = std::nullopt,
      .summary_                   = std::nullopt,
      .run_id_                    = std::nullopt,
      .shows_command_catalog_     = false,
      .pending_interaction_count_ = std::nullopt,
      .structured_fields_         = {},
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
      .id_                        = "entry-1",
      .sequence_                  = 1,
      .kind_                      = "CONSOLE_ENTRY_KIND_DAEMON_NOTICE",
      .content_json_              = R"({"text":"transcript"})",
      .turn_status_               = std::nullopt,
      .run_links_                 = {},
      .text_                      = "transcript",
      .status_                    = std::nullopt,
      .summary_                   = std::nullopt,
      .run_id_                    = std::nullopt,
      .shows_command_catalog_     = false,
      .pending_interaction_count_ = std::nullopt,
      .structured_fields_         = {},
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
  CHECK(output.str().find(":quit — detach this client without closing the daemon session") != std::string::npos);
  CHECK(output.str().find("daemon commands:\n") != std::string::npos);
  CHECK(output.str().find("/workflow run <definition-id> [input-json]") != std::string::npos);
  CHECK(output.str().find("session.id:") != std::string::npos);
  CHECK(output.str().find("never-submitted") == std::string::npos);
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
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  fixture.stop_listener();
  input_buffer.write(":close\n:quit\n");
  input_buffer.close();
  repl.join();

  CHECK(exit_code == 0);
  CHECK(error.str().contains("error: could not close selected session:"));
  CHECK(error.str().contains("retry :close, or use :quit to detach without closing the daemon session"));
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
  std::ostringstream    output;
  std::ostringstream    error;
  int                   exit_code = -1;
  std::jthread          repl([&] {
    exit_code = centurion::cli::run_repl({.config_directory_ = fixture.config_directory(), .session_id_ = session_id}, input,
                                         output, error);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  append_console_entry(fixture.database_path(), session_id, 1, "assistant_output", "delayed answer");
  std::this_thread::sleep_for(std::chrono::milliseconds(350));
  fixture.restart_listener();
  append_console_entry(fixture.database_path(), session_id, 2, "daemon_notice", "reconnected notice");
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  input_buffer.write(":quit\n");
  input_buffer.close();
  repl.join();

  CHECK(exit_code == 0);
  CHECK(error.str().empty());
  CHECK(output.str().find("assistant: delayed answer") != std::string::npos);
  CHECK(output.str().find("notice: reconnected notice") != std::string::npos);
  CHECK(output.str().find("assistant: delayed answer", output.str().find("assistant: delayed answer") + 1) == std::string::npos);
  CHECK(output.str().find("notice: reconnected notice", output.str().find("notice: reconnected notice") + 1) ==
        std::string::npos);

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
  transition(fixture.repository(), run_id, centurion::store::run_status::running, centurion::store::run_status::waiting_user, 3,
             "workflow.status_changed");
  wait_for(std::format("{} [action required]", rendered_status("RUN_STATUS_WAITING_USER")));

  input_buffer.write(":quit\n");
  input_buffer.close();
  repl.join();
  CHECK(exit_code == 0);
  CHECK(error.str().empty());
  CHECK_FALSE(output_buffer.overlap());
  const auto transcript = output_buffer.text();
  for (const auto status : {"RUN_STATUS_PENDING", "RUN_STATUS_RUNNABLE", "RUN_STATUS_RUNNING", "RUN_STATUS_WAITING_USER"}) {
    const auto rendered = rendered_status(status);
    CHECK(transcript.find(rendered) != std::string::npos);
    CHECK(transcript.find(rendered, transcript.find(rendered) + 1) == std::string::npos);
  }

  transition(fixture.repository(), run_id, centurion::store::run_status::waiting_user, centurion::store::run_status::runnable, 4,
             "workflow.status_changed");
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

TEST_CASE("terminal REPL restores active input while following delayed output across reconnect",
          "[cli][repl][terminal][follow][reconnect][tcp]") {
  cli_fixture                        fixture;
  centurion::cli::console_controller setup(fixture.config_directory());
  REQUIRE(setup.create_session("terminal delayed output").has_value());
  const auto         session_id = *setup.state().session_id_;
  std::array<int, 2> input_pipe{};
  REQUIRE(::pipe(input_pipe.data()) == 0);

  std::ostringstream output;
  std::ostringstream error;
  int                exit_code = -1;
  std::jthread       repl([&] {
    exit_code = centurion::cli::run_terminal_repl_io({.config_directory_ = fixture.config_directory(), .session_id_ = session_id},
                                                     input_pipe[0], output, error, 80);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  constexpr std::string_view active_input = "still editing";
  REQUIRE(::write(input_pipe[1], active_input.data(), active_input.size()) == static_cast<ssize_t>(active_input.size()));
  append_console_entry(fixture.database_path(), session_id, 1, "assistant_output", "terminal answer");
  std::this_thread::sleep_for(std::chrono::milliseconds(350));
  fixture.restart_listener();
  append_console_entry(fixture.database_path(), session_id, 2, "daemon_notice", "terminal notice");
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  constexpr std::string_view quit = "\x03:quit\n";
  REQUIRE(::write(input_pipe[1], quit.data(), quit.size()) == static_cast<ssize_t>(quit.size()));
  REQUIRE(::close(input_pipe[1]) == 0);
  repl.join();
  REQUIRE(::close(input_pipe[0]) == 0);

  CHECK(exit_code == 0);
  CHECK(error.str().empty());
  CHECK(output.str().find("assistant: terminal answer") != std::string::npos);
  CHECK(output.str().find("notice: terminal notice") != std::string::npos);
  CHECK(output.str().find("centurion> still editing") != std::string::npos);
  const auto answer = output.str().find("assistant: terminal answer");
  REQUIRE(answer != std::string::npos);
  CHECK(output.str().find("centurion> still editing", answer) != std::string::npos);
  CHECK(output.str().find("assistant: terminal answer", answer + 1) == std::string::npos);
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
                                    {.id_                        = "entry-help",
                                     .sequence_                  = 1,
                                     .kind_                      = "CONSOLE_ENTRY_KIND_COMMAND_RESULT",
                                     .content_json_              = "{}",
                                     .turn_status_               = std::nullopt,
                                     .run_links_                 = {},
                                     .text_                      = std::nullopt,
                                     .status_                    = "ok",
                                     .summary_                   = std::nullopt,
                                     .run_id_                    = std::nullopt,
                                     .shows_command_catalog_     = true,
                                     .pending_interaction_count_ = std::nullopt,
                                     .structured_fields_         = {}},
                                    commands);
  centurion::cli::render_repl_entry(output, {.id_           = "entry-run",
                                             .sequence_     = 2,
                                             .kind_         = "CONSOLE_ENTRY_KIND_COMMAND_RESULT",
                                             .content_json_ = "{}",
                                             .turn_status_  = "CONSOLE_TURN_STATUS_WAITING",
                                             .run_links_    = {{.run_id_ = "run-1", .relationship_ = "WORKFLOW_COMMAND"}},
                                             .text_         = std::nullopt,
                                             .status_       = "ok",
                                             .summary_      = std::nullopt,
                                             .run_id_       = "run-1",
                                             .shows_command_catalog_     = false,
                                             .pending_interaction_count_ = std::nullopt,
                                             .structured_fields_         = {}});
  centurion::cli::render_repl_entry(output, {.id_                        = "entry-pending",
                                             .sequence_                  = 3,
                                             .kind_                      = "CONSOLE_ENTRY_KIND_COMMAND_RESULT",
                                             .content_json_              = "{}",
                                             .turn_status_               = std::nullopt,
                                             .run_links_                 = {},
                                             .text_                      = std::nullopt,
                                             .status_                    = "ok",
                                             .summary_                   = std::nullopt,
                                             .run_id_                    = std::nullopt,
                                             .shows_command_catalog_     = false,
                                             .pending_interaction_count_ = 2,
                                             .structured_fields_         = {}});
  centurion::cli::render_repl_text(output, "notice: ", "unsafe\x1b[2J\rtext");

  CHECK(output.str().find("/help [command] — Show daemon help.") != std::string::npos);
  CHECK(output.str().find("ok: run run-1") != std::string::npos);
  CHECK(output.str().find("turn: CONSOLE_TURN_STATUS_WAITING") != std::string::npos);
  CHECK(output.str().find("run: run-1 (WORKFLOW_COMMAND)") != std::string::npos);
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
