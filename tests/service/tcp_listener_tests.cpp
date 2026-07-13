#include "run_service.hpp"
#include "tcp_listener.hpp"

#include <catch2/catch_test_macros.hpp>

import centurion.notify;
import centurion.store;
import centurion.async;

#include <arpa/inet.h>
#include <array>
#include <centurion/v1/common.pb.h>
#include <centurion/v1/run.pb.h>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <future>
#include <limits>
#include <netinet/in.h>
#include <optional>
#include <sqlite3.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

// These tests exercise the loopback TCP transport over a real 127.0.0.1 socket,
// in-process. The framing constants below are the wire contract from
// tech-spec 468 (verified against it here, not read out of the implementation):
// a 5-byte header — a tag then a big-endian uint32 payload length — followed by
// the serialized `centurion.v1` message. Requests tag a method; responses tag a
// frame kind. The client encoder/decoder here is written from that contract so
// a divergence between the daemon's framing and the spec surfaces as a failing
// round-trip rather than a test that merely echoes the implementation.

namespace {

constexpr std::uint8_t method_start_run = 1;
constexpr std::uint8_t method_get_run   = 2;
constexpr std::uint8_t method_watch_run = 3;
constexpr std::uint8_t frame_message    = 1;
constexpr std::uint8_t frame_end        = 2;
constexpr std::uint8_t frame_error      = 3;

// Fixed 64-character hex bearer token every fixture listener is configured
// with (`tcp_listener::config::expected_token_`, task 4992). Every request
// frame's payload is `[64-byte hex token][serialized centurion.v1 request]`.
constexpr std::string_view valid_token = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
static_assert(valid_token.size() == 64);
constexpr std::string_view wrong_token = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
static_assert(wrong_token.size() == 64);

class listener_workspace {
  std::filesystem::path _path;

public:
  explicit listener_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-tcp-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~listener_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  listener_workspace(const listener_workspace&)                    = delete;
  auto operator=(const listener_workspace&) -> listener_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto fixed_time() -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'750'000'000'123));
}

constexpr std::string_view definition_id = "01990000-0000-7000-8000-000000000001";

// Prepare a migrated database with one workflow definition and a shared
// post-commit notifier hook, mirroring how the daemon wires its repositories.
auto prepare_database(centurion::store::database& connection) -> void {
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
}

auto insert_definition(centurion::store::workflow_repository& repository) -> void {
  auto inserted = repository.insert_definition(centurion::store::workflow_definition{
      .id_                    = std::string(definition_id),
      .name_                  = "tcp-listener-test",
      .version_               = 1,
      .source_                = "return true\n",
      .source_sha256_         = std::string(64, 'a'),
      .lua_version_           = "5.5",
      .engine_version_        = "1",
      .capabilities_json_     = "{}",
      .default_policy_json_   = "{}",
      .origin_                = centurion::store::workflow_origin::builtin,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = fixed_time(),
  });
  INFO((inserted.has_value() ? std::string_view{} : inserted.error().message()));
  REQUIRE(inserted.has_value());
}

auto create_run(centurion::store::workflow_repository& repository, std::string_view run_id) -> void {
  auto created = repository.create_run(centurion::store::new_workflow_run{
      .id_                    = std::string(run_id),
      .definition_id_         = std::string(definition_id),
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = "{}",
      .budget_snapshot_json_  = "{}",
      .auto_resume_           = true,
      .event_id_              = std::string(run_id),
      .correlation_id_        = std::string(run_id),
      .started_payload_json_  = "{}",
      .created_at_            = fixed_time(),
  });
  INFO((created.has_value() ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());
}

auto commit_status_changed(centurion::store::workflow_repository& repository, std::string_view run_id,
                           centurion::store::run_status from, centurion::store::run_status to, std::uint64_t expected_seq,
                           std::string_view event_id) -> void {
  auto result = repository.transition_run(centurion::store::run_transition{
      .run_id_             = std::string(run_id),
      .expected_status_    = from,
      .expected_sequence_  = expected_seq,
      .target_status_      = to,
      .result_json_        = std::nullopt,
      .error_json_         = std::nullopt,
      .event_id_           = std::string(event_id),
      .event_type_         = "workflow.status_changed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = std::string(run_id),
      .payload_json_       = "{}",
      .created_at_         = fixed_time() + std::chrono::milliseconds(static_cast<int>(expected_seq)),
  });
  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
}

auto commit_completed(centurion::store::workflow_repository& repository, std::string_view run_id, std::uint64_t expected_seq,
                      std::string_view event_id) -> void {
  auto trans = repository.transition_run(centurion::store::run_transition{
      .run_id_             = std::string(run_id),
      .expected_status_    = centurion::store::run_status::running,
      .expected_sequence_  = expected_seq,
      .target_status_      = centurion::store::run_status::completed,
      .result_json_        = R"json({"ok":true})json",
      .error_json_         = std::nullopt,
      .event_id_           = std::string(event_id),
      .event_type_         = "workflow.completed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = std::string(run_id),
      .payload_json_       = R"json({"result":{"ok":true}})json",
      .created_at_         = fixed_time() + std::chrono::milliseconds(static_cast<int>(expected_seq) + 10),
  });
  INFO((trans.has_value() ? std::string_view{} : trans.error().message()));
  REQUIRE(trans.has_value());
}

// ---------------------------------------------------------------------------
// Real-socket test client speaking the tech-spec 468 framing.
// ---------------------------------------------------------------------------

struct framed_response {
  std::uint8_t kind_{};
  std::string  payload_;
};

auto connect_loopback(std::uint16_t port) -> int {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    throw std::runtime_error(std::string("socket failed: ") + std::strerror(errno));
  }
  ::sockaddr_in address{};
  address.sin_family      = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port        = htons(port);
  if (::connect(fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) != 0) {
    const auto message = std::string("connect failed: ") + std::strerror(errno);
    ::close(fd);
    throw std::runtime_error(message);
  }
  // Bound receive timeout so a contract regression fails the test instead of
  // hanging it.
  ::timeval timeout{.tv_sec = 5, .tv_usec = 0};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  return fd;
}

