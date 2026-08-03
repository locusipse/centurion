/**
 * @file
 * @brief Verifies owner-local Unix gRPC listener lifecycle and semantics.
 *
 * The scenarios exercise socket permissions and cleanup, explicit local identity, supported service parity, watches,
 * resource limits, cancellation, restart, and rejection of unsafe filesystem state.
 */

// Scenario 1967 — "Happy path: a local Unix socket authenticates an explicit
// principal" (task 5292, ADR-0032 "Transport parity, identity, and secure
// configuration" + "gRPC completion and shutdown ownership" + decision 835).
//
// This harness drives a real gRPC client stub over an owner-only Unix-domain
// socket against the async `unix_listener`, and asserts the four properties the
// task owns:
//
//   * the daemon creates an owner-only socket beneath an owner-only directory,
//     maps the configured local identity to exactly one authenticated principal,
//     and serves the canonical StartRun / GetRun / WatchRun operations;
//   * bind-time stale-socket recovery (decision 835): a leftover socket whose
//     peer no longer answers is unlinked and rebound cleanly — the restart-after-
//     unclean-exit case;
//   * reject-second-daemon: with a live listener answering on the path, a second
//     bind FAILS rather than stomping the first;
//   * owner-only enforcement: an overly-permissive parent directory, or a
//     foreign/non-socket path, fails before readiness (never replacing it).
//
// The explicit-principal mapping is proved structurally: the request-ledger is
// scoped by principal, so a StartRun admitted over the socket replays under the
// *same* mapped principal and creates a *distinct* run under any other — filesystem
// access to the socket is not identity. Every path routes through the ONE shared
// `centurion::service::dispatch_*` boundary onto the ONE owning `run_service`, so
// the Unix transport is a compatibility adapter over the one authority.

#include "embedded_reference.hpp"
#include "local_reference.hpp"
#include "rpc_dispatch.hpp"
#include "run_service.hpp"
#include "unix_listener.hpp"

#include <catch2/catch_test_macros.hpp>

import centurion.async;
import centurion.store;

#include "centurion/v1/run.grpc.pb.h"

#include <atomic>
#include <centurion/v1/common.pb.h>
#include <centurion/v1/run.pb.h>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <google/protobuf/util/message_differencer.h>
#include <grpcpp/create_channel.h>
#include <grpcpp/grpcpp.h>
#include <memory>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace {

namespace cs      = centurion::service;
namespace cstore  = centurion::store;
namespace casync  = centurion::async;
namespace cdaemon = centurion::daemon;

using ::google::protobuf::util::MessageDifferencer;

constexpr std::string_view definition_id    = "01990000-0000-7000-8000-0000000000e1";
constexpr std::string_view stream_run_id    = "01990000-0000-7000-8000-0000000000e2";
constexpr std::string_view stream_run_ev    = "01990000-0000-7000-8000-0000000000e0";
constexpr std::string_view mapped_principal = "local-owner";

auto next_counter() -> unsigned {
  static std::atomic<unsigned> counter{0};
  return counter.fetch_add(1, std::memory_order_relaxed);
}

// A writer queue that refuses every admission. This proves the Unix listener's
// own dispatch coroutine does not fall back to an independently opened SQLite
// connection when its serialized writer queue is saturated. The in-process
// test covers that adapter's distinct coroutine; Unix has a separate listener
// implementation and therefore needs this transport-specific parity check.
class saturated_executor final : public casync::executor {
  std::atomic<std::size_t> _posts{0};

public:
  [[nodiscard]] auto posts() const -> std::size_t {
    return _posts.load(std::memory_order_acquire);
  }

  auto try_post(casync::work_item) -> casync::schedule_status override {
    _posts.fetch_add(1, std::memory_order_acq_rel);
    return casync::schedule_status::saturated;
  }

  auto try_post_at(std::chrono::steady_clock::time_point, casync::work_item)
      -> std::expected<casync::timer_registration, casync::schedule_status> override {
    return std::unexpected(casync::schedule_status::saturated);
  }

  [[nodiscard]] auto now() const -> std::chrono::steady_clock::time_point override {
    return std::chrono::steady_clock::now();
  }

  auto run_one() -> bool override {
    return false;
  }
};