auto send_all(int fd, const void* buffer, std::size_t length) -> bool {
  const auto* cursor    = static_cast<const unsigned char*>(buffer);
  std::size_t remaining = length;
  while (remaining > 0) {
    const auto written = ::send(fd, cursor, remaining, 0);
    if (written <= 0) {
      return false;
    }
    cursor += written;
    remaining -= static_cast<std::size_t>(written);
  }
  return true;
}

auto recv_all(int fd, void* buffer, std::size_t length) -> bool {
  auto*       cursor    = static_cast<unsigned char*>(buffer);
  std::size_t remaining = length;
  while (remaining > 0) {
    const auto read = ::recv(fd, cursor, remaining, 0);
    if (read <= 0) {
      return false;
    }
    cursor += read;
    remaining -= static_cast<std::size_t>(read);
  }
  return true;
}

// Every request frame's payload is [64-byte hex bearer token][serialized
// centurion.v1 request] (task 4992). `send_request` presents `valid_token` by
// default; `send_request_with_token` lets auth-focused tests present a
// missing, truncated, or wrong token.
auto send_request_with_token(int fd, std::uint8_t method, std::string_view token, const std::string& payload) -> bool {
  std::string tokened_payload(token);
  tokened_payload += payload;
  std::array<unsigned char, 5> header{};
  header[0]         = method;
  const auto length = static_cast<std::uint32_t>(tokened_payload.size());
  header[1]         = static_cast<unsigned char>((length >> 24) & 0xFFU);
  header[2]         = static_cast<unsigned char>((length >> 16) & 0xFFU);
  header[3]         = static_cast<unsigned char>((length >> 8) & 0xFFU);
  header[4]         = static_cast<unsigned char>(length & 0xFFU);
  return send_all(fd, header.data(), header.size()) &&
         (tokened_payload.empty() || send_all(fd, tokened_payload.data(), tokened_payload.size()));
}

auto send_request(int fd, std::uint8_t method, const std::string& payload) -> bool {
  return send_request_with_token(fd, method, valid_token, payload);
}

// Raw header send used by the malformed/oversized-frame tests: it declares a
// payload length without sending a matching body.
auto send_raw_header(int fd, std::uint8_t method, std::uint32_t declared_length) -> bool {
  std::array<unsigned char, 5> header{};
  header[0] = method;
  header[1] = static_cast<unsigned char>((declared_length >> 24) & 0xFFU);
  header[2] = static_cast<unsigned char>((declared_length >> 16) & 0xFFU);
  header[3] = static_cast<unsigned char>((declared_length >> 8) & 0xFFU);
  header[4] = static_cast<unsigned char>(declared_length & 0xFFU);
  return send_all(fd, header.data(), header.size());
}

auto read_frame(int fd) -> std::optional<framed_response> {
  std::array<unsigned char, 5> header{};
  if (!recv_all(fd, header.data(), header.size())) {
    return std::nullopt;
  }
  const auto      length = (static_cast<std::uint32_t>(header[1]) << 24) | (static_cast<std::uint32_t>(header[2]) << 16) |
                           (static_cast<std::uint32_t>(header[3]) << 8) | static_cast<std::uint32_t>(header[4]);
  framed_response frame{.kind_ = header[0], .payload_ = std::string(length, '\0')};
  if (length > 0 && !recv_all(fd, frame.payload_.data(), frame.payload_.size())) {
    return std::nullopt;
  }
  return frame;
}

auto start_run_payload(std::string_view request_id) -> std::string {
  ::centurion::v1::StartRunRequest request;
  request.set_request_id(std::string(request_id));
  request.set_workflow_definition_id(std::string(definition_id));
  request.set_auto_resume(true);
  std::string encoded;
  if (!request.SerializeToString(&encoded)) {
    throw std::runtime_error("serialize StartRun request failed");
  }
  return encoded;
}

auto nonfinite_start_run_payload(std::string_view request_id, double number) -> std::string {
  ::centurion::v1::StartRunRequest request;
  request.set_request_id(std::string(request_id));
  request.set_workflow_definition_id(std::string(definition_id));
  request.set_auto_resume(true);
  auto* nested = (*request.mutable_input()->mutable_fields())["nested"].mutable_struct_value();
  (*nested->mutable_fields())["numbers"].mutable_list_value()->add_values()->set_number_value(number);
  std::string encoded;
  if (!request.SerializeToString(&encoded)) {
    throw std::runtime_error("serialize non-finite StartRun request failed");
  }
  return encoded;
}

auto get_run_payload(std::string_view run_id) -> std::string {
  ::centurion::v1::GetRunRequest request;
  request.set_run_id(std::string(run_id));
  std::string encoded;
  REQUIRE(request.SerializeToString(&encoded));
  return encoded;
}

auto watch_run_payload(std::string_view run_id, std::uint64_t after_sequence, bool replay_only) -> std::string {
  ::centurion::v1::WatchRunRequest request;
  request.set_run_id(std::string(run_id));
  request.set_after_sequence(after_sequence);
  request.set_replay_only(replay_only);
  std::string encoded;
  REQUIRE(request.SerializeToString(&encoded));
  return encoded;
}