// A short owner-only runtime directory under /tmp. macOS $TMPDIR paths are long
// enough to overflow the ~104-byte sun_path limit once the socket name is
// appended, so the socket lives under a deliberately short /tmp prefix.
struct temp_runtime {
  std::filesystem::path dir;

  temp_runtime() : dir(std::filesystem::path("/tmp") / std::format("cu-{}-{}", ::getpid(), next_counter())) {
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
  }

  ~temp_runtime() {
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
  }

  [[nodiscard]] auto socket() const -> std::filesystem::path {
    return dir / "centuriond-v1.sock";
  }

  temp_runtime(const temp_runtime&)                    = delete;
  auto operator=(const temp_runtime&) -> temp_runtime& = delete;
};

auto fixed_time() -> cstore::timestamp {
  return cstore::timestamp(std::chrono::milliseconds(1'750'000'000'123));
}

auto message_equal(const ::google::protobuf::Message& lhs, const ::google::protobuf::Message& rhs) -> bool {
  return MessageDifferencer::Equals(lhs, rhs);
}

auto migrate(cstore::database& connection) -> void {
  auto migrations = cstore::migrator::load(CENTURION_MIGRATIONS);
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
}

// Query the closed listener's database through an independent read-only handle.
// The saturation case has one seeded run, so the caller can prove no StartRun
// mutation escaped the rejected writer-queue admission.
auto scalar(const std::filesystem::path& path, std::string_view sql) -> std::int64_t {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement{};
  REQUIRE(sqlite3_prepare_v2(connection, sql.data(), static_cast<int>(sql.size()), &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto result = sqlite3_column_int64(statement, 0);
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return result;
}

auto start_run_ledger_count(const std::filesystem::path& path, std::string_view request_id) -> std::int64_t {
  constexpr std::string_view sql = R"sql(
SELECT count(*)
FROM rpc_requests
WHERE principal = ?1
  AND request_id = ?2
  AND service = 'centurion.v1.RunService'
  AND method = 'StartRun';
)sql";

  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement{};
  REQUIRE(sqlite3_prepare_v2(connection, sql.data(), static_cast<int>(sql.size()), &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_bind_text(statement, 1, mapped_principal.data(), static_cast<int>(mapped_principal.size()), SQLITE_TRANSIENT) ==
          SQLITE_OK);
  REQUIRE(sqlite3_bind_text(statement, 2, request_id.data(), static_cast<int>(request_id.size()), SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto result = sqlite3_column_int64(statement, 0);
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return result;
}

auto insert_definition(cstore::workflow_repository& repository) -> void {
  auto inserted = repository.insert_definition(cstore::workflow_definition{
      .id_                    = std::string(definition_id),
      .name_                  = "grpc-unix",
      .version_               = 1,
      .source_                = "return workflow.complete({ ok = true })\n",
      .source_sha256_         = std::string(64, 'd'),
      .lua_version_           = "5.5",
      .engine_version_        = "1",
      .capabilities_json_     = "{}",
      .default_policy_json_   = "{}",
      .origin_                = cstore::workflow_origin::builtin,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = fixed_time(),
  });
  INFO((inserted.has_value() ? std::string_view{} : inserted.error().message()));
  REQUIRE(inserted.has_value());
}

auto create_run(cstore::workflow_repository& repository, std::string_view run_id, std::string_view event_id) -> void {
  auto created = repository.create_run(cstore::new_workflow_run{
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
      .event_id_              = std::string(event_id),
      .correlation_id_        = std::string(run_id),
      .started_payload_json_  = "{}",
      .created_at_            = fixed_time(),
  });
  INFO((created.has_value() ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());
}

auto commit_status_changed(cstore::workflow_repository& repository, std::string_view run_id, cstore::run_status from,
                           cstore::run_status to, std::uint64_t expected_seq, std::string_view event_id) -> void {
  auto result = repository.transition_run(cstore::run_transition{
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

auto commit_completed(cstore::workflow_repository& repository, std::string_view run_id, std::uint64_t expected_seq,
                      std::string_view event_id) -> void {
  auto result = repository.transition_run(cstore::run_transition{
      .run_id_             = std::string(run_id),
      .expected_status_    = cstore::run_status::running,
      .expected_sequence_  = expected_seq,
      .target_status_      = cstore::run_status::completed,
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
  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
}

auto commit_completed_with_large_result(cstore::workflow_repository& repository, std::string_view run_id,
                                        std::uint64_t expected_seq, std::string_view event_id) -> void {
  const std::string payload = std::format(R"json({{"result":{{"blob":"{}"}}}})json", std::string(1'048'576U, 'x'));
  auto              result  = repository.transition_run(cstore::run_transition{
      .run_id_             = std::string(run_id),
      .expected_status_    = cstore::run_status::running,
      .expected_sequence_  = expected_seq,
      .target_status_      = cstore::run_status::completed,
      .result_json_        = R"json({"ok":true})json",
      .error_json_         = std::nullopt,
      .event_id_           = std::string(event_id),
      .event_type_         = "workflow.completed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = std::string(run_id),
      .payload_json_       = payload,
      .created_at_         = fixed_time() + std::chrono::milliseconds(static_cast<int>(expected_seq) + 10),
  });
  INFO((result.has_value() ? std::string_view{} : result.error().message()));
  REQUIRE(result.has_value());
}

auto make_start_request(std::string request_id) -> cs::start_run_request {
  cs::start_run_request request;
  request.set_request_id(std::move(request_id));
  request.set_workflow_definition_id(std::string(definition_id));
  (*request.mutable_input()->mutable_fields())["goal"].set_string_value("unix");
  request.set_auto_resume(true);
  return request;
}

// Seed a migrated database with one definition and one completed run with an
// ordered event history for the stream scenario.
auto seed_database(const std::filesystem::path& database_path) -> void {
  auto database = cstore::database::open(cstore::options{.path_ = database_path, .create_ = true});
  REQUIRE(database.has_value());
  migrate(*database);
  cstore::workflow_repository repository(*database);
  insert_definition(repository);
  create_run(repository, stream_run_id, stream_run_ev);
  commit_status_changed(repository, stream_run_id, cstore::run_status::pending, cstore::run_status::runnable, 1,
                        "01990000-0000-7000-8000-0000000000e3");
  commit_status_changed(repository, stream_run_id, cstore::run_status::runnable, cstore::run_status::running, 2,
                        "01990000-0000-7000-8000-0000000000e4");
  commit_completed(repository, stream_run_id, 3, "01990000-0000-7000-8000-0000000000e5");
}

// Create a stale socket file: a bound AF_UNIX socket that is closed without any
// listener, so a subsequent connect() is refused. This is exactly what an
// unclean daemon exit leaves behind on the version-fixed socket path.
auto leave_stale_socket(const std::filesystem::path& path) -> void {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  REQUIRE(fd >= 0);
  ::sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto& native = path.native();
  REQUIRE(native.size() < sizeof(address.sun_path));
  std::memcpy(address.sun_path, native.c_str(), native.size());
  REQUIRE(::bind(fd, reinterpret_cast<::sockaddr*>(&address), sizeof(address)) == 0);
  ::close(fd); // no listen()/accept(): the file remains but nobody answers
  REQUIRE(std::filesystem::exists(path));
}

// The whole harness: one migrated database, one running Unix listener, and a
// synchronous client stub over a real `unix:` channel. Declaration order fixes a
// safe teardown: the stub/channel are released before the listener shuts down,
// and the listener shuts down (joining every gRPC-owned thread) before its
// executors.
struct listener_harness {
  temp_runtime                                       runtime;
  std::filesystem::path                              database_path;
  casync::io_executor                                io;
  casync::blocking_executor                          blocking;
  casync::thread_executor                            writer; // serialized writer queue; outlives the listener's shutdown
  std::unique_ptr<cdaemon::unix_listener>            listener;
  std::shared_ptr<grpc::Channel>                     channel;
  std::unique_ptr<::centurion::v1::RunService::Stub> stub;

  listener_harness() : database_path(runtime.dir / "state.db") {
    seed_database(database_path);
    auto created = cdaemon::unix_listener::create({
        .socket_            = runtime.socket(),
        .principal_         = std::string(mapped_principal),
        .scopes_            = {"centurion.local.v1"},
        .database_path_     = database_path,
        .io_executor_       = &io,
        .blocking_executor_ = &blocking,
        .writer_executor_   = &writer,
    });
    INFO((created.has_value() ? std::string{} : created.error()));
    REQUIRE(created.has_value());
    listener = std::move(*created);
    channel  = grpc::CreateChannel(std::format("unix:{}", listener->socket_path().string()), grpc::InsecureChannelCredentials());
    stub     = ::centurion::v1::RunService::NewStub(channel);
  }

  ~listener_harness() {
    stub.reset();
    channel.reset();
    listener.reset();
  }

  listener_harness(const listener_harness&)                    = delete;
  auto operator=(const listener_harness&) -> listener_harness& = delete;
};

auto socket_is_owner_only(const std::filesystem::path& socket) -> bool {
  struct stat metadata{};
  if (::lstat(socket.c_str(), &metadata) != 0) {
    return false;
  }
  return S_ISSOCK(metadata.st_mode) && metadata.st_uid == ::geteuid() && (metadata.st_mode & 0077) == 0;
}

// Bind AND listen a real AF_UNIX socket, keeping the fd open so a peer connect()
// succeeds: a live socket, exactly as a competing daemon that won a bind race
// would own. Returns the listening fd for the caller to close.
auto open_live_socket(const std::filesystem::path& path) -> int {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  REQUIRE(fd >= 0);
  ::sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto& native = path.native();
  REQUIRE(native.size() < sizeof(address.sun_path));
  std::memcpy(address.sun_path, native.c_str(), native.size());
  REQUIRE(::bind(fd, reinterpret_cast<::sockaddr*>(&address), sizeof(address)) == 0);
  REQUIRE(::listen(fd, 1) == 0);
  return fd;
}

auto path_is_socket(const std::filesystem::path& path) -> bool {
  struct stat metadata{};
  return ::lstat(path.c_str(), &metadata) == 0 && S_ISSOCK(metadata.st_mode);
}

} // namespace

TEST_CASE("unix listener serves canonical operations under the explicit mapped principal", "[grpc][unix][happy]") {
  listener_harness harness;

  // The socket the daemon created is owner-only beneath an owner-only directory.
  CHECK(socket_is_owner_only(harness.listener->socket_path()));

  const auto request = make_start_request("01990000-0000-7000-8000-000000000a01");

  grpc::ClientContext               context;
  ::centurion::v1::StartRunResponse grpc_response;
  const auto                        status = harness.stub->StartRun(&context, request, &grpc_response);
  INFO(status.error_message());
  REQUIRE(status.ok());
  const auto run_id = grpc_response.run().id();
  CHECK_FALSE(run_id.empty());

  // GetRun over the same socket returns the run the mapped principal created.
  ::centurion::v1::GetRunRequest get;
  get.set_run_id(run_id);
  grpc::ClientContext             get_context;
  ::centurion::v1::GetRunResponse got;
  const auto                      get_status = harness.stub->GetRun(&get_context, get, &got);
  INFO(get_status.error_message());
  REQUIRE(get_status.ok());
  CHECK(got.run().id() == run_id);

  SECTION("the socket authenticated the configured principal, not filesystem access") {
    // The request-ledger is scoped by principal: replaying the identical request
    // id under the SAME mapped principal returns the SAME durable run...
    const std::vector<std::string> scopes{"centurion.local.v1"};
    auto                           replay = cdaemon::local_start_run(harness.database_path, request, mapped_principal, scopes);
    REQUIRE(replay.has_value());
    CHECK(replay->run().id() == run_id);

    // ...while the trusted embedded principal (a different identity) creates a
    // DISTINCT run for the same request id. The socket therefore mapped exactly
    // the configured `local-owner`, proving fs access is not the identity.
    auto other = cdaemon::embedded_start_run(harness.database_path, request);
    REQUIRE(other.has_value());
    CHECK(other->run().id() != run_id);
  }
}

TEST_CASE("unix adapter rejects malformed unauthorized cancelled and expired calls without mutation",
          "[grpc][unix][parity][negative]") {
  listener_harness harness;
  const auto       runs_before = scalar(harness.database_path, "SELECT count(*) FROM workflow_runs;");

  SECTION("malformed authenticated mutation") {
    grpc::ClientContext               context;
    ::centurion::v1::StartRunResponse response;
    const auto status = harness.stub->StartRun(&context, make_start_request(""), &response);
    CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(response.run().id().empty());
  }

  SECTION("authorization precedes malformed mutation parsing") {
    const std::vector<std::string> observe_only{"run.observe"};
    const auto denied = cdaemon::local_start_run(harness.database_path, make_start_request(""), mapped_principal, observe_only);
    REQUIRE_FALSE(denied.has_value());
    CHECK(denied.error().code() == cs::error_code::permission_denied);
  }

  SECTION("expired deadline") {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() - std::chrono::seconds(1));
    ::centurion::v1::StartRunResponse response;
    const auto status = harness.stub->StartRun(
        &context, make_start_request("01990000-0000-7000-8000-000000000a03"), &response);
    CHECK(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED);
    CHECK(response.run().id().empty());
  }

  SECTION("pre-cancelled stream") {
    ::centurion::v1::WatchRunRequest request;
    request.set_run_id(std::string(stream_run_id));
    grpc::ClientContext context;
    context.TryCancel();
    auto reader = harness.stub->WatchRun(&context, request);
    ::centurion::v1::WatchRunResponse response;
    CHECK_FALSE(reader->Read(&response));
    CHECK(reader->Finish().error_code() == grpc::StatusCode::CANCELLED);
  }

  CHECK(scalar(harness.database_path, "SELECT count(*) FROM workflow_runs;") == runs_before);
}

TEST_CASE("unix adapter reconnect replays one mutation outcome after listener restart",
          "[grpc][unix][parity][reconnect][replay]") {
  listener_harness harness;
  const auto request = make_start_request("01990000-0000-7000-8000-000000000a04");
  grpc::ClientContext first_context;
  ::centurion::v1::StartRunResponse first;
  REQUIRE(harness.stub->StartRun(&first_context, request, &first).ok());

  harness.stub.reset();
  harness.channel.reset();
  harness.listener.reset();
  auto restarted = cdaemon::unix_listener::create({
      .socket_ = harness.runtime.socket(), .principal_ = std::string(mapped_principal), .scopes_ = {"centurion.local.v1"},
      .database_path_ = harness.database_path, .io_executor_ = &harness.io, .blocking_executor_ = &harness.blocking,
      .writer_executor_ = &harness.writer});
  REQUIRE(restarted.has_value());
  harness.listener = std::move(*restarted);
  harness.channel = grpc::CreateChannel(std::format("unix:{}", harness.listener->socket_path().string()),
                                        grpc::InsecureChannelCredentials());
  harness.stub = ::centurion::v1::RunService::NewStub(harness.channel);

  grpc::ClientContext replay_context;
  ::centurion::v1::StartRunResponse replay;
  REQUIRE(harness.stub->StartRun(&replay_context, request, &replay).ok());
  CHECK(message_equal(first, replay));
}

TEST_CASE("unix listener fails a StartRun with resource exhaustion when the serialized writer queue is saturated",
          "[grpc][unix][writer-queue]") {
  // This is deliberately not a copy of the in-process test: Unix owns a
  // separate listener-local blocking_invoke coroutine. A rejected writer post
  // must return the canonical error, not run local_start_run off-queue and
  // commit through a fresh SQLite connection.
  temp_runtime runtime;
  const auto   database_path = runtime.dir / "state.db";
  seed_database(database_path);

  casync::io_executor       io;
  casync::blocking_executor blocking;
  saturated_executor        writer;
  auto                      created = cdaemon::unix_listener::create({
      .socket_            = runtime.socket(),
      .principal_         = std::string(mapped_principal),
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
  });
  INFO((created.has_value() ? std::string{} : created.error()));
  REQUIRE(created.has_value());
  auto listener = std::move(*created);
  auto channel =
      grpc::CreateChannel(std::format("unix:{}", listener->socket_path().string()), grpc::InsecureChannelCredentials());
  auto stub = ::centurion::v1::RunService::NewStub(channel);

  grpc::ClientContext               context;
  ::centurion::v1::StartRunResponse response;
  constexpr std::string_view        request_id = "01990000-0000-7000-8000-000000000a02";
  const auto                        status     = stub->StartRun(&context, make_start_request(std::string(request_id)), &response);

  REQUIRE_FALSE(status.ok());
  CHECK(status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED);
  CHECK(writer.posts() == 1);
  CHECK(response.run().id().empty());
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(status.error_details()));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_RESOURCE_EXHAUSTED);

  stub.reset();
  channel.reset();
  listener.reset();

  // Read only after the listener has joined its gRPC-owned threads. The seeded
  // database contains exactly one run, and rejected admission must leave no
  // ledger row for this authenticated StartRun identity.
  CHECK(scalar(database_path, "SELECT count(*) FROM workflow_runs;") == 1);
  CHECK(start_run_ledger_count(database_path, request_id) == 0);
}

TEST_CASE("unix listener replays a stream in order under the mapped principal", "[grpc][unix][happy]") {
  listener_harness harness;

  ::centurion::v1::WatchRunRequest request;
  request.set_run_id(std::string(stream_run_id));
  request.set_after_sequence(0);
  request.set_replay_only(true);

  const std::vector<std::string> scopes{"centurion.local.v1"};
  auto                           embedded = cdaemon::local_watch_run(harness.database_path, request, mapped_principal, scopes);
  REQUIRE(embedded.has_value());
  REQUIRE_FALSE(embedded->empty());

  grpc::ClientContext                            context;
  auto                                           reader = harness.stub->WatchRun(&context, request);
  std::vector<::centurion::v1::WatchRunResponse> streamed;
  ::centurion::v1::WatchRunResponse              message;
  while (reader->Read(&message)) {
    streamed.push_back(message);
  }
  const auto status = reader->Finish();
  INFO(status.error_message());
  REQUIRE(status.ok());

  REQUIRE(streamed.size() == embedded->size());
  std::uint64_t previous = 0;
  for (std::size_t index = 0; index < streamed.size(); ++index) {
    CHECK(message_equal((*embedded)[index], streamed[index]));
    const auto sequence = streamed[index].event().sequence();
    CHECK(sequence > previous);
    previous = sequence;
  }
}

TEST_CASE("unix WatchRun gates cursor-stable keepalives behind the additive request opt-in",
          "[grpc][unix][keepalive][compatibility]") {
  using namespace std::chrono_literals;
  listener_harness           harness;
  constexpr std::string_view idle_run_id = "01990000-0000-7000-8000-0000000004d1";
  auto                       database = cstore::database::open(cstore::options{.path_ = harness.database_path, .create_ = false});
  REQUIRE(database.has_value());
  cstore::workflow_repository repository(*database);
  create_run(repository, idle_run_id, "01990000-0000-7000-8000-0000000004d2");

  ::centurion::v1::WatchRunRequest modern;
  modern.set_run_id(std::string(idle_run_id));
  modern.set_include_keepalives(true);
  grpc::ClientContext modern_context;
  modern_context.set_deadline(std::chrono::system_clock::now() + 2s);
  auto                              modern_reader = harness.stub->WatchRun(&modern_context, modern);
  ::centurion::v1::WatchRunResponse response;
  REQUIRE(modern_reader->Read(&response));
  REQUIRE(response.has_event());
  CHECK(response.event().sequence() == 1U);
  response.Clear();
  REQUIRE(modern_reader->Read(&response));
  CHECK_FALSE(response.has_event());
  REQUIRE(response.has_keepalive());
  CHECK(response.keepalive().last_sequence() == 1U);
  modern_context.TryCancel();
  CHECK(modern_reader->Finish().error_code() == grpc::StatusCode::CANCELLED);

  ::centurion::v1::WatchRunRequest legacy;
  legacy.set_run_id(std::string(idle_run_id));
  legacy.set_after_sequence(1U);
  grpc::ClientContext legacy_context;
  legacy_context.set_deadline(std::chrono::system_clock::now() + 600ms);
  auto legacy_reader = harness.stub->WatchRun(&legacy_context, legacy);
  response.Clear();
  CHECK_FALSE(legacy_reader->Read(&response));
  CHECK_FALSE(response.has_event());
  CHECK_FALSE(response.has_keepalive());
  CHECK(legacy_reader->Finish().error_code() == grpc::StatusCode::DEADLINE_EXCEEDED);

  ::centurion::v1::WatchRunRequest terminal;
  terminal.set_run_id(std::string(stream_run_id));
  terminal.set_include_keepalives(true);
  grpc::ClientContext terminal_context;
  terminal_context.set_deadline(std::chrono::system_clock::now() + 2s);
  auto        terminal_reader = harness.stub->WatchRun(&terminal_context, terminal);
  std::size_t terminal_events = 0U;
  while (terminal_reader->Read(&response)) {
    CHECK(response.has_event());
    CHECK_FALSE(response.has_keepalive());
    ++terminal_events;
  }
  CHECK(terminal_reader->Finish().ok());
  CHECK(terminal_events == 4U);
  CHECK(scalar(harness.database_path,
               "SELECT count(*) FROM workflow_events WHERE run_id = '01990000-0000-7000-8000-0000000004d1';") == 1);
}

TEST_CASE("local WatchRun records one internal audit outcome for a non-resumable oversized replay item",
          "[grpc][unix][parity][audit][adr-0034]") {
  listener_harness           harness;
  constexpr std::string_view oversized_run_id = "01990000-0000-7000-8000-0000000000ea";
  {
    auto database = cstore::database::open(cstore::options{.path_ = harness.database_path, .create_ = false});
    REQUIRE(database.has_value());
    cstore::workflow_repository repository(*database);
    create_run(repository, oversized_run_id, "01990000-0000-7000-8000-0000000000eb");
    commit_status_changed(repository, oversized_run_id, cstore::run_status::pending, cstore::run_status::runnable, 1,
                          "01990000-0000-7000-8000-0000000000ec");
    commit_status_changed(repository, oversized_run_id, cstore::run_status::runnable, cstore::run_status::running, 2,
                          "01990000-0000-7000-8000-0000000000ed");
    commit_completed_with_large_result(repository, oversized_run_id, 3, "01990000-0000-7000-8000-0000000000ee");
  }

  cs::watch_run_request request;
  request.set_run_id(std::string(oversized_run_id));
  request.set_replay_only(true);
  const std::vector<std::string> scopes{"centurion.local.v1"};
  auto                           local = cdaemon::local_watch_run(harness.database_path, request, mapped_principal, scopes);
  REQUIRE_FALSE(local.has_value());
  CHECK(local.error().code() == cs::error_code::internal);
  ::centurion::v1::StreamCursorDetail cursor;
  REQUIRE(local.error().detail().details_size() == 1);
  REQUIRE(local.error().detail().details(0).UnpackTo(&cursor));
  CHECK(cursor.stream() == "centurion.v1.RunService.WatchRun");
  CHECK(cursor.last_safe_sequence() == 3U);

  auto database = cstore::database::open(cstore::options{.path_ = harness.database_path, .create_ = false});
  REQUIRE(database.has_value());
  cstore::rpc_audit_repository audit(*database);
  auto                         entries = audit.entries();
  REQUIRE(entries.has_value());
  REQUIRE(entries->size() == 1U);
  CHECK(entries->front().transport_ == cstore::rpc_audit_transport::unix);
  CHECK(entries->front().status_code_ == "internal");
}

TEST_CASE("unix listener recovers a stale socket left by an unclean exit", "[grpc][unix][recovery]") {
  temp_runtime runtime;
  const auto   socket = runtime.socket();
  leave_stale_socket(socket);

  const auto database_path = runtime.dir / "state.db";
  seed_database(database_path);

  casync::io_executor       io;
  casync::blocking_executor blocking;
  casync::thread_executor   writer;
  auto                      created = cdaemon::unix_listener::create({
      .socket_            = socket,
      .principal_         = std::string(mapped_principal),
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
  });
  // The leftover stale socket was unlinked and the listener rebound cleanly with
  // no operator intervention.
  INFO((created.has_value() ? std::string{} : created.error()));
  REQUIRE(created.has_value());
  CHECK(socket_is_owner_only((*created)->socket_path()));

  auto                channel = grpc::CreateChannel(std::format("unix:{}", socket.string()), grpc::InsecureChannelCredentials());
  auto                stub    = ::centurion::v1::RunService::NewStub(channel);
  const auto          request = make_start_request("01990000-0000-7000-8000-000000000b01");
  grpc::ClientContext context;
  ::centurion::v1::StartRunResponse response;
  const auto                        status = stub->StartRun(&context, request, &response);
  INFO(status.error_message());
  CHECK(status.ok());

  stub.reset();
  channel.reset();
  created->reset();
}

TEST_CASE("unix listener refuses to stomp a second daemon on the same socket", "[grpc][unix][recovery]") {
  listener_harness first; // a live listener answering on the path

  casync::io_executor       io;
  casync::blocking_executor blocking;
  casync::thread_executor   writer;
  auto                      second = cdaemon::unix_listener::create({
      .socket_            = first.listener->socket_path(),
      .principal_         = std::string(mapped_principal),
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = first.database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
  });
  REQUIRE_FALSE(second.has_value());
  CHECK(second.error().find("another daemon instance") != std::string::npos);

  // The first listener was not stomped: it still serves.
  const auto                        request = make_start_request("01990000-0000-7000-8000-000000000c01");
  grpc::ClientContext               context;
  ::centurion::v1::StartRunResponse response;
  const auto                        status = first.stub->StartRun(&context, request, &response);
  INFO(status.error_message());
  CHECK(status.ok());
}

TEST_CASE("unix listener rejects an overly-permissive parent directory before readiness", "[grpc][unix][owner-only]") {
  temp_runtime runtime;
  // Widen the runtime directory to group/world access: an unsafe parent.
  std::filesystem::permissions(runtime.dir, std::filesystem::perms::all, std::filesystem::perm_options::replace);

  const auto database_path = runtime.dir / "state.db";
  seed_database(database_path);

  casync::io_executor       io;
  casync::blocking_executor blocking;
  casync::thread_executor   writer;
  auto                      created = cdaemon::unix_listener::create({
      .socket_            = runtime.socket(),
      .principal_         = std::string(mapped_principal),
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
  });
  REQUIRE_FALSE(created.has_value());
  CHECK(created.error().find("mode 0700") != std::string::npos);
  // Nothing was bound.
  CHECK_FALSE(std::filesystem::exists(runtime.socket()));
}

TEST_CASE("unix listener refuses to replace a non-socket file at its path", "[grpc][unix][owner-only]") {
  temp_runtime runtime;
  const auto   socket = runtime.socket();
  {
    std::ofstream intruder(socket);
    intruder << "not a socket";
  }
  REQUIRE(std::filesystem::is_regular_file(socket));

  const auto database_path = runtime.dir / "state.db";
  seed_database(database_path);

  casync::io_executor       io;
  casync::blocking_executor blocking;
  casync::thread_executor   writer;
  auto                      created = cdaemon::unix_listener::create({
      .socket_            = socket,
      .principal_         = std::string(mapped_principal),
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
  });
  REQUIRE_FALSE(created.has_value());
  CHECK(created.error().find("non-socket") != std::string::npos);
  // The foreign file was left untouched, never stomped.
  CHECK(std::filesystem::is_regular_file(socket));
}

TEST_CASE("bind-failure cleanup never unlinks a foreign live socket but clears a stale one", "[grpc][unix][recovery]") {
  // Task 5504: on a failed bind this process owns no live socket at the path.
  // The failure-path cleanup must remove only a stale/own-dead socket, never a
  // competing daemon's now-live socket won in the decision-835 bind-race window.
  SECTION("a live foreign socket is left in place") {
    temp_runtime runtime;
    const auto   socket = runtime.socket();
    const int    live   = open_live_socket(socket);

    // A losing binder's cleanup runs against the winner's live socket: it must
    // NOT be removed — the socket file is left in place for the live owner.
    CHECK_FALSE(cdaemon::unlink_socket_after_failed_bind(socket));
    CHECK(path_is_socket(socket));

    ::close(live);
  }

  SECTION("a stale socket left by this process is cleared") {
    temp_runtime runtime;
    const auto   socket = runtime.socket();
    leave_stale_socket(socket); // bound then closed: file present, nobody answers

    CHECK(cdaemon::unlink_socket_after_failed_bind(socket));
    CHECK_FALSE(std::filesystem::exists(socket));
  }

  SECTION("an absent path is a no-op") {
    temp_runtime runtime;
    CHECK_FALSE(cdaemon::unlink_socket_after_failed_bind(runtime.socket()));
  }
}

TEST_CASE("unix listener requires an explicit non-empty principal mapping", "[grpc][unix][owner-only]") {
  temp_runtime runtime;
  const auto   database_path = runtime.dir / "state.db";
  seed_database(database_path);

  casync::io_executor       io;
  casync::blocking_executor blocking;
  casync::thread_executor   writer;

  auto missing_principal = cdaemon::unix_listener::create({
      .socket_            = runtime.socket(),
      .principal_         = "",
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
  });
  REQUIRE_FALSE(missing_principal.has_value());
  CHECK(missing_principal.error().find("principal") != std::string::npos);

  auto missing_scopes = cdaemon::unix_listener::create({
      .socket_            = runtime.socket(),
      .principal_         = std::string(mapped_principal),
      .scopes_            = {},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
  });
  REQUIRE_FALSE(missing_scopes.has_value());
  CHECK(missing_scopes.error().find("scope") != std::string::npos);
}