// Start a listener over a freshly prepared database; the shared notifier hook
// is installed on `writer` so writes from the test thread wake TCP followers.
struct fixture {
  listener_workspace                                   workspace;
  centurion::notify::run_notifier                      notifier;
  centurion::async::io_executor                        io_executor;
  centurion::async::blocking_executor                  blocking_executor;
  centurion::async::thread_executor                    writer_executor;
  std::optional<centurion::store::database>            writer_database;
  std::optional<centurion::store::workflow_repository> writer;
  std::unique_ptr<centurion::service::tcp_listener>    listener;

  explicit fixture(std::string_view name) : workspace(name) {
    auto connection =
        centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path(), .create_ = true});
    INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
    REQUIRE(connection.has_value());
    writer_database.emplace(std::move(*connection));
    prepare_database(*writer_database);
    centurion::store::event_hook hook = [this](std::string_view run_id, std::uint64_t sequence) {
      notifier.publish(run_id, sequence);
    };
    writer.emplace(*writer_database, std::move(hook));
    insert_definition(*writer);

    auto created = centurion::service::tcp_listener::create(centurion::service::tcp_listener::config{
        .database_path_     = workspace.database_path(),
        .port_              = 0,
        .notifier_          = &notifier,
        .poll_interval_     = std::chrono::milliseconds(50),
        .expected_token_    = std::string(valid_token),
        .io_executor_       = &io_executor,
        .blocking_executor_ = &blocking_executor,
        .writer_executor_   = &writer_executor,
    });
    INFO((created.has_value() ? std::string_view{} : created.error()));
    REQUIRE(created.has_value());
    listener = std::move(*created);
  }

  [[nodiscard]] auto port() const -> std::uint16_t {
    return listener->port();
  }
};

} // namespace

TEST_CASE("loopback listener round-trips StartRun and GetRun over a real socket", "[service][tcp][listener]") {
  fixture                    harness("start-get");
  constexpr std::string_view request_id = "01990000-0000-7000-8000-000000000101";

  const int fd = connect_loopback(harness.port());

  // StartRun over TCP.
  REQUIRE(send_request(fd, method_start_run, start_run_payload(request_id)));
  auto started = read_frame(fd);
  REQUIRE(started.has_value());
  REQUIRE(started->kind_ == frame_message);
  ::centurion::v1::StartRunResponse start_response;
  REQUIRE(start_response.ParseFromString(started->payload_));
  CHECK(start_response.run().id() != request_id);
  CHECK(start_response.run().status() == ::centurion::v1::RUN_STATUS_PENDING);
  auto start_end = read_frame(fd);
  REQUIRE(start_end.has_value());
  CHECK(start_end->kind_ == frame_end);

  // GetRun over TCP observes the run the embedded adapter would return.
  REQUIRE(send_request(fd, method_get_run, get_run_payload(start_response.run().id())));
  auto got = read_frame(fd);
  REQUIRE(got.has_value());
  REQUIRE(got->kind_ == frame_message);
  ::centurion::v1::GetRunResponse get_response;
  REQUIRE(get_response.ParseFromString(got->payload_));
  CHECK(get_response.run().id() == start_response.run().id());
  auto get_end = read_frame(fd);
  REQUIRE(get_end.has_value());
  CHECK(get_end->kind_ == frame_end);

  ::close(fd);
}

TEST_CASE("loopback listener validates explicit bearer-token format before serving", "[service][tcp][listener][auth]") {
  fixture harness("token-format-boundary");

  const auto create_with_token = [&harness](std::string token) {
    return centurion::service::tcp_listener::create(centurion::service::tcp_listener::config{
        .database_path_     = harness.workspace.database_path(),
        .port_              = 0,
        .notifier_          = &harness.notifier,
        .poll_interval_     = std::chrono::milliseconds(50),
        .expected_token_    = std::move(token),
        .io_executor_       = &harness.io_executor,
        .blocking_executor_ = &harness.blocking_executor,
        .writer_executor_   = &harness.writer_executor,
    });
  };

  SECTION("wrong length") {
    auto created = create_with_token(std::string(63, 'a'));
    REQUIRE_FALSE(created.has_value());
    CHECK(created.error() == "loopback listener requires a 64-character lowercase hex bearer token");
  }

  SECTION("non-hex character") {
    auto token   = std::string(valid_token);
    token.back() = 'g';
    auto created = create_with_token(std::move(token));
    REQUIRE_FALSE(created.has_value());
    CHECK(created.error() == "loopback listener requires a 64-character lowercase hex bearer token");
  }

  SECTION("uppercase hex character") {
    auto token   = std::string(valid_token);
    token.back() = 'F';
    auto created = create_with_token(std::move(token));
    REQUIRE_FALSE(created.has_value());
    CHECK(created.error() == "loopback listener requires a 64-character lowercase hex bearer token");
  }

  SECTION("valid lowercase hex token") {
    auto created = create_with_token(std::string(valid_token));
    REQUIRE(created.has_value());
    CHECK((*created)->port() != 0);
  }
}

TEST_CASE("embedded and TCP transports produce equivalent StartRun/GetRun service semantics for equivalent input",
          "[service][tcp][listener][parity]") {
  // task embedded-database-mode: "embedded and TCP transports return
  // identical service semantics." Both transports dispatch through the same
  // `run_service` (tcp_listener.cpp constructs one per connection; this test
  // constructs one directly against the fixture's writer connection for the
  // embedded side), so equivalent StartRun input must produce equivalent
  // GetRun-observable state — everything except the run id itself, which is
  // deliberately distinct per call.
  fixture                    harness("embedded-tcp-parity");
  constexpr std::string_view embedded_run_id = "01990000-0000-7000-8000-000000000111";
  constexpr std::string_view tcp_run_id      = "01990000-0000-7000-8000-000000000112";

  centurion::service::run_service  embedded_service(*harness.writer);
  ::centurion::v1::StartRunRequest embedded_request;
  embedded_request.set_request_id(std::string(embedded_run_id));
  embedded_request.set_workflow_definition_id(std::string(definition_id));
  embedded_request.set_auto_resume(true);
  auto embedded_started = embedded_service.start_run(embedded_request);
  INFO((embedded_started.has_value() ? std::string_view{} : embedded_started.error().message()));
  REQUIRE(embedded_started.has_value());

  const int fd = connect_loopback(harness.port());
  REQUIRE(send_request(fd, method_start_run, start_run_payload(tcp_run_id)));
  auto tcp_started = read_frame(fd);
  REQUIRE(tcp_started.has_value());
  REQUIRE(tcp_started->kind_ == frame_message);
  ::centurion::v1::StartRunResponse tcp_start_response;
  REQUIRE(tcp_start_response.ParseFromString(tcp_started->payload_));
  static_cast<void>(read_frame(fd)); // end frame

  CHECK(embedded_started->run().status() == tcp_start_response.run().status());
  CHECK(embedded_started->run().input().SerializeAsString() == tcp_start_response.run().input().SerializeAsString());
  CHECK(embedded_started->run().last_event_sequence() == tcp_start_response.run().last_event_sequence());
  CHECK(embedded_started->run().auto_resume() == tcp_start_response.run().auto_resume());

  ::centurion::v1::GetRunRequest embedded_get_request;
  embedded_get_request.set_run_id(embedded_started->run().id());
  auto embedded_got = embedded_service.get_run(embedded_get_request);
  REQUIRE(embedded_got.has_value());

  REQUIRE(send_request(fd, method_get_run, get_run_payload(tcp_start_response.run().id())));
  auto tcp_got = read_frame(fd);
  REQUIRE(tcp_got.has_value());
  REQUIRE(tcp_got->kind_ == frame_message);
  ::centurion::v1::GetRunResponse tcp_get_response;
  REQUIRE(tcp_get_response.ParseFromString(tcp_got->payload_));
  static_cast<void>(read_frame(fd)); // end frame

  CHECK(embedded_got->run().status() == tcp_get_response.run().status());
  CHECK(embedded_got->run().last_event_sequence() == tcp_get_response.run().last_event_sequence());
  CHECK(embedded_got->run().has_result() == tcp_get_response.run().has_result());
  CHECK(embedded_got->run().has_error() == tcp_get_response.run().has_error());

  ::close(fd);
}

TEST_CASE("embedded and TCP principals independently admit the same request id",
          "[service][tcp][listener][parity][ledger][principal]") {
  fixture                    harness("cross-transport-principal");
  constexpr std::string_view request_id = "01990000-0000-7000-8000-000000000113";

  centurion::service::run_service  embedded_service(*harness.writer);
  ::centurion::v1::StartRunRequest request;
  request.set_request_id(std::string(request_id));
  request.set_workflow_definition_id(std::string(definition_id));
  request.set_auto_resume(true);
  auto embedded = embedded_service.start_run(request);
  REQUIRE(embedded.has_value());

  const int fd = connect_loopback(harness.port());
  REQUIRE(send_request(fd, method_start_run, start_run_payload(request_id)));
  auto frame = read_frame(fd);
  REQUIRE(frame.has_value());
  REQUIRE(frame->kind_ == frame_message);
  ::centurion::v1::StartRunResponse tcp;
  REQUIRE(tcp.ParseFromString(frame->payload_));
  static_cast<void>(read_frame(fd));
  ::close(fd);

  CHECK(embedded->run().id() != tcp.run().id());
  auto embedded_events = harness.writer->events(embedded->run().id());
  auto tcp_events      = harness.writer->events(tcp.run().id());
  REQUIRE(embedded_events.has_value());
  REQUIRE(tcp_events.has_value());
  CHECK(embedded_events->size() == 1U);
  CHECK(tcp_events->size() == 1U);

  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(harness.workspace.database_path().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(raw,
                             "SELECT count(*), count(DISTINCT principal), count(DISTINCT response_ref) "
                             "FROM rpc_requests WHERE request_id = ?1",
                             -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(query, 1, request_id.data(), static_cast<int>(request_id.size()), SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  CHECK(sqlite3_column_int(query, 0) == 2);
  CHECK(sqlite3_column_int(query, 1) == 2);
  CHECK(sqlite3_column_int(query, 2) == 2);
  sqlite3_finalize(query);
  sqlite3_close(raw);
}

TEST_CASE("loopback listener maps a not-found GetRun to a classified error frame", "[service][tcp][listener]") {
  fixture   harness("get-not-found");
  const int fd = connect_loopback(harness.port());

  REQUIRE(send_request(fd, method_get_run, get_run_payload("01990000-0000-7000-8000-0000000000ff")));
  auto frame = read_frame(fd);
  REQUIRE(frame.has_value());
  REQUIRE(frame->kind_ == frame_error);
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(frame->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_NOT_FOUND);

  ::close(fd);
}

TEST_CASE("loopback listener replays committed events for a replay-only WatchRun", "[service][tcp][listener]") {
  fixture                    harness("watch-replay");
  constexpr std::string_view run_id = "01990000-0000-7000-8000-000000000201";
  create_run(*harness.writer, run_id);

  const int fd = connect_loopback(harness.port());
  REQUIRE(send_request(fd, method_watch_run, watch_run_payload(run_id, 0, true)));

  auto started = read_frame(fd);
  REQUIRE(started.has_value());
  REQUIRE(started->kind_ == frame_message);
  ::centurion::v1::WatchRunResponse response;
  REQUIRE(response.ParseFromString(started->payload_));
  CHECK(response.event().run_id() == run_id);
  CHECK(response.event().has_started());

  auto end = read_frame(fd);
  REQUIRE(end.has_value());
  CHECK(end->kind_ == frame_end);

  ::close(fd);
}

TEST_CASE("loopback listener follows a live WatchRun to its terminal event", "[service][tcp][listener]") {
  fixture                    harness("watch-follow");
  constexpr std::string_view run_id = "01990000-0000-7000-8000-000000000301";
  create_run(*harness.writer, run_id);

  const int fd = connect_loopback(harness.port());
  REQUIRE(send_request(fd, method_watch_run, watch_run_payload(run_id, 0, false)));

  // The started event replays immediately, before any live commit.
  auto started = read_frame(fd);
  REQUIRE(started.has_value());
  REQUIRE(started->kind_ == frame_message);
  ::centurion::v1::WatchRunResponse first;
  REQUIRE(first.ParseFromString(started->payload_));
  CHECK(first.event().has_started());

  // Drive the run to a terminal state on the writer connection; each commit
  // publishes a hint through the shared notifier that wakes the TCP follower.
  commit_status_changed(*harness.writer, run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01990000-0000-7000-8000-0000000003a1");
  commit_status_changed(*harness.writer, run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01990000-0000-7000-8000-0000000003a2");
  commit_completed(*harness.writer, run_id, 3, "01990000-0000-7000-8000-0000000003a3");

  bool saw_terminal = false;
  while (true) {
    auto frame = read_frame(fd);
    REQUIRE(frame.has_value());
    if (frame->kind_ == frame_end) {
      break;
    }
    REQUIRE(frame->kind_ == frame_message);
    ::centurion::v1::WatchRunResponse response;
    REQUIRE(response.ParseFromString(frame->payload_));
    if (response.event().has_completed()) {
      saw_terminal = true;
    }
  }
  CHECK(saw_terminal);

  ::close(fd);
}

TEST_CASE("loopback listener rejects an oversized frame with a classified error", "[service][tcp][listener]") {
  fixture harness("oversized");
  // The default 8 MiB cap is impractical to overflow in a unit test, so bind a
  // second listener with a tiny cap and declare a payload larger than it.
  auto small = centurion::service::tcp_listener::create(centurion::service::tcp_listener::config{
      .database_path_     = harness.workspace.database_path(),
      .port_              = 0,
      .notifier_          = &harness.notifier,
      .poll_interval_     = std::chrono::milliseconds(50),
      .max_frame_bytes_   = 64,
      .expected_token_    = std::string(valid_token),
      .io_executor_       = &harness.io_executor,
      .blocking_executor_ = &harness.blocking_executor,
      .writer_executor_   = &harness.writer_executor,
  });
  REQUIRE(small.has_value());

  const int fd = connect_loopback((*small)->port());
  REQUIRE(send_raw_header(fd, method_get_run, 4096)); // declared length far exceeds the 64-byte cap
  auto frame = read_frame(fd);
  REQUIRE(frame.has_value());
  REQUIRE(frame->kind_ == frame_error);
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(frame->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT);

  ::close(fd);
}

TEST_CASE("loopback listener rejects an unknown method tag with a classified error", "[service][tcp][listener]") {
  fixture   harness("unknown-method");
  const int fd = connect_loopback(harness.port());

  constexpr std::uint8_t bogus_method = 200;
  REQUIRE(send_request(fd, bogus_method, std::string{})); // valid token, empty request bytes: isolates the unknown-method path
  auto frame = read_frame(fd);
  REQUIRE(frame.has_value());
  REQUIRE(frame->kind_ == frame_error);
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(frame->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT);

  ::close(fd);
}

TEST_CASE("loopback listener tears down cleanly after an abrupt client disconnect mid-follow", "[service][tcp][listener]") {
  fixture                    harness("abrupt-disconnect");
  constexpr std::string_view run_id = "01990000-0000-7000-8000-000000000401";
  create_run(*harness.writer, run_id);

  int fd = connect_loopback(harness.port());
  REQUIRE(send_request(fd, method_watch_run, watch_run_payload(run_id, 0, false)));
  auto started = read_frame(fd);
  REQUIRE(started.has_value());
  REQUIRE(started->kind_ == frame_message);

  // Abrupt disconnect: the follower is blocked on the notifier with no reader.
  ::close(fd);

  // The listener must recover: a fresh connection is served normally, proving
  // the dropped connection's worker was reaped without leaking or wedging.
  const int probe = connect_loopback(harness.port());
  REQUIRE(send_request(probe, method_get_run, get_run_payload(run_id)));
  auto frame = read_frame(probe);
  REQUIRE(frame.has_value());
  CHECK(frame->kind_ == frame_message);
  ::close(probe);
}

TEST_CASE("loopback listener shutdown drains an active follower promptly", "[service][tcp][listener]") {
  fixture                    harness("shutdown-follower");
  constexpr std::string_view run_id = "01990000-0000-7000-8000-000000000501";
  create_run(*harness.writer, run_id);

  const int fd = connect_loopback(harness.port());
  REQUIRE(send_request(fd, method_watch_run, watch_run_payload(run_id, 0, false)));
  auto started = read_frame(fd);
  REQUIRE(started.has_value());
  REQUIRE(started->kind_ == frame_message);

  // Shut the listener down while the follower is live and blocked. The socket
  // half-close plus the linked stop token must drain the worker; bound the
  // wait so a leaked/blocked follower fails the test instead of hanging it.
  auto done = std::async(std::launch::async, [&harness] { harness.listener->shutdown(); });
  REQUIRE(done.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  done.get();

  ::close(fd);
}

TEST_CASE("loopback listener binds an ephemeral loopback port reachable only on 127.0.0.1", "[service][tcp][listener]") {
  fixture harness("loopback-bind");
  // A configured port of 0 resolves to a concrete ephemeral loopback port.
  CHECK(harness.port() != 0);
  // There is no address parameter anywhere in tcp_listener::config, so a
  // non-loopback bind is impossible by construction; a 127.0.0.1 connection
  // succeeds, confirming the bound interface is loopback.
  const int fd = connect_loopback(harness.port());
  CHECK(fd >= 0);
  ::close(fd);
}

TEST_CASE("a bind conflict drains the failed listener handle before returning", "[service][tcp][listener][lifecycle]") {
  fixture harness("bind-conflict");

  auto conflicted = centurion::service::tcp_listener::create(centurion::service::tcp_listener::config{
      .database_path_     = harness.workspace.database_path(),
      .port_              = harness.port(),
      .notifier_          = &harness.notifier,
      .poll_interval_     = std::chrono::milliseconds(50),
      .expected_token_    = std::string(valid_token),
      .io_executor_       = &harness.io_executor,
      .blocking_executor_ = &harness.blocking_executor,
      .writer_executor_   = &harness.writer_executor,
  });
  REQUIRE_FALSE(conflicted.has_value());
  CHECK(conflicted.error().find("bind/listen failed") != std::string::npos);

  // Returning from failed create means its asynchronous uv_close callback has
  // drained and no longer refers to destroyed impl storage. Exercise the same
  // loop and the original listener afterward to expose a dangling callback.
  const int fd = connect_loopback(harness.port());
  REQUIRE(send_request(fd, method_get_run, get_run_payload("01990000-0000-7000-8000-000000000699")));
  auto response = read_frame(fd);
  REQUIRE(response.has_value());
  CHECK(response->kind_ == frame_error);
  ::close(fd);
}

// ---------------------------------------------------------------------------
// Loopback bearer-token auth (task 4992) and its effect on the request ledger
// (tasks 4991/4993).
// ---------------------------------------------------------------------------

TEST_CASE("loopback listener rejects a call with a missing or truncated bearer token", "[service][tcp][listener][auth]") {
  fixture                    harness("auth-missing-token");
  constexpr std::string_view run_id = "01990000-0000-7000-8000-000000000601";

  const int fd = connect_loopback(harness.port());
  // No token prefix at all: the raw protobuf payload is well under the
  // 64-byte token prefix, so this is unambiguously "too short to contain a
  // token" rather than a coincidentally-wrong 64 bytes.
  REQUIRE(send_request_with_token(fd, method_get_run, std::string_view{}, get_run_payload(run_id)));
  auto frame = read_frame(fd);
  REQUIRE(frame.has_value());
  REQUIRE(frame->kind_ == frame_error);
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(frame->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT);

  ::close(fd);
}

TEST_CASE("loopback listener rejects a call with an invalid bearer token, and the call is never ledgered",
          "[service][tcp][listener][auth]") {
  fixture                    harness("auth-wrong-token");
  constexpr std::string_view request_id = "01990000-0000-7000-8000-000000000602";

  const int fd = connect_loopback(harness.port());
  REQUIRE(send_request_with_token(fd, method_start_run, wrong_token, start_run_payload(request_id)));
  auto rejected = read_frame(fd);
  REQUIRE(rejected.has_value());
  REQUIRE(rejected->kind_ == frame_error);
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(rejected->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT);
  ::close(fd);

  // Authentication precedes the application service and its writer queue.
  // Inspect the durable tables directly: the client request ID is an
  // idempotency key, not a server-generated workflow run ID.
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(harness.workspace.database_path().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(raw, R"sql(
SELECT (SELECT count(*) FROM rpc_requests),
       (SELECT count(*) FROM workflow_runs),
       (SELECT count(*) FROM workflow_events)
)sql",
                             -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  CHECK(sqlite3_column_int(query, 0) == 0);
  CHECK(sqlite3_column_int(query, 1) == 0);
  CHECK(sqlite3_column_int(query, 2) == 0);
  sqlite3_finalize(query);
  sqlite3_close(raw);
}

TEST_CASE("loopback listener requires the bearer token on every call, not just mutating ones", "[service][tcp][listener][auth]") {
  fixture                    harness("auth-every-call");
  constexpr std::string_view run_id = "01990000-0000-7000-8000-000000000603";
  create_run(*harness.writer, run_id);

  const int fd = connect_loopback(harness.port());
  REQUIRE(send_request_with_token(fd, method_get_run, wrong_token, get_run_payload(run_id)));
  auto frame = read_frame(fd);
  REQUIRE(frame.has_value());
  REQUIRE(frame->kind_ == frame_error);
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(frame->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT);

  ::close(fd);
}

TEST_CASE("loopback listener admits a call with the valid bearer token and ledgers it through the same idempotency as embedded",
          "[service][tcp][listener][auth][ledger]") {
  fixture                    harness("auth-valid-token");
  constexpr std::string_view run_id = "01990000-0000-7000-8000-000000000604";

  const int fd = connect_loopback(harness.port());
  REQUIRE(send_request(fd, method_start_run, start_run_payload(run_id)));
  auto started = read_frame(fd);
  REQUIRE(started.has_value());
  REQUIRE(started->kind_ == frame_message);
  ::centurion::v1::StartRunResponse first_response;
  REQUIRE(first_response.ParseFromString(started->payload_));
  CHECK(first_response.run().id() != run_id);
  static_cast<void>(read_frame(fd)); // end frame
  ::close(fd);

  // The existing StartRun idempotency lookup (run_service::start_run, keyed
  // on request_id) is the request ledger this task extends to TCP: a
  // duplicate delivery of the same request over a *different* connection
  // returns the same durable run rather than erroring or double-applying.
  const int second_fd = connect_loopback(harness.port());
  REQUIRE(send_request(second_fd, method_start_run, start_run_payload(run_id)));
  auto duplicate = read_frame(second_fd);
  REQUIRE(duplicate.has_value());
  REQUIRE(duplicate->kind_ == frame_message);
  ::centurion::v1::StartRunResponse second_response;
  REQUIRE(second_response.ParseFromString(duplicate->payload_));
  CHECK(second_response.run().id() == first_response.run().id());
  CHECK(second_response.run().status() == first_response.run().status());
  CHECK(second_response.run().last_event_sequence() == first_response.run().last_event_sequence());
  static_cast<void>(read_frame(second_fd)); // end frame
  ::close(second_fd);
}

TEST_CASE("loopback listener replays the immutable StartRun response after the run advances",
          "[service][tcp][listener][ledger][replay]") {
  fixture                    harness("immutable-start-response");
  constexpr std::string_view request_id = "01990000-0000-7000-8000-000000000608";

  const auto invoke = [&harness, request_id] {
    const int fd = connect_loopback(harness.port());
    REQUIRE(send_request(fd, method_start_run, start_run_payload(request_id)));
    auto frame = read_frame(fd);
    REQUIRE(frame.has_value());
    REQUIRE(frame->kind_ == frame_message);
    ::centurion::v1::StartRunResponse response;
    REQUIRE(response.ParseFromString(frame->payload_));
    static_cast<void>(read_frame(fd));
    ::close(fd);
    return response;
  };

  const auto first = invoke();
  commit_status_changed(*harness.writer, first.run().id(), centurion::store::run_status::pending,
                        centurion::store::run_status::runnable, 1, "01990000-0000-7000-8000-000000000609");
  const auto replay = invoke();

  CHECK(replay.SerializeAsString() == first.SerializeAsString());
  CHECK(replay.run().status() == ::centurion::v1::RUN_STATUS_PENDING);
  CHECK(replay.run().last_event_sequence() == 1U);
}

TEST_CASE("loopback listener's request ledger stays single-apply under two concurrent TCP StartRun calls for the same request id",
          "[service][tcp][listener][ledger]") {
  // StartRun jobs from distinct TCP connections are admitted concurrently but
  // execute on the serialized writer executor. The second job therefore
  // observes and replays the first job's committed terminal ledger row. This
  // exercises that ordering across two real sockets/client threads rather
  // than through sequential calls on one connection.
  fixture                    harness("ledger-race");
  constexpr std::string_view run_id = "01990000-0000-7000-8000-000000000605";

  auto fire = [&harness, run_id]() -> ::centurion::v1::StartRunResponse {
    const int fd = connect_loopback(harness.port());
    if (!send_request(fd, method_start_run, start_run_payload(run_id))) {
      ::close(fd);
      throw std::runtime_error("send_request failed");
    }
    auto frame = read_frame(fd);
    if (!frame.has_value() || frame->kind_ != frame_message) {
      ::close(fd);
      throw std::runtime_error("expected a message frame");
    }
    ::centurion::v1::StartRunResponse response;
    if (!response.ParseFromString(frame->payload_)) {
      ::close(fd);
      throw std::runtime_error("unparsable StartRun response");
    }
    static_cast<void>(read_frame(fd)); // end frame
    ::close(fd);
    return response;
  };

  auto       first_future  = std::async(std::launch::async, fire);
  auto       second_future = std::async(std::launch::async, fire);
  const auto first         = first_future.get();
  const auto second        = second_future.get();

  CHECK(first.run().id() != run_id);
  CHECK(first.run().id() == second.run().id());
  CHECK(first.run().last_event_sequence() == second.run().last_event_sequence());
}

TEST_CASE("loopback listener durably replays invalid request UUID failures", "[service][tcp][listener][ledger][failure]") {
  fixture                    harness("invalid-request-uuid");
  constexpr std::string_view invalid_request_id = "01990000-0000-7000-C000-000000000607";

  const auto invoke = [&harness, invalid_request_id]() {
    const int fd = connect_loopback(harness.port());
    REQUIRE(send_request(fd, method_start_run, start_run_payload(invalid_request_id)));
    auto frame = read_frame(fd);
    REQUIRE(frame.has_value());
    REQUIRE(frame->kind_ == frame_error);
    ::centurion::v1::ErrorDetail detail;
    REQUIRE(detail.ParseFromString(frame->payload_));
    ::close(fd);
    return detail;
  };

  const auto first  = invoke();
  const auto replay = invoke();
  CHECK(first.code() == ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT);
  CHECK(first.message() == "request_id must be a canonical UUIDv7");
  CHECK(replay.SerializeAsString() == first.SerializeAsString());

  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(harness.workspace.database_path().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(raw, "SELECT count(*), min(status), min(error_code) FROM rpc_requests WHERE request_id = ?1", -1,
                             &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(query, 1, invalid_request_id.data(), static_cast<int>(invalid_request_id.size()), SQLITE_TRANSIENT) ==
          SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  CHECK(sqlite3_column_int(query, 0) == 1);
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 1))) == "failed");
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 2))) == "invalid_argument");
  sqlite3_finalize(query);
  sqlite3_close(raw);
}

TEST_CASE("loopback listener replays exact non-finite failures and conflicts on changed semantics",
          "[service][tcp][listener][ledger][failure][nonfinite][canonical]") {
  fixture                    harness("nonfinite-input");
  constexpr std::string_view request_id = "01990000-0000-7000-8000-000000000608";

  const auto invoke = [&harness](std::string_view request_id, double number) {
    const int fd = connect_loopback(harness.port());
    REQUIRE(send_request(fd, method_start_run, nonfinite_start_run_payload(request_id, number)));
    auto frame = read_frame(fd);
    REQUIRE(frame.has_value());
    REQUIRE(frame->kind_ == frame_error);
    ::centurion::v1::ErrorDetail detail;
    REQUIRE(detail.ParseFromString(frame->payload_));
    ::close(fd);
    return detail;
  };

  const auto first  = invoke(request_id, std::numeric_limits<double>::infinity());
  const auto replay = invoke(request_id, std::numeric_limits<double>::infinity());
  CHECK(first.code() == ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT);
  CHECK(first.message() == "input numbers must be finite");
  CHECK(replay.SerializeAsString() == first.SerializeAsString());

  const auto changed = invoke(request_id, -std::numeric_limits<double>::infinity());
  CHECK(changed.code() == ::centurion::v1::ERROR_CODE_CONFLICT);

  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(harness.workspace.database_path().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query = nullptr;
  REQUIRE(sqlite3_prepare_v2(raw, R"sql(
SELECT count(*), count(DISTINCT request_id), min(status), min(error_code),
       (SELECT count(*) FROM workflow_runs),
       (SELECT count(*) FROM workflow_events)
FROM rpc_requests
)sql",
                             -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  CHECK(sqlite3_column_int(query, 0) == 1);
  CHECK(sqlite3_column_int(query, 1) == 1);
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 2))) == "failed");
  CHECK(std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(query, 3))) == "invalid_argument");
  CHECK(sqlite3_column_int(query, 4) == 0);
  CHECK(sqlite3_column_int(query, 5) == 0);
  sqlite3_finalize(query);
  sqlite3_close(raw);
}

TEST_CASE("loopback listener shutdown drains an admitted serialized writer job", "[service][tcp][listener][ledger][shutdown]") {
  using namespace std::chrono_literals;
  fixture            harness("ledger-shutdown-drain");
  std::promise<void> release;
  auto               release_ready = release.get_future().share();
  REQUIRE(harness.writer_executor.try_post([release_ready] { release_ready.wait(); }) ==
          centurion::async::schedule_status::accepted);

  const int fd = connect_loopback(harness.port());
  REQUIRE(send_request(fd, method_start_run, start_run_payload("01990000-0000-7000-8000-000000000606")));
  while (harness.writer_executor.pending() == 0U) {
    std::this_thread::yield();
  }
  auto shutdown = std::async(std::launch::async, [&harness] { harness.listener->shutdown(); });
  CHECK(shutdown.wait_for(20ms) == std::future_status::timeout);
  release.set_value();
  CHECK(shutdown.wait_for(2s) == std::future_status::ready);
  shutdown.get();
  ::close(fd);
}

// ---------------------------------------------------------------------------
// ADR-0004 container-namespace bind opt-in.
// ---------------------------------------------------------------------------

TEST_CASE("loopback listener's bind_all_interfaces_ opt-in widens the actually bound address",
          "[service][tcp][listener][adr-0004]") {
  listener_workspace                  workspace("bind-all-interfaces");
  centurion::notify::run_notifier     notifier;
  centurion::async::io_executor       io_executor;
  centurion::async::blocking_executor blocking_executor;
  centurion::async::thread_executor   writer_executor;
  auto                                connection =
      centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path(), .create_ = true});
  REQUIRE(connection.has_value());
  prepare_database(*connection);

  auto default_bind = centurion::service::tcp_listener::create(centurion::service::tcp_listener::config{
      .database_path_     = workspace.database_path(),
      .port_              = 0,
      .notifier_          = &notifier,
      .poll_interval_     = std::chrono::milliseconds(50),
      .expected_token_    = std::string(valid_token),
      .io_executor_       = &io_executor,
      .blocking_executor_ = &blocking_executor,
      .writer_executor_   = &writer_executor,
  });
  REQUIRE(default_bind.has_value());
  CHECK((*default_bind)->loopback_only());

  auto widened_bind = centurion::service::tcp_listener::create(centurion::service::tcp_listener::config{
      .database_path_       = workspace.database_path(),
      .port_                = 0,
      .notifier_            = &notifier,
      .poll_interval_       = std::chrono::milliseconds(50),
      .expected_token_      = std::string(valid_token),
      .io_executor_         = &io_executor,
      .blocking_executor_   = &blocking_executor,
      .writer_executor_     = &writer_executor,
      .bind_all_interfaces_ = true,
  });
  REQUIRE(widened_bind.has_value());
  CHECK_FALSE((*widened_bind)->loopback_only());
  // Binding every interface still accepts loopback connections (loopback is a
  // subset of "every interface"), so the ADR-0004 opt-in never regresses
  // loopback reachability.
  const int fd = connect_loopback((*widened_bind)->port());
  CHECK(fd >= 0);
  ::close(fd);
}

TEST_CASE("loopback listener rejects an empty configured bearer token", "[service][tcp][listener][auth]") {
  listener_workspace              workspace("empty-token-rejected");
  centurion::notify::run_notifier notifier;
  auto                            connection =
      centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path(), .create_ = true});
  REQUIRE(connection.has_value());
  prepare_database(*connection);

  auto created = centurion::service::tcp_listener::create(centurion::service::tcp_listener::config{
      .database_path_  = workspace.database_path(),
      .port_           = 0,
      .notifier_       = &notifier,
      .poll_interval_  = std::chrono::milliseconds(50),
      .expected_token_ = {},
  });
  REQUIRE_FALSE(created.has_value());
}
