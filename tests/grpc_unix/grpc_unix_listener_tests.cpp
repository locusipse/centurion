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

#include "console_engine.hpp"
#include "embedded_reference.hpp"
#include "local_reference.hpp"
#include "rpc_dispatch.hpp"
#include "run_service.hpp"
#include "unix_listener.hpp"

#include <catch2/catch_test_macros.hpp>

import centurion.async;
import centurion.daemon.model;
import centurion.runtime.policy;
import centurion.store;

#include "centurion/v1/console.grpc.pb.h"
#include "centurion/v1/run.grpc.pb.h"

#include <algorithm>
#include <atomic>
#include <centurion/v1/common.pb.h>
#include <centurion/v1/console.pb.h>
#include <centurion/v1/model.pb.h>
#include <centurion/v1/run.pb.h>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <google/protobuf/util/message_differencer.h>
#include <grpcpp/create_channel.h>
#include <grpcpp/grpcpp.h>
#include <memory>
#include <optional>
#include <ranges>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <system_error>
#include <thread>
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

auto default_admission_snapshots() -> std::pair<std::string, std::string> {
  const auto configuration = centurion::runtime_policy::resolve_configuration({}, {});
  REQUIRE(configuration.has_value());
  return {centurion::runtime_policy::policy_snapshot_json(*configuration),
          centurion::runtime_policy::budget_snapshot_json(*configuration)};
}

auto configured_snapshots() -> std::pair<std::string, std::string> {
  const std::array profile{centurion::runtime_policy::configuration_entry{"input_bytes", "2048"},
                           centurion::runtime_policy::configuration_entry{"run_deadline", "30s"}};
  const std::array invocation{centurion::runtime_policy::configuration_entry{"input_bytes", "1024"}};
  const auto       configuration = centurion::runtime_policy::resolve_configuration(profile, invocation);
  REQUIRE(configuration.has_value());
  return {centurion::runtime_policy::policy_snapshot_json(*configuration),
          centurion::runtime_policy::budget_snapshot_json(*configuration)};
}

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

// A serialized writer queue that counts every admission and otherwise behaves
// exactly like the daemon's real one. `saturated_executor` above proves what
// happens when the writer queue refuses; this one proves what never reaches it
// in the first place, while mutations continue to commit normally. The
// read-routing scenario needs both halves: a read must survive a refusing
// writer, and must add zero admissions to a working one.
class counting_writer_executor final : public casync::executor {
  casync::thread_executor  _inner;
  std::atomic<std::size_t> _posts{0};

public:
  [[nodiscard]] auto posts() const -> std::size_t {
    return _posts.load(std::memory_order_acquire);
  }

  auto try_post(casync::work_item item) -> casync::schedule_status override {
    _posts.fetch_add(1, std::memory_order_acq_rel);
    return _inner.try_post(std::move(item));
  }

  auto try_post_at(std::chrono::steady_clock::time_point when, casync::work_item item)
      -> std::expected<casync::timer_registration, casync::schedule_status> override {
    _posts.fetch_add(1, std::memory_order_acq_rel);
    return _inner.try_post_at(when, std::move(item));
  }

  [[nodiscard]] auto now() const -> std::chrono::steady_clock::time_point override {
    return _inner.now();
  }

  auto run_one() -> bool override {
    return _inner.run_one();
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
  // A reader that races the listener's own writer must wait rather than answer `SQLITE_BUSY`: a
  // test asserting "nothing was committed" that fails on a lock is measuring contention, not the
  // property. Callers that read while an RPC is still in flight depend on this.
  REQUIRE(sqlite3_busy_timeout(connection, 5'000) == SQLITE_OK);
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
  const auto [policy_snapshot, budget_snapshot] = default_admission_snapshots();
  auto created                                  = repository.create_run(cstore::new_workflow_run{
      .id_                    = std::string(run_id),
      .definition_id_         = std::string(definition_id),
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = policy_snapshot,
      .budget_snapshot_json_  = budget_snapshot,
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

// Seed a qualified model catalog entry ("openai/gpt-5.4-mini") the same way
// tests/daemon/console_service_tests.cpp does: the model registry is not
// populated by migration alone, only by a reconciled and activated refresh.
auto seed_model_catalog(const std::filesystem::path& database_path) -> void {
  auto database = cstore::database::open(cstore::options{.path_ = database_path, .create_ = false});
  REQUIRE(database.has_value());
  cstore::workflow_repository workflows(*database);
  REQUIRE(cstore::ensure_interactive_chat_workflow_definition(workflows, fixed_time()).has_value());
  cstore::model_registry_repository models(*database);
  REQUIRE(cdaemon::reconcile_interactive_chat_seeds(models, fixed_time()).has_value());
  auto entries = models.registry_entries(cdaemon::interactive_chat_registry_generation());
  REQUIRE(entries.has_value());
  auto qualified = cdaemon::qualify_model_catalog(R"json({"data":[{"id":"gpt-5.4-mini","owned_by":"openai"}]})json", *entries,
                                                  {.snapshot_id_   = "01990000-0000-7000-8000-0000000050a1",
                                                   .generation_id_ = "01990000-0000-7000-8000-0000000050a2",
                                                   .started_at_    = fixed_time(),
                                                   .completed_at_  = fixed_time()});
  REQUIRE(qualified.has_value());
  REQUIRE(models.activate_refresh(*qualified).has_value());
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
  temp_runtime              runtime;
  std::filesystem::path     database_path;
  casync::io_executor       io;
  casync::blocking_executor blocking;
  casync::thread_executor   writer; // serialized writer queue; outlives the listener's shutdown
  // The daemon-shared console engine/notifier, declared before the listener so it
  // outlives every follow the listener admits. This is the same wiring the engine
  // composition performs; without it a live WatchConsole degrades to a call-local
  // replay-only fallback.
  std::optional<cs::console_engine>                      consoles_engine;
  std::unique_ptr<cdaemon::unix_listener>                listener;
  std::shared_ptr<grpc::Channel>                         channel;
  std::unique_ptr<::centurion::v1::RunService::Stub>     stub;
  std::unique_ptr<::centurion::v1::ConsoleService::Stub> consoles;

  explicit listener_harness(std::string policy_snapshot = {}, std::string budget_snapshot = {})
      : database_path(runtime.dir / "state.db") {
    seed_database(database_path);
    consoles_engine.emplace(database_path);
    auto created = cdaemon::unix_listener::create({
        .socket_            = runtime.socket(),
        .principal_         = std::string(mapped_principal),
        .scopes_            = {"centurion.local.v1"},
        .database_path_     = database_path,
        .policy_snapshot_   = std::move(policy_snapshot),
        .budget_snapshot_   = std::move(budget_snapshot),
        .io_executor_       = &io,
        .blocking_executor_ = &blocking,
        .writer_executor_   = &writer,
        .console_engine_    = &*consoles_engine,
    });
    INFO((created.has_value() ? std::string{} : created.error()));
    REQUIRE(created.has_value());
    listener = std::move(*created);
    channel  = grpc::CreateChannel(std::format("unix:{}", listener->socket_path().string()), grpc::InsecureChannelCredentials());
    stub     = ::centurion::v1::RunService::NewStub(channel);
    consoles = ::centurion::v1::ConsoleService::NewStub(channel);
  }

  ~listener_harness() {
    consoles.reset();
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

// The terminal audit record is written by the producer after the stream ends, so
// a stream assertion polls for it rather than reading once.
auto wait_for_audit_entry(const std::filesystem::path& database_path, std::string_view method, std::string_view status_code = {})
    -> std::optional<cstore::rpc_audit_entry> {
  using namespace std::chrono_literals;
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  do {
    auto database = cstore::database::open(cstore::options{.path_ = database_path, .create_ = false});
    if (database) {
      cstore::rpc_audit_repository audit(*database);
      if (auto entries = audit.entries()) {
        const auto found = std::ranges::find_if(*entries, [&](const auto& entry) {
          return entry.method_ == method && (status_code.empty() || entry.status_code_ == status_code);
        });
        if (found != entries->end())
          return *found;
      }
    }
    std::this_thread::sleep_for(10ms);
  } while (std::chrono::steady_clock::now() < deadline);
  return std::nullopt;
}

// Every durable entry sequence committed against one console, in commit order.
auto console_entry_sequences(const std::filesystem::path& path, std::string_view session_id) -> std::vector<std::int64_t> {
  ::sqlite3* handle = nullptr;
  REQUIRE(::sqlite3_open(path.c_str(), &handle) == SQLITE_OK);
  ::sqlite3_stmt* statement = nullptr;
  REQUIRE(::sqlite3_prepare_v2(handle, "SELECT sequence FROM console_entries WHERE console_session_id = ? ORDER BY sequence;", -1,
                               &statement, nullptr) == SQLITE_OK);
  REQUIRE(::sqlite3_bind_text(statement, 1, session_id.data(), static_cast<int>(session_id.size()), SQLITE_TRANSIENT) ==
          SQLITE_OK);
  std::vector<std::int64_t> sequences;
  while (::sqlite3_step(statement) == SQLITE_ROW) {
    sequences.push_back(::sqlite3_column_int64(statement, 0));
  }
  ::sqlite3_finalize(statement);
  ::sqlite3_close(handle);
  return sequences;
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

  // ListRunExecutions is armed on this socket (decision 1157): an unarmed
  // registered method would hang the call until its deadline instead.
  ::centurion::v1::ListRunExecutionsRequest executions;
  executions.set_run_id(run_id);
  grpc::ClientContext executions_context;
  executions_context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(10));
  ::centurion::v1::ListRunExecutionsResponse listed;
  const auto executions_status = harness.stub->ListRunExecutions(&executions_context, executions, &listed);
  INFO(executions_status.error_message());
  REQUIRE(executions_status.ok());
  CHECK(listed.executions_size() == 0);
  CHECK(listed.page().next_page_token().empty());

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

TEST_CASE("unix StartRun persists the frozen configured admission snapshots", "[grpc][unix][configuration]") {
  auto [policy, budget] = configured_snapshots();
  listener_harness                  harness(policy, budget);
  const auto                        request = make_start_request("01990000-0000-7000-8000-000000000a11");
  grpc::ClientContext               context;
  ::centurion::v1::StartRunResponse response;
  const auto                        status = harness.stub->StartRun(&context, request, &response);
  INFO(status.error_message());
  REQUIRE(status.ok());
  auto database = cstore::database::open(cstore::options{.path_ = harness.database_path, .create_ = false});
  REQUIRE(database.has_value());
  cstore::workflow_repository repository(*database);
  const auto                  durable = repository.run(response.run().id());
  REQUIRE(durable.has_value());
  REQUIRE(durable->has_value());
  CHECK((**durable).policy_snapshot_json_ == policy);
  CHECK((**durable).budget_snapshot_json_ == budget);
}

TEST_CASE("unix adapter rejects malformed unauthorized cancelled and expired calls without mutation",
          "[grpc][unix][parity][negative]") {
  listener_harness harness;
  const auto       runs_before = scalar(harness.database_path, "SELECT count(*) FROM workflow_runs;");

  SECTION("malformed authenticated mutation") {
    grpc::ClientContext               context;
    ::centurion::v1::StartRunResponse response;
    const auto                        status = harness.stub->StartRun(&context, make_start_request(""), &response);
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
    const auto status = harness.stub->StartRun(&context, make_start_request("01990000-0000-7000-8000-000000000a03"), &response);
    CHECK(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED);
    CHECK(response.run().id().empty());
  }

  SECTION("pre-cancelled stream") {
    ::centurion::v1::WatchRunRequest request;
    request.set_run_id(std::string(stream_run_id));
    grpc::ClientContext context;
    context.TryCancel();
    auto                              reader = harness.stub->WatchRun(&context, request);
    ::centurion::v1::WatchRunResponse response;
    CHECK_FALSE(reader->Read(&response));
    CHECK(reader->Finish().error_code() == grpc::StatusCode::CANCELLED);
  }

  CHECK(scalar(harness.database_path, "SELECT count(*) FROM workflow_runs;") == runs_before);
}

TEST_CASE("unix adapter reconnect replays one mutation outcome after listener restart",
          "[grpc][unix][parity][reconnect][replay]") {
  listener_harness                  harness;
  const auto                        request = make_start_request("01990000-0000-7000-8000-000000000a04");
  grpc::ClientContext               first_context;
  ::centurion::v1::StartRunResponse first;
  REQUIRE(harness.stub->StartRun(&first_context, request, &first).ok());

  harness.stub.reset();
  harness.channel.reset();
  harness.listener.reset();
  auto restarted = cdaemon::unix_listener::create({.socket_            = harness.runtime.socket(),
                                                   .principal_         = std::string(mapped_principal),
                                                   .scopes_            = {"centurion.local.v1"},
                                                   .database_path_     = harness.database_path,
                                                   .io_executor_       = &harness.io,
                                                   .blocking_executor_ = &harness.blocking,
                                                   .writer_executor_   = &harness.writer,
                                                   .console_engine_    = &*harness.consoles_engine});
  REQUIRE(restarted.has_value());
  harness.listener = std::move(*restarted);
  harness.channel =
      grpc::CreateChannel(std::format("unix:{}", harness.listener->socket_path().string()), grpc::InsecureChannelCredentials());
  harness.stub = ::centurion::v1::RunService::NewStub(harness.channel);

  grpc::ClientContext               replay_context;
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
  cs::console_engine        consoles_engine(database_path);
  auto                      created = cdaemon::unix_listener::create({
      .socket_            = runtime.socket(),
      .principal_         = std::string(mapped_principal),
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
      .console_engine_    = &consoles_engine,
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
  cs::console_engine        consoles_engine(database_path);
  auto                      created = cdaemon::unix_listener::create({
      .socket_            = socket,
      .principal_         = std::string(mapped_principal),
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
      .console_engine_    = &consoles_engine,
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
      .console_engine_    = &*first.consoles_engine,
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
  cs::console_engine        consoles_engine(database_path);
  auto                      created = cdaemon::unix_listener::create({
      .socket_            = runtime.socket(),
      .principal_         = std::string(mapped_principal),
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
      .console_engine_    = &consoles_engine,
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
  cs::console_engine        consoles_engine(database_path);
  auto                      created = cdaemon::unix_listener::create({
      .socket_            = socket,
      .principal_         = std::string(mapped_principal),
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
      .console_engine_    = &consoles_engine,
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
  cs::console_engine        consoles_engine(database_path);

  auto missing_principal = cdaemon::unix_listener::create({
      .socket_            = runtime.socket(),
      .principal_         = "",
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
      .console_engine_    = &consoles_engine,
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
      .console_engine_    = &consoles_engine,
  });
  REQUIRE_FALSE(missing_scopes.has_value());
  CHECK(missing_scopes.error().find("scope") != std::string::npos);
}

// The daemon-shared console engine is a hard requirement, not a soft fallback:
// a null engine would silently degrade every WatchConsole/WatchModels follow to
// call-local replay-only polling, a capability regression that no test of a
// *served* stream would notice. The TCP and TLS listeners already fail startup
// on it; this pins the Unix listener to the same contract, so a wiring
// regression in engine.cpp is loud at boot rather than quiet in production.
TEST_CASE("unix listener refuses to start without the daemon-shared console engine", "[grpc][unix][console][error]") {
  temp_runtime runtime;
  const auto   database_path = runtime.dir / "state.db";
  seed_database(database_path);

  casync::io_executor       io;
  casync::blocking_executor blocking;
  casync::thread_executor   writer;

  auto created = cdaemon::unix_listener::create({
      .socket_            = runtime.socket(),
      .principal_         = std::string(mapped_principal),
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
      .console_engine_    = nullptr,
  });
  REQUIRE_FALSE(created.has_value());
  CHECK(created.error().find("console engine") != std::string::npos);
  // The failure precedes the bind: nothing was left on the socket path.
  CHECK_FALSE(std::filesystem::exists(runtime.socket()));
}

// Scenario (test spec 567): "Happy path — ListConsoleSessions is answered over
// the Unix socket" / "Empty — a principal with no consoles receives an empty
// page, not an error". Verifies task:unix-register-console-service,
// task:local-list-consoles, task:serve-console-reads.
TEST_CASE("unix listener answers ListConsoleSessions over the socket, empty then populated",
          "[grpc][unix][console][happy][empty]") {
  listener_harness harness;

  // Empty: a principal with no consoles gets an empty page, not an error.
  ::centurion::v1::ListConsoleSessionsRequest  empty_request;
  grpc::ClientContext                          empty_context;
  ::centurion::v1::ListConsoleSessionsResponse empty_response;
  const auto empty_status = harness.consoles->ListConsoleSessions(&empty_context, empty_request, &empty_response);
  INFO(empty_status.error_message());
  REQUIRE(empty_status.ok());
  CHECK(empty_response.sessions_size() == 0);

  // The durable session is admitted over the socket through the armed
  // `serve_create_console` acceptor (tasks 5997/5998), so this scenario
  // exercises the served surface end to end rather than seeding behind it.
  ::centurion::v1::CreateConsoleSessionRequest create_request;
  create_request.set_request_id("01990000-0000-7000-8000-0000000000f1");
  grpc::ClientContext                           create_context;
  ::centurion::v1::CreateConsoleSessionResponse created;
  const auto create_status = harness.consoles->CreateConsoleSession(&create_context, create_request, &created);
  INFO(create_status.error_message());
  REQUIRE(create_status.ok());

  ::centurion::v1::ListConsoleSessionsRequest  populated_request;
  grpc::ClientContext                          populated_context;
  ::centurion::v1::ListConsoleSessionsResponse populated_response;
  const auto populated_status = harness.consoles->ListConsoleSessions(&populated_context, populated_request, &populated_response);
  INFO(populated_status.error_message());
  REQUIRE(populated_status.ok());
  REQUIRE(populated_response.sessions_size() == 1);
  CHECK(populated_response.sessions(0).id() == created.session().id());
}

// Scenario (test spec 567): "Happy path — the command catalog is served
// without committing". Verifies task:local-command-catalog.
TEST_CASE("unix listener answers GetConsoleCommandCatalog over the socket without committing", "[grpc][unix][console][happy]") {
  listener_harness harness;
  const auto       rows_before = scalar(harness.database_path, "SELECT count(*) FROM rpc_requests;");

  ::centurion::v1::GetConsoleCommandCatalogRequest  request;
  grpc::ClientContext                               context;
  ::centurion::v1::GetConsoleCommandCatalogResponse response;
  const auto status = harness.consoles->GetConsoleCommandCatalog(&context, request, &response);
  INFO(status.error_message());
  REQUIRE(status.ok());
  CHECK(response.catalog().version() > 0U);
  CHECK_FALSE(response.catalog().commands().empty());

  CHECK(scalar(harness.database_path, "SELECT count(*) FROM rpc_requests;") == rows_before);
}

// Scenario (test spec 567): "Error — an unarmed method still returns
// Unimplemented". Verifies task:unix-register-console-service. Pins the
// served surface to per-method acceptors: `GetConsoleSession` and
// `RefreshModels` are declared on the registered `ConsoleService` but
// deliberately left unarmed on this transport (no consumer needs them here,
// and no `local_*` entry point exists for them), while every method this plan
// arms — including the CreateConsoleSession / SubmitConsoleInput /
// WatchConsole trio armed by tasks 5997/5998 — answers in the same process.
// NOTE on the status this scenario actually observes: the test spec (567) and
// this plan's tech spec describe an unarmed method on a *registered* service as
// returning `Unimplemented`. Empirically, gRPC's C-core does not: `Unimplemented`
// is auto-generated only for a method that belongs to no registered service at
// all. A method that IS part of a registered service (ConsoleService here) but
// has no outstanding `RequestXxx` simply queues at the transport with no
// consumer and never completes — it does not fail fast. This is reported back
// as a brief/tech-spec correction (task 5991's scenario), not silently patched:
// arming a catch-all "answer everything Unimplemented" handler is out of scope
// for this plan (it is not one of the templated `serve_*`/`local_*` shapes and
// would be new adapter behavior). The scenario below instead proves the weaker,
// still-meaningful property construction actually guarantees: a deliberately
// unarmed method never completes successfully (bounded by a short client
// deadline instead of hanging the test), while an armed sibling on the very
// same registered service answers normally in the same process — pinning the
// non-response to "missing acceptor", not to "service unregistered" or a
// misrouted request.
TEST_CASE("unix listener never completes a deliberately unarmed console method", "[grpc][unix][console][error]") {
  using namespace std::chrono_literals;
  listener_harness harness;

  SECTION("GetConsoleSession") {
    ::centurion::v1::GetConsoleSessionRequest request;
    request.set_console_session_id("01990000-0000-7000-8000-0000000000f2");
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 500ms);
    ::centurion::v1::GetConsoleSessionResponse response;
    const auto                                 status = harness.consoles->GetConsoleSession(&context, request, &response);
    CHECK_FALSE(status.ok());
    CHECK(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED);
  }

  SECTION("RefreshModels") {
    ::centurion::v1::RefreshModelsRequest request;
    request.set_request_id("01990000-0000-7000-8000-0000000000f3");
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 500ms);
    ::centurion::v1::RefreshModelsResponse response;
    const auto                             status = harness.consoles->RefreshModels(&context, request, &response);
    CHECK_FALSE(status.ok());
    CHECK(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED);
  }

  // Armed siblings on the same registered service answer normally in the same
  // process, so the non-response above is pinned to the missing acceptor, not
  // to the service being unregistered or a misrouted request. The unary
  // mutation and the stream armed by tasks 5997/5998 are both included: they
  // were the last two methods in the partially-armed state, so their answering
  // here is what closes the "queued at the transport with no consumer" window.
  ::centurion::v1::ListConsoleSessionsRequest  armed_request;
  grpc::ClientContext                          armed_context;
  ::centurion::v1::ListConsoleSessionsResponse armed_response;
  CHECK(harness.consoles->ListConsoleSessions(&armed_context, armed_request, &armed_response).ok());

  ::centurion::v1::CreateConsoleSessionRequest create_request;
  create_request.set_request_id("01990000-0000-7000-8000-0000000000fa");
  grpc::ClientContext create_context;
  create_context.set_deadline(std::chrono::system_clock::now() + 20s);
  ::centurion::v1::CreateConsoleSessionResponse create_response;
  const auto create_status = harness.consoles->CreateConsoleSession(&create_context, create_request, &create_response);
  INFO(create_status.error_message());
  REQUIRE(create_status.ok());

  ::centurion::v1::WatchConsoleRequest watch_request;
  watch_request.set_console_session_id(create_response.session().id());
  watch_request.set_replay_only(true);
  grpc::ClientContext watch_context;
  watch_context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto                                  reader = harness.consoles->WatchConsole(&watch_context, watch_request);
  ::centurion::v1::WatchConsoleResponse watch_response;
  while (reader->Read(&watch_response)) {
  }
  CHECK(reader->Finish().ok());
}

// Scenario (test spec 567): "Happy path — CreateConsoleSession commits a durable
// session" and "Edge — a replayed request identity commits exactly once".
// Verifies task:local-create-console, task:serve-console-mutations (5997).
TEST_CASE("unix listener creates a console over the socket and replays one ledger admission",
          "[grpc][unix][console][happy][writer]") {
  listener_harness harness;
  const auto       ledger_before = scalar(harness.database_path, "SELECT count(*) FROM rpc_requests;");

  ::centurion::v1::CreateConsoleSessionRequest request;
  request.set_request_id("01990000-0000-7000-8000-000000000101");
  request.set_title("first");

  grpc::ClientContext                           context;
  ::centurion::v1::CreateConsoleSessionResponse response;
  const auto                                    status = harness.consoles->CreateConsoleSession(&context, request, &response);
  INFO(status.error_message());
  REQUIRE(status.ok());
  CHECK_FALSE(response.session().id().empty());
  CHECK(response.session().status() == ::centurion::v1::CONSOLE_SESSION_STATUS_OPEN);

  // The durable session is observable over the same socket through a sibling
  // acceptor, so the create really committed rather than returning a projection.
  ::centurion::v1::ListConsoleSessionsRequest  list_request;
  grpc::ClientContext                          list_context;
  ::centurion::v1::ListConsoleSessionsResponse list_response;
  REQUIRE(harness.consoles->ListConsoleSessions(&list_context, list_request, &list_response).ok());
  REQUIRE(list_response.sessions_size() == 1);
  CHECK(list_response.sessions(0).id() == response.session().id());

  // Ledger admission: the same (principal, request_id) commits exactly once.
  grpc::ClientContext                           replay_context;
  ::centurion::v1::CreateConsoleSessionResponse replay_response;
  const auto replay_status = harness.consoles->CreateConsoleSession(&replay_context, request, &replay_response);
  INFO(replay_status.error_message());
  REQUIRE(replay_status.ok());
  CHECK(message_equal(response.session(), replay_response.session()));
  CHECK(scalar(harness.database_path, "SELECT count(*) FROM rpc_requests;") == ledger_before + 1);
}

// Scenario (test spec 567): "Happy path — SubmitConsoleInput commits an entry"
// and "Edge — a replayed request identity commits exactly once".
// Verifies task:local-submit-console, task:serve-console-mutations (5997).
TEST_CASE("unix listener submits console input over the socket and replays one ledger admission",
          "[grpc][unix][console][happy][writer]") {
  listener_harness harness;
  seed_model_catalog(harness.database_path);

  ::centurion::v1::CreateConsoleSessionRequest create_request;
  create_request.set_request_id("01990000-0000-7000-8000-000000000102");
  grpc::ClientContext                           create_context;
  ::centurion::v1::CreateConsoleSessionResponse created;
  REQUIRE(harness.consoles->CreateConsoleSession(&create_context, create_request, &created).ok());
  const auto previous_last_sequence = created.session().last_entry_sequence();

  ::centurion::v1::SubmitConsoleInputRequest submit_request;
  submit_request.set_request_id("01990000-0000-7000-8000-000000000103");
  submit_request.set_console_session_id(created.session().id());
  submit_request.set_input("/models list");

  grpc::ClientContext                         submit_context;
  ::centurion::v1::SubmitConsoleInputResponse submit_response;
  const auto submit_status = harness.consoles->SubmitConsoleInput(&submit_context, submit_request, &submit_response);
  INFO(submit_status.error_message());
  REQUIRE(submit_status.ok());
  REQUIRE(submit_response.result().has_input_entry());
  CHECK(submit_response.result().input_entry().sequence() > previous_last_sequence);

  grpc::ClientContext                         replay_context;
  ::centurion::v1::SubmitConsoleInputResponse replay_response;
  const auto replay_status = harness.consoles->SubmitConsoleInput(&replay_context, submit_request, &replay_response);
  INFO(replay_status.error_message());
  REQUIRE(replay_status.ok());
  CHECK(message_equal(submit_response.result(), replay_response.result()));
}

// Proves CreateConsoleSession and SubmitConsoleInput are routed to the
// serialized writer executor, not the blocking pool (tech spec 565: "Mutations
// route to the writer executor" — "Getting this wrong would not fail visibly in
// a single-client test"). A saturated writer queue must classify the call as
// resource-exhausted; a call misrouted to the blocking pool would instead
// succeed here, because the blocking pool accepts it. This is the assertion
// that fails on the wrong executor.
TEST_CASE("unix listener fails the console mutations with resource exhaustion when the writer queue is saturated",
          "[grpc][unix][console][writer-queue]") {
  temp_runtime runtime;
  const auto   database_path = runtime.dir / "state.db";
  seed_database(database_path);
  const std::vector<std::string> scopes{"centurion.local.v1"};

  ::centurion::v1::CreateConsoleSessionRequest seed_request;
  seed_request.set_request_id("01990000-0000-7000-8000-000000000104");
  auto seeded = cdaemon::local_create_console(database_path, seed_request, mapped_principal, scopes);
  REQUIRE(seeded.has_value());

  casync::io_executor       io;
  casync::blocking_executor blocking;
  saturated_executor        writer;
  cs::console_engine        consoles_engine(database_path);
  auto                      listener_created = cdaemon::unix_listener::create({
      .socket_            = runtime.socket(),
      .principal_         = std::string(mapped_principal),
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
      .console_engine_    = &consoles_engine,
  });
  INFO((listener_created.has_value() ? std::string{} : listener_created.error()));
  REQUIRE(listener_created.has_value());
  auto listener = std::move(*listener_created);
  auto channel =
      grpc::CreateChannel(std::format("unix:{}", listener->socket_path().string()), grpc::InsecureChannelCredentials());
  auto consoles = ::centurion::v1::ConsoleService::NewStub(channel);

  const auto sessions_before = scalar(database_path, "SELECT count(*) FROM console_sessions;");
  const auto entries_before  = scalar(database_path, "SELECT count(*) FROM console_entries;");

  ::centurion::v1::CreateConsoleSessionRequest create_request;
  create_request.set_request_id("01990000-0000-7000-8000-000000000105");
  grpc::ClientContext                           create_context;
  ::centurion::v1::CreateConsoleSessionResponse create_response;
  const auto create_status = consoles->CreateConsoleSession(&create_context, create_request, &create_response);
  REQUIRE_FALSE(create_status.ok());
  CHECK(create_status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED);

  ::centurion::v1::SubmitConsoleInputRequest submit_request;
  submit_request.set_request_id("01990000-0000-7000-8000-000000000106");
  submit_request.set_console_session_id(seeded->session().id());
  submit_request.set_input("/models list");
  grpc::ClientContext                         submit_context;
  ::centurion::v1::SubmitConsoleInputResponse submit_response;
  const auto submit_status = consoles->SubmitConsoleInput(&submit_context, submit_request, &submit_response);
  REQUIRE_FALSE(submit_status.ok());
  CHECK(submit_status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED);

  // Exactly one admission attempt each, and nothing committed off-queue.
  CHECK(writer.posts() == 2);
  CHECK(scalar(database_path, "SELECT count(*) FROM console_sessions;") == sessions_before);
  CHECK(scalar(database_path, "SELECT count(*) FROM console_entries;") == entries_before);
}

// Scenario (test spec 567): "Edge — concurrent reads run on the blocking pool
// without blocking a writer". Verifies task:serve-console-reads.
//
// This is the read-side mirror of the mutation-routing tests above, and it is
// built on the same principle: pick an observable that CHANGES when the routing
// is wrong, rather than asserting the routing.
//
// The discriminating observable is the WRITER QUEUE'S ADMISSION COUNT, not the
// call status. That distinction is load-bearing and easy to get wrong, so it is
// worth stating plainly: `blocking_invoke` gives mutations an `on_saturation_`
// branch, which is why a saturated writer turns a mutation into
// RESOURCE_EXHAUSTED and makes the create/submit/close/select tests above bite.
// Reads pass no such branch — their documented "non-mutating degradation path"
// runs the job INLINE when the executor refuses. So a read misrouted onto a
// refusing writer executor would still answer OK. Status assertions therefore
// cannot detect a read misroute at all; only the admission count can, because
// the misrouted read must call `try_post` on the writer queue to get there.
//
// Both sections exercise all five armed reads (ListConsoleSessions,
// GetConsoleCommandCatalog, ListModels, ExplainModel,
// GetConsoleModelSelection), concurrently, so no single read can be misrouted
// without moving a count:
//
//   * against a REFUSING writer queue — the misrouted read would take the
//     inline degradation path and still succeed, but its `try_post` is counted;
//   * against a HEALTHY, counting writer queue — the misrouted read would
//     succeed and commit nothing visible, but its `try_post` is still counted,
//     and the count is compared against a per-mutation cost measured in the
//     same test rather than a hardcoded constant.
//
// The second section additionally races the read burst against a real mutation
// and requires the mutation to complete, which is the "without blocking a
// writer" half of the scenario.
TEST_CASE("unix listener runs concurrent console reads on the blocking pool without touching the writer queue",
          "[grpc][unix][console][edge][reads]") {
  const std::vector<std::string> scopes{"centurion.local.v1"};

  // Issue every armed read concurrently against `consoles`, recording each
  // status. Shared by both sections so neither can drift into covering fewer
  // reads than the other.
  const auto run_every_read = [](::centurion::v1::ConsoleService::Stub& consoles, std::string_view session_id,
                                 std::string_view provider, std::string_view model, std::vector<grpc::Status>& statuses) {
    std::vector<std::jthread> clients;
    clients.reserve(statuses.size());
    for (std::size_t index = 0; index < statuses.size(); ++index) {
      clients.emplace_back([&, index] {
        grpc::ClientContext context;
        switch (index % 5) {
        case 0: {
          ::centurion::v1::ListConsoleSessionsRequest  request;
          ::centurion::v1::ListConsoleSessionsResponse response;
          statuses[index] = consoles.ListConsoleSessions(&context, request, &response);
          break;
        }
        case 1: {
          ::centurion::v1::GetConsoleCommandCatalogRequest  request;
          ::centurion::v1::GetConsoleCommandCatalogResponse response;
          statuses[index] = consoles.GetConsoleCommandCatalog(&context, request, &response);
          break;
        }
        case 2: {
          ::centurion::v1::ListModelsRequest  request;
          ::centurion::v1::ListModelsResponse response;
          statuses[index] = consoles.ListModels(&context, request, &response);
          break;
        }
        case 3: {
          ::centurion::v1::ExplainModelRequest request;
          request.set_provider(std::string(provider));
          request.set_model(std::string(model));
          ::centurion::v1::ExplainModelResponse response;
          statuses[index] = consoles.ExplainModel(&context, request, &response);
          break;
        }
        default: {
          ::centurion::v1::GetConsoleModelSelectionRequest request;
          request.set_console_session_id(std::string(session_id));
          ::centurion::v1::GetConsoleModelSelectionResponse response;
          statuses[index] = consoles.GetConsoleModelSelection(&context, request, &response);
          break;
        }
        }
      });
    }
  }; // joins every client on scope exit

  // One read of the seeded catalog, so ExplainModel above has a real target.
  const auto first_catalog_entry = [](::centurion::v1::ConsoleService::Stub& consoles) {
    ::centurion::v1::ListModelsRequest  request;
    grpc::ClientContext                 context;
    ::centurion::v1::ListModelsResponse response;
    const auto                          status = consoles.ListModels(&context, request, &response);
    INFO(status.error_message());
    REQUIRE(status.ok());
    REQUIRE_FALSE(response.models().empty());
    return std::pair<std::string, std::string>{response.models(0).provider(), response.models(0).model()};
  };

  constexpr std::size_t readers = 15; // a multiple of 5: every read runs three times

  SECTION("a refusing writer queue is never consulted by a read") {
    temp_runtime runtime;
    const auto   database_path = runtime.dir / "state.db";
    seed_database(database_path);
    seed_model_catalog(database_path);

    // Seeded behind the socket on purpose: this listener's writer queue refuses
    // everything, so the armed create acceptor cannot be used to seed here.
    ::centurion::v1::CreateConsoleSessionRequest seed_request;
    seed_request.set_request_id("01990000-0000-7000-8000-000000000301");
    auto seeded = cdaemon::local_create_console(database_path, seed_request, mapped_principal, scopes);
    REQUIRE(seeded.has_value());

    casync::io_executor       io;
    casync::blocking_executor blocking;
    saturated_executor        writer;
    cs::console_engine        consoles_engine(database_path);
    auto                      listener_created = cdaemon::unix_listener::create({
        .socket_            = runtime.socket(),
        .principal_         = std::string(mapped_principal),
        .scopes_            = {"centurion.local.v1"},
        .database_path_     = database_path,
        .io_executor_       = &io,
        .blocking_executor_ = &blocking,
        .writer_executor_   = &writer,
        .console_engine_    = &consoles_engine,
    });
    INFO((listener_created.has_value() ? std::string{} : listener_created.error()));
    REQUIRE(listener_created.has_value());
    auto listener = std::move(*listener_created);
    auto channel =
        grpc::CreateChannel(std::format("unix:{}", listener->socket_path().string()), grpc::InsecureChannelCredentials());
    auto consoles = ::centurion::v1::ConsoleService::NewStub(channel);

    const auto [provider, model] = first_catalog_entry(*consoles);

    std::vector<grpc::Status> statuses(readers);
    run_every_read(*consoles, seeded->session().id(), provider, model, statuses);

    // Liveness: reads are unaffected by the state of the writer queue.
    for (std::size_t index = 0; index < readers; ++index) {
      INFO(std::format("reader {} (kind {}): {}", index, index % 5, statuses[index].error_message()));
      CHECK(statuses[index].ok());
    }
    // THE DISCRIMINATOR. Not one read offered work to the writer queue. A
    // misrouted read would still have answered OK above (inline degradation),
    // so this count is the only assertion that catches it.
    CHECK(writer.posts() == 0);
  }

  SECTION("concurrent reads add zero admissions to a healthy writer and never block a mutation") {
    temp_runtime runtime;
    const auto   database_path = runtime.dir / "state.db";
    seed_database(database_path);
    seed_model_catalog(database_path);

    casync::io_executor       io;
    casync::blocking_executor blocking;
    counting_writer_executor  writer; // declared before the listener: outlives its shutdown
    cs::console_engine        consoles_engine(database_path);
    auto                      listener_created = cdaemon::unix_listener::create({
        .socket_            = runtime.socket(),
        .principal_         = std::string(mapped_principal),
        .scopes_            = {"centurion.local.v1"},
        .database_path_     = database_path,
        .io_executor_       = &io,
        .blocking_executor_ = &blocking,
        .writer_executor_   = &writer,
        .console_engine_    = &consoles_engine,
    });
    INFO((listener_created.has_value() ? std::string{} : listener_created.error()));
    REQUIRE(listener_created.has_value());
    auto listener = std::move(*listener_created);
    auto channel =
        grpc::CreateChannel(std::format("unix:{}", listener->socket_path().string()), grpc::InsecureChannelCredentials());
    auto consoles = ::centurion::v1::ConsoleService::NewStub(channel);

    ::centurion::v1::CreateConsoleSessionRequest create_request;
    create_request.set_request_id("01990000-0000-7000-8000-000000000302");
    grpc::ClientContext                           create_context;
    ::centurion::v1::CreateConsoleSessionResponse created;
    INFO("seeding create");
    REQUIRE(consoles->CreateConsoleSession(&create_context, create_request, &created).ok());
    const auto session_id        = created.session().id();
    const auto [provider, model] = first_catalog_entry(*consoles);

    // Calibrate: how many writer admissions ONE mutation costs. Measuring it
    // keeps the count assertions below honest without coupling them to the
    // acceptor's internals.
    const auto before_lone_mutation = writer.posts();
    {
      ::centurion::v1::SubmitConsoleInputRequest request;
      request.set_request_id("01990000-0000-7000-8000-000000000303");
      request.set_console_session_id(session_id);
      request.set_input("/models list");
      grpc::ClientContext                         context;
      ::centurion::v1::SubmitConsoleInputResponse response;
      INFO("calibration mutation");
      REQUIRE(consoles->SubmitConsoleInput(&context, request, &response).ok());
    }
    const auto per_mutation = writer.posts() - before_lone_mutation;
    REQUIRE(per_mutation >= 1);

    // A burst of concurrent reads with no mutation in flight: the admission
    // count must not move at all. THE DISCRIMINATOR on a healthy queue — a
    // misrouted read succeeds here too, but is counted.
    const auto                before_reads = writer.posts();
    std::vector<grpc::Status> quiet_statuses(readers);
    run_every_read(*consoles, session_id, provider, model, quiet_statuses);
    for (std::size_t index = 0; index < readers; ++index) {
      INFO(std::format("quiet reader {} (kind {}): {}", index, index % 5, quiet_statuses[index].error_message()));
      CHECK(quiet_statuses[index].ok());
    }
    CHECK(writer.posts() == before_reads);

    // Now the same burst WITH a mutation racing it. The mutation must still
    // commit — reads on the blocking pool never occupy the serialized writer —
    // and the admission delta must be exactly one mutation's worth, so every
    // read in the burst still contributed nothing under contention.
    const auto                before_mixed = writer.posts();
    grpc::Status              mutation_status;
    std::vector<grpc::Status> mixed_statuses(readers);
    {
      std::jthread mutator([&] {
        ::centurion::v1::SubmitConsoleInputRequest request;
        request.set_request_id("01990000-0000-7000-8000-000000000304");
        request.set_console_session_id(session_id);
        request.set_input("/models list");
        grpc::ClientContext                         context;
        ::centurion::v1::SubmitConsoleInputResponse response;
        mutation_status = consoles->SubmitConsoleInput(&context, request, &response);
      });
      run_every_read(*consoles, session_id, provider, model, mixed_statuses);
    } // join the mutator

    INFO(mutation_status.error_message());
    CHECK(mutation_status.ok());
    for (std::size_t index = 0; index < readers; ++index) {
      INFO(std::format("mixed reader {} (kind {}): {}", index, index % 5, mixed_statuses[index].error_message()));
      CHECK(mixed_statuses[index].ok());
    }
    CHECK(writer.posts() - before_mixed == per_mutation);
  }
}

// Proves SelectConsoleModel is routed to the serialized writer executor, not the
// blocking pool. It is the one mutation whose routing would otherwise rest on
// reading the acceptor; this mirrors the create/submit/close saturation tests so
// the whole mutation set is pinned by an observable rather than by inspection.
TEST_CASE("unix listener fails SelectConsoleModel with resource exhaustion when the writer queue is saturated",
          "[grpc][unix][console][models][writer-queue]") {
  temp_runtime runtime;
  const auto   database_path = runtime.dir / "state.db";
  seed_database(database_path);
  seed_model_catalog(database_path);
  const std::vector<std::string> scopes{"centurion.local.v1"};

  ::centurion::v1::CreateConsoleSessionRequest seed_request;
  seed_request.set_request_id("01990000-0000-7000-8000-000000000305");
  auto seeded = cdaemon::local_create_console(database_path, seed_request, mapped_principal, scopes);
  REQUIRE(seeded.has_value());

  casync::io_executor       io;
  casync::blocking_executor blocking;
  saturated_executor        writer;
  cs::console_engine        consoles_engine(database_path);
  auto                      listener_created = cdaemon::unix_listener::create({
      .socket_            = runtime.socket(),
      .principal_         = std::string(mapped_principal),
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
      .console_engine_    = &consoles_engine,
  });
  INFO((listener_created.has_value() ? std::string{} : listener_created.error()));
  REQUIRE(listener_created.has_value());
  auto listener = std::move(*listener_created);
  auto channel =
      grpc::CreateChannel(std::format("unix:{}", listener->socket_path().string()), grpc::InsecureChannelCredentials());
  auto consoles = ::centurion::v1::ConsoleService::NewStub(channel);

  // The catalog read and the current selection are reads: they answer even with
  // the writer queue refusing, which is what makes the contrast below sharp.
  ::centurion::v1::ListModelsRequest  list_request;
  grpc::ClientContext                 list_context;
  ::centurion::v1::ListModelsResponse list_response;
  REQUIRE(consoles->ListModels(&list_context, list_request, &list_response).ok());
  REQUIRE_FALSE(list_response.models().empty());

  ::centurion::v1::GetConsoleModelSelectionRequest current_request;
  current_request.set_console_session_id(seeded->session().id());
  grpc::ClientContext                               current_context;
  ::centurion::v1::GetConsoleModelSelectionResponse current_response;
  REQUIRE(consoles->GetConsoleModelSelection(&current_context, current_request, &current_response).ok());
  const auto expected_revision = current_response.selection().revision();
  CHECK(writer.posts() == 0); // neither read reached the writer queue

  ::centurion::v1::SelectConsoleModelRequest select_request;
  select_request.set_request_id("01990000-0000-7000-8000-000000000306");
  select_request.set_console_session_id(seeded->session().id());
  select_request.set_expected_revision(expected_revision);
  select_request.set_mode(::centurion::v1::CONSOLE_MODEL_SELECTION_MODE_PINNED);
  select_request.set_provider(list_response.models(0).provider());
  select_request.set_model(list_response.models(0).model());
  grpc::ClientContext                         select_context;
  ::centurion::v1::SelectConsoleModelResponse select_response;
  const auto select_status = consoles->SelectConsoleModel(&select_context, select_request, &select_response);
  REQUIRE_FALSE(select_status.ok());
  CHECK(select_status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED);

  // Exactly one admission attempt, and nothing committed off-queue: the
  // selection revision is unmoved.
  CHECK(writer.posts() == 1);
  grpc::ClientContext                               after_context;
  ::centurion::v1::GetConsoleModelSelectionResponse after_response;
  REQUIRE(consoles->GetConsoleModelSelection(&after_context, current_request, &after_response).ok());
  CHECK(after_response.selection().revision() == expected_revision);
}

// ADR-0051 — the second lease class, asserted at the layer that takes it.
//
// Everything else asserting `quiescence_lease` asserts it at the `admission_gate`,
// one layer below the transport code that actually calls the probe. This drives a
// real mutating RPC over the socket with a counting probe installed and covers both
// arms of the wiring:
//
//   * lease taken -> the call commits, and the lease is still held when the durable
//     write is already visible (read from the deleter, so "the lease encloses the
//     write" is measured rather than assumed);
//   * probe refuses -> the call answers `UNAVAILABLE`, issues no lease, and is
//     durably silent: nothing reaches the serialized writer queue, no row lands in
//     `console_sessions`/`console_entries`, and no ledger entry is admitted.
//
// Reverting any of the five wirings fails this: with the probe never called the
// lease counters stay zero and the draining arm commits with `OK`.
TEST_CASE("unix listener holds a quiescence lease across a mutating call and refuses one once the host drains",
          "[grpc][unix][console][quiescence][writer]") {
  temp_runtime runtime;
  const auto   database_path = runtime.dir / "state.db";
  seed_database(database_path);
  const std::vector<std::string> scopes{"centurion.local.v1"};

  // A console the refused SubmitConsoleInput can name, committed directly rather
  // than over the socket so the probe counts below describe only the served calls.
  ::centurion::v1::CreateConsoleSessionRequest seed_request;
  seed_request.set_request_id("01990000-0000-7000-8000-0000000001a0");
  auto seeded = cdaemon::local_create_console(database_path, seed_request, mapped_principal, scopes);
  INFO((seeded.has_value() ? std::string_view{} : seeded.error().message()));
  REQUIRE(seeded.has_value());

  casync::io_executor       io;
  casync::blocking_executor blocking;
  counting_writer_executor  writer;
  cs::console_engine        consoles_engine(database_path);

  // Declared before the listener so every lease the listener still owns is destroyed
  // while these are alive: the listener is torn down first at end of scope.
  std::atomic_bool          draining{false};
  std::atomic<std::size_t>  leases_issued{0};
  std::atomic<std::size_t>  leases_live{0};
  std::atomic<std::int64_t> sessions_seen_at_release{-1};

  // Decision 1096's both-or-neither pair: this case is about the quiescence half, but a listener
  // holding one probe without the other is refused at construction (task 6809), so the admission
  // half is supplied too. It is deliberately always-granting and uncounted -- none of the five
  // methods driven below is a new submission, so it is never consulted, and letting it share the
  // quiescence counters would blur the two positions this case exists to keep apart.
  const auto admission = []() -> cs::admission_lease { return std::make_shared<int>(1); };

  const auto probe = [&]() -> cs::quiescence_lease {
    if (draining.load(std::memory_order_acquire)) {
      return nullptr; // the host has stopped accepting durable writes
    }
    leases_issued.fetch_add(1, std::memory_order_acq_rel);
    leases_live.fetch_add(1, std::memory_order_acq_rel);
    auto* token = new int{1}; // a non-null token: an engaged lease must convert to `true`
    return cs::quiescence_lease(token, [&, token](void*) {
      // Read at *release*, which is the whole assertion: a lease that enclosed the
      // write sees the committed row, and one released before dispatch would not.
      sessions_seen_at_release.store(scalar(database_path, "SELECT count(*) FROM console_sessions;"), std::memory_order_release);
      leases_live.fetch_sub(1, std::memory_order_acq_rel);
      delete token;
    });
  };

  auto listener_created = cdaemon::unix_listener::create({
      .socket_            = runtime.socket(),
      .principal_         = std::string(mapped_principal),
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
      .console_engine_    = &consoles_engine,
      .admission_         = admission,
      .quiescence_        = probe,
  });
  INFO((listener_created.has_value() ? std::string{} : listener_created.error()));
  REQUIRE(listener_created.has_value());
  auto listener = std::move(*listener_created);
  auto channel =
      grpc::CreateChannel(std::format("unix:{}", listener->socket_path().string()), grpc::InsecureChannelCredentials());
  auto consoles = ::centurion::v1::ConsoleService::NewStub(channel);

  const auto sessions_before = scalar(database_path, "SELECT count(*) FROM console_sessions;");
  const auto entries_before  = scalar(database_path, "SELECT count(*) FROM console_entries;");

  // --- accepting: the lease is taken, the write commits, the lease outlives it ---
  ::centurion::v1::CreateConsoleSessionRequest create_request;
  create_request.set_request_id("01990000-0000-7000-8000-0000000001a1");
  create_request.set_title("leased");
  grpc::ClientContext                           create_context;
  ::centurion::v1::CreateConsoleSessionResponse create_response;
  const auto create_status = consoles->CreateConsoleSession(&create_context, create_request, &create_response);
  INFO(create_status.error_message());
  REQUIRE(create_status.ok());
  CHECK_FALSE(create_response.session().id().empty());
  CHECK(leases_issued.load() == 1);
  CHECK(scalar(database_path, "SELECT count(*) FROM console_sessions;") == sessions_before + 1);

  // The lease is released when the handler's coroutine frame is destroyed, which is
  // after the response is on the wire: poll rather than race the client.
  const auto released_by = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (leases_live.load() != 0 && std::chrono::steady_clock::now() < released_by) {
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
  }
  CHECK(leases_live.load() == 0);
  CHECK(sessions_seen_at_release.load() == sessions_before + 1);

  // --- draining: refused, no lease issued, and durably silent ---
  draining.store(true, std::memory_order_release);
  const auto sessions_admitted = scalar(database_path, "SELECT count(*) FROM console_sessions;");
  const auto ledger_admitted   = scalar(database_path, "SELECT count(*) FROM rpc_requests;");
  const auto posts_admitted    = writer.posts();

  ::centurion::v1::CreateConsoleSessionRequest refused_create;
  refused_create.set_request_id("01990000-0000-7000-8000-0000000001a2");
  grpc::ClientContext                           refused_create_context;
  ::centurion::v1::CreateConsoleSessionResponse refused_create_response;
  const auto                                    refused_create_status =
      consoles->CreateConsoleSession(&refused_create_context, refused_create, &refused_create_response);
  REQUIRE_FALSE(refused_create_status.ok());
  CHECK(refused_create_status.error_code() == grpc::StatusCode::UNAVAILABLE);

  ::centurion::v1::SubmitConsoleInputRequest refused_submit;
  refused_submit.set_request_id("01990000-0000-7000-8000-0000000001a3");
  refused_submit.set_console_session_id(seeded->session().id());
  refused_submit.set_input("/models list");
  grpc::ClientContext                         refused_submit_context;
  ::centurion::v1::SubmitConsoleInputResponse refused_submit_response;
  const auto                                  refused_submit_status =
      consoles->SubmitConsoleInput(&refused_submit_context, refused_submit, &refused_submit_response);
  REQUIRE_FALSE(refused_submit_status.ok());
  CHECK(refused_submit_status.error_code() == grpc::StatusCode::UNAVAILABLE);

  // No second lease was ever issued, nothing was dispatched to the serialized
  // writer queue, and no durable row or ledger admission moved. "Durably silent" is
  // what lets the identical call be retried against the next host.
  CHECK(leases_issued.load() == 1);
  CHECK(leases_live.load() == 0);
  CHECK(writer.posts() == posts_admitted);
  CHECK(scalar(database_path, "SELECT count(*) FROM console_sessions;") == sessions_admitted);
  CHECK(scalar(database_path, "SELECT count(*) FROM console_entries;") == entries_before);
  CHECK(scalar(database_path, "SELECT count(*) FROM rpc_requests;") == ledger_admitted);
}

// Scenario (test spec 567): "Edge — concurrent mutations serialize on the writer
// executor". Verifies task:serve-console-mutations (5997). Concurrent
// SubmitConsoleInput calls against one console must produce strictly ordered,
// gapless sequences with no lost update — the property that fails when the
// mutating acceptors are routed to the multi-threaded blocking pool.
TEST_CASE("unix listener serializes concurrent console submissions into gapless sequences",
          "[grpc][unix][console][edge][writer]") {
  listener_harness harness;
  seed_model_catalog(harness.database_path);

  ::centurion::v1::CreateConsoleSessionRequest create_request;
  create_request.set_request_id("01990000-0000-7000-8000-000000000107");
  grpc::ClientContext                           create_context;
  ::centurion::v1::CreateConsoleSessionResponse created;
  REQUIRE(harness.consoles->CreateConsoleSession(&create_context, create_request, &created).ok());
  const auto session_id = created.session().id();

  constexpr std::size_t      submissions = 8;
  std::vector<std::jthread>  clients;
  std::vector<grpc::Status>  statuses(submissions);
  std::vector<std::uint64_t> observed(submissions, 0U);
  clients.reserve(submissions);
  for (std::size_t index = 0; index < submissions; ++index) {
    clients.emplace_back([&, index] {
      ::centurion::v1::SubmitConsoleInputRequest request;
      request.set_request_id(std::format("01990000-0000-7000-8000-00000000020{}", index));
      request.set_console_session_id(session_id);
      request.set_input("/models list");
      grpc::ClientContext                         context;
      ::centurion::v1::SubmitConsoleInputResponse response;
      statuses[index] = harness.consoles->SubmitConsoleInput(&context, request, &response);
      if (statuses[index].ok() && response.result().has_input_entry())
        observed[index] = response.result().input_entry().sequence();
    });
  }
  clients.clear(); // join every client

  for (std::size_t index = 0; index < submissions; ++index) {
    INFO(statuses[index].error_message());
    CHECK(statuses[index].ok());
  }

  // No lost update and no gap: the durable sequences are 1..N with no repeats,
  // which a concurrent (blocking-pool) writer cannot guarantee.
  const auto sequences = console_entry_sequences(harness.database_path, session_id);
  REQUIRE_FALSE(sequences.empty());
  for (std::size_t index = 0; index < sequences.size(); ++index) {
    CHECK(sequences[index] == static_cast<std::int64_t>(index) + 1);
  }
  // Every accepted submission reported a distinct input sequence.
  auto reported = observed;
  std::ranges::sort(reported);
  CHECK(std::ranges::adjacent_find(reported) == reported.end());
}

// Scenario (test spec 567): "Happy path — WatchConsole replays then follows over
// the Unix socket" and "Empty — a watch on a console with no entries replays
// nothing and stays open". Verifies task:serve-watch-console (5998).
TEST_CASE("unix listener replays then follows a console over the socket", "[grpc][unix][console][streaming][happy][empty]") {
  using namespace std::chrono_literals;
  listener_harness harness;
  seed_model_catalog(harness.database_path);

  ::centurion::v1::CreateConsoleSessionRequest create_request;
  create_request.set_request_id("01990000-0000-7000-8000-000000000108");
  grpc::ClientContext                           create_context;
  ::centurion::v1::CreateConsoleSessionResponse created;
  REQUIRE(harness.consoles->CreateConsoleSession(&create_context, create_request, &created).ok());
  const auto session_id = created.session().id();

  SECTION("an empty console replays nothing and the stream stays open") {
    ::centurion::v1::WatchConsoleRequest request;
    request.set_console_session_id(session_id);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 1s);
    auto                                  reader = harness.consoles->WatchConsole(&context, request);
    ::centurion::v1::WatchConsoleResponse response;
    // Nothing to replay, and the follow does not terminate on its own: the
    // client's own deadline is what ends it.
    CHECK_FALSE(reader->Read(&response));
    CHECK(reader->Finish().error_code() == grpc::StatusCode::DEADLINE_EXCEEDED);
  }

  SECTION("committed entries replay in order, then a later commit arrives on the same stream") {
    ::centurion::v1::SubmitConsoleInputRequest first;
    first.set_request_id("01990000-0000-7000-8000-000000000109");
    first.set_console_session_id(session_id);
    first.set_input("/models list");
    grpc::ClientContext                         first_context;
    ::centurion::v1::SubmitConsoleInputResponse first_response;
    REQUIRE(harness.consoles->SubmitConsoleInput(&first_context, first, &first_response).ok());
    // A command submission commits an input entry and may commit its result
    // entry too; the replay must reach whichever sequence is highest.
    const auto replayed_through = first_response.result().has_result_entry() ? first_response.result().result_entry().sequence()
                                                                             : first_response.result().input_entry().sequence();

    ::centurion::v1::WatchConsoleRequest watch;
    watch.set_console_session_id(session_id);
    grpc::ClientContext watch_context;
    watch_context.set_deadline(std::chrono::system_clock::now() + 30s);
    auto                                  reader = harness.consoles->WatchConsole(&watch_context, watch);
    ::centurion::v1::WatchConsoleResponse response;
    REQUIRE(reader->Read(&response));
    CHECK(response.entry().sequence() == 1U); // replay begins at the durable start

    // Drain the replay, then commit a new entry and read it off the SAME stream
    // without the client re-requesting anything.
    auto highest = response.entry().sequence();
    while (highest < replayed_through) {
      REQUIRE(reader->Read(&response));
      highest = response.entry().sequence();
    }

    ::centurion::v1::SubmitConsoleInputRequest second;
    second.set_request_id("01990000-0000-7000-8000-00000000010a");
    second.set_console_session_id(session_id);
    second.set_input("/models list");
    grpc::ClientContext                         second_context;
    ::centurion::v1::SubmitConsoleInputResponse second_response;
    REQUIRE(harness.consoles->SubmitConsoleInput(&second_context, second, &second_response).ok());

    REQUIRE(reader->Read(&response));
    CHECK(response.entry().sequence() > replayed_through);
    watch_context.TryCancel();
    static_cast<void>(reader->Finish());
  }
}

// Scenario (test spec 567): "Edge — a client disconnecting mid-stream cancels
// the follow". Verifies task:serve-watch-console (5998). The ported stream keeps
// the TLS listener's cancellation-on-disconnect wiring: AsyncNotifyWhenDone ->
// observe_stream_completion -> bridge->cancel(), so the producer's stop token
// trips and the terminal audit records cancellation rather than success.
TEST_CASE("unix WatchConsole cancellation trips the producer and records the canonical terminal audit outcome",
          "[grpc][unix][console][streaming][cancel][audit]") {
  using namespace std::chrono_literals;
  listener_harness harness;
  seed_model_catalog(harness.database_path);

  ::centurion::v1::CreateConsoleSessionRequest create_request;
  create_request.set_request_id("01990000-0000-7000-8000-00000000010b");
  grpc::ClientContext                           create_context;
  ::centurion::v1::CreateConsoleSessionResponse created;
  REQUIRE(harness.consoles->CreateConsoleSession(&create_context, create_request, &created).ok());

  ::centurion::v1::SubmitConsoleInputRequest submit;
  submit.set_request_id("01990000-0000-7000-8000-00000000010c");
  submit.set_console_session_id(created.session().id());
  submit.set_input("/models list");
  grpc::ClientContext                         submit_context;
  ::centurion::v1::SubmitConsoleInputResponse submitted;
  REQUIRE(harness.consoles->SubmitConsoleInput(&submit_context, submit, &submitted).ok());
  const auto replayed_through = submitted.result().has_result_entry() ? submitted.result().result_entry().sequence()
                                                                      : submitted.result().input_entry().sequence();

  ::centurion::v1::WatchConsoleRequest watch;
  watch.set_console_session_id(created.session().id());
  grpc::ClientContext watch_context;
  watch_context.set_deadline(std::chrono::system_clock::now() + 30s);
  auto                                  reader = harness.consoles->WatchConsole(&watch_context, watch);
  ::centurion::v1::WatchConsoleResponse response;
  // The whole replay is drained before cancelling, so the producer is parked in
  // the live follow rather than mid-push: cancelling a producer that still has
  // queued replay work is classified as bounded-delivery exhaustion, not
  // cancellation, on both transports (the classification lives in the shared
  // console service, not in either listener).
  std::uint64_t highest = 0;
  while (highest < replayed_through) {
    REQUIRE(reader->Read(&response));
    highest = response.entry().sequence();
  }

  watch_context.TryCancel();
  const auto status = reader->Finish();
  CHECK(status.error_code() == grpc::StatusCode::CANCELLED);

  auto audited = wait_for_audit_entry(harness.database_path, "WatchConsole", "cancelled");
  REQUIRE(audited.has_value());
  CHECK(audited->authorization_ == cstore::rpc_audit_authorization::allowed);
  // The audit records the redacted principal, never the mapped identity verbatim.
  CHECK(audited->principal_.starts_with("sha256:"));
  REQUIRE(audited->stream_termination_.has_value());
  CHECK(*audited->stream_termination_ == cstore::rpc_audit_stream_termination::cancelled);
}

// Scenario (test spec 567): "Happy path — WatchModels replays the model catalog
// over the Unix socket". Verifies task:serve-watch-models.
//
// The binding tech spec routes WatchModels on this transport in two places (the
// Operation table and the Decisions section, "ported the same way
// serve_watch_console is"), so it must be armed. Arming is load-bearing rather
// than cosmetic: `ConsoleService` is registered here, so a REGISTERED-but-
// unarmed method does not return Unimplemented — it queues at the transport
// with no consumer and hangs until the client's deadline (question 935, and the
// long note on the "never completes a deliberately unarmed console method" test
// below). A deadline is therefore set: if the acceptor is ever dropped, this
// fails as a timeout instead of hanging the suite.
TEST_CASE("unix listener replays the model catalog over the socket", "[grpc][unix][console][models][streaming][happy]") {
  using namespace std::chrono_literals;
  listener_harness harness;
  seed_model_catalog(harness.database_path);

  ::centurion::v1::WatchModelsRequest request;
  request.set_replay_only(true);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto                                 reader = harness.consoles->WatchModels(&context, request);
  ::centurion::v1::WatchModelsResponse response;
  std::vector<std::uint64_t>           revisions;
  while (reader->Read(&response)) {
    if (response.has_revision())
      revisions.push_back(response.revision().sequence());
  }
  const auto status = reader->Finish();
  INFO(status.error_message());
  REQUIRE(status.ok());

  // The seeded catalog activation is a committed revision, so a replay-only
  // watch must deliver at least it, in ascending sequence order.
  REQUIRE_FALSE(revisions.empty());
  CHECK(std::ranges::is_sorted(revisions));

  // The stream ran through the served acceptor on THIS transport, not through a
  // sibling listener: the terminal audit records the unix transport.
  auto audited = wait_for_audit_entry(harness.database_path, "WatchModels");
  REQUIRE(audited.has_value());
  CHECK(audited->transport_ == cstore::rpc_audit_transport::unix);
  CHECK(audited->authorization_ == cstore::rpc_audit_authorization::allowed);
}

// Scenario (test spec 567): "Happy path — closing a console over the Unix
// socket is idempotent". Verifies task:local-close-console. Also proves
// CloseConsoleSession's durable commit is routed to the serialized writer
// executor (Decision: mutations route to the writer executor).
TEST_CASE("unix listener closes a console over the socket idempotently on the writer executor",
          "[grpc][unix][console][happy][writer]") {
  listener_harness harness;

  // Seeded over the socket through the armed `serve_create_console` acceptor,
  // so create-then-close runs entirely on the served surface.
  ::centurion::v1::CreateConsoleSessionRequest create_request;
  create_request.set_request_id("01990000-0000-7000-8000-0000000000f4");
  grpc::ClientContext                           create_context;
  ::centurion::v1::CreateConsoleSessionResponse created;
  const auto create_status = harness.consoles->CreateConsoleSession(&create_context, create_request, &created);
  INFO(create_status.error_message());
  REQUIRE(create_status.ok());

  ::centurion::v1::CloseConsoleSessionRequest close_request;
  close_request.set_request_id("01990000-0000-7000-8000-0000000000f5");
  close_request.set_console_session_id(created.session().id());

  grpc::ClientContext                          first_context;
  ::centurion::v1::CloseConsoleSessionResponse first_response;
  const auto first_status = harness.consoles->CloseConsoleSession(&first_context, close_request, &first_response);
  INFO(first_status.error_message());
  REQUIRE(first_status.ok());
  CHECK(first_response.session().status() == ::centurion::v1::CONSOLE_SESSION_STATUS_CLOSED);

  grpc::ClientContext                          replay_context;
  ::centurion::v1::CloseConsoleSessionResponse replay_response;
  const auto replay_status = harness.consoles->CloseConsoleSession(&replay_context, close_request, &replay_response);
  INFO(replay_status.error_message());
  REQUIRE(replay_status.ok());
  CHECK(message_equal(first_response.session(), replay_response.session()));
}

// Proves CloseConsoleSession is routed to the serialized writer executor, not
// the blocking pool: a saturated writer queue must fail the call with the
// canonical resource-exhausted status rather than committing off-queue.
TEST_CASE("unix listener fails CloseConsoleSession with resource exhaustion when the writer queue is saturated",
          "[grpc][unix][console][writer-queue]") {
  temp_runtime runtime;
  const auto   database_path = runtime.dir / "state.db";
  seed_database(database_path);
  const std::vector<std::string> scopes{"centurion.local.v1"};

  ::centurion::v1::CreateConsoleSessionRequest create_request;
  create_request.set_request_id("01990000-0000-7000-8000-0000000000f6");
  auto created = cdaemon::local_create_console(database_path, create_request, mapped_principal, scopes);
  REQUIRE(created.has_value());

  casync::io_executor       io;
  casync::blocking_executor blocking;
  saturated_executor        writer;
  cs::console_engine        consoles_engine(database_path);
  auto                      listener_created = cdaemon::unix_listener::create({
      .socket_            = runtime.socket(),
      .principal_         = std::string(mapped_principal),
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
      .console_engine_    = &consoles_engine,
  });
  INFO((listener_created.has_value() ? std::string{} : listener_created.error()));
  REQUIRE(listener_created.has_value());
  auto listener = std::move(*listener_created);
  auto channel =
      grpc::CreateChannel(std::format("unix:{}", listener->socket_path().string()), grpc::InsecureChannelCredentials());
  auto consoles = ::centurion::v1::ConsoleService::NewStub(channel);

  ::centurion::v1::CloseConsoleSessionRequest close_request;
  close_request.set_request_id("01990000-0000-7000-8000-0000000000f7");
  close_request.set_console_session_id(created->session().id());
  grpc::ClientContext                          context;
  ::centurion::v1::CloseConsoleSessionResponse response;
  const auto                                   status = consoles->CloseConsoleSession(&context, close_request, &response);
  REQUIRE_FALSE(status.ok());
  CHECK(status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED);
  CHECK(writer.posts() == 1);
}

// Scenario (test spec 567): "Happy path — the model operations answer over
// the Unix socket". Verifies task:serve-model-operations. ListModels,
// ExplainModel, and GetConsoleModelSelection are reads on the blocking pool;
// SelectConsoleModel is a mutation on the writer executor.
TEST_CASE("unix listener answers the model operations over the socket", "[grpc][unix][console][models][happy]") {
  listener_harness harness;
  seed_model_catalog(harness.database_path);

  // Seeded over the socket through the armed `serve_create_console` acceptor,
  // so the model operations are exercised against a session this listener
  // itself admitted.
  ::centurion::v1::CreateConsoleSessionRequest create_request;
  create_request.set_request_id("01990000-0000-7000-8000-0000000000f8");
  grpc::ClientContext                           create_context;
  ::centurion::v1::CreateConsoleSessionResponse created;
  const auto create_status = harness.consoles->CreateConsoleSession(&create_context, create_request, &created);
  INFO(create_status.error_message());
  REQUIRE(create_status.ok());

  ::centurion::v1::ListModelsRequest  list_request;
  grpc::ClientContext                 list_context;
  ::centurion::v1::ListModelsResponse list_response;
  const auto                          list_status = harness.consoles->ListModels(&list_context, list_request, &list_response);
  INFO(list_status.error_message());
  REQUIRE(list_status.ok());
  REQUIRE_FALSE(list_response.models().empty());
  const auto provider = list_response.models(0).provider();
  const auto model    = list_response.models(0).model();

  ::centurion::v1::ExplainModelRequest explain_request;
  explain_request.set_provider(provider);
  explain_request.set_model(model);
  grpc::ClientContext                   explain_context;
  ::centurion::v1::ExplainModelResponse explain_response;
  const auto explain_status = harness.consoles->ExplainModel(&explain_context, explain_request, &explain_response);
  INFO(explain_status.error_message());
  REQUIRE(explain_status.ok());
  CHECK(explain_response.explanation().entry().provider() == provider);
  CHECK(explain_response.explanation().entry().model() == model);

  ::centurion::v1::GetConsoleModelSelectionRequest current_request;
  current_request.set_console_session_id(created.session().id());
  grpc::ClientContext                               current_context;
  ::centurion::v1::GetConsoleModelSelectionResponse current_response;
  const auto current_status = harness.consoles->GetConsoleModelSelection(&current_context, current_request, &current_response);
  INFO(current_status.error_message());
  REQUIRE(current_status.ok());
  const auto expected_revision = current_response.selection().revision();

  ::centurion::v1::SelectConsoleModelRequest select_request;
  select_request.set_request_id("01990000-0000-7000-8000-0000000000f9");
  select_request.set_console_session_id(created.session().id());
  select_request.set_expected_revision(expected_revision);
  select_request.set_mode(::centurion::v1::CONSOLE_MODEL_SELECTION_MODE_PINNED);
  select_request.set_provider(provider);
  select_request.set_model(model);
  grpc::ClientContext                         select_context;
  ::centurion::v1::SelectConsoleModelResponse select_response;
  const auto select_status = harness.consoles->SelectConsoleModel(&select_context, select_request, &select_response);
  INFO(select_status.error_message());
  REQUIRE(select_status.ok());
  CHECK(select_response.selection().provider() == provider);
  CHECK(select_response.selection().model() == model);
}

// Scenario 2932 for the owner-only Unix listener (task 6809, decision 1096).
//
// Before this check the Unix listener was the one transport of the four that would
// start against half a boundary: a composition could set `admission_` and leave
// `quiescence_` empty, and the listener would drain against new submissions while
// leaving CancelRun and the four console mutations ungated -- silently, because an
// empty probe legitimately means "no host lifecycle" and nothing could tell the two
// apart at runtime.
//
// Deleting the check in `unix_listener::create` fails this.
TEST_CASE("a half-wired probe pair is refused at unix listener construction", "[grpc][unix][drain][composition][SCN-2932]") {
  temp_runtime runtime;
  const auto   database_path = runtime.dir / "state.db";
  seed_database(database_path);

  casync::io_executor       io;
  casync::blocking_executor blocking;
  casync::thread_executor   writer;
  cs::console_engine        consoles_engine(database_path);

  const auto admission  = []() -> cs::admission_lease { return std::make_shared<int>(1); };
  const auto quiescence = []() -> cs::quiescence_lease { return std::make_shared<int>(1); };

  const auto compose = [&](cs::admission_probe admission_probe, cs::quiescence_probe quiescence_probe) {
    return cdaemon::unix_listener::create({
        .socket_            = runtime.socket(),
        .principal_         = std::string(mapped_principal),
        .scopes_            = {"centurion.local.v1"},
        .database_path_     = database_path,
        .io_executor_       = &io,
        .blocking_executor_ = &blocking,
        .writer_executor_   = &writer,
        .console_engine_    = &consoles_engine,
        .admission_         = std::move(admission_probe),
        .quiescence_        = std::move(quiescence_probe),
    });
  };

  auto admission_only = compose(admission, {});
  REQUIRE_FALSE(admission_only.has_value());
  CHECK(admission_only.error() == "unix listener requires both host lifecycle probes or neither");

  auto quiescence_only = compose({}, quiescence);
  REQUIRE_FALSE(quiescence_only.has_value());
  CHECK(quiescence_only.error() == "unix listener requires both host lifecycle probes or neither");

  auto both = compose(admission, quiescence);
  INFO((both.has_value() ? std::string{} : both.error()));
  REQUIRE(both.has_value());
  (*both)->shutdown();
}

// Scenario 2933 for the owner-only Unix listener: the pair defaults to empty, and
// an empty pair permits everything -- which is what every embedded, test and CLI
// composition that owns no host lifecycle relies on. The construction check above
// must not turn "no probes" into a startup failure.
TEST_CASE("a unix composition that sets no probe admits and permits everything, exactly as before",
          "[grpc][unix][drain][composition][SCN-2933]") {
  const cdaemon::unix_listener::config defaults{};
  CHECK_FALSE(static_cast<bool>(defaults.admission_));
  CHECK_FALSE(static_cast<bool>(defaults.quiescence_));

  temp_runtime runtime;
  const auto   database_path = runtime.dir / "state.db";
  seed_database(database_path);

  casync::io_executor       io;
  casync::blocking_executor blocking;
  casync::thread_executor   writer;
  cs::console_engine        consoles_engine(database_path);

  auto created = cdaemon::unix_listener::create({
      .socket_            = runtime.socket(),
      .principal_         = std::string(mapped_principal),
      .scopes_            = {"centurion.local.v1"},
      .database_path_     = database_path,
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
      .writer_executor_   = &writer,
      .console_engine_    = &consoles_engine,
  });
  INFO((created.has_value() ? std::string{} : created.error()));
  REQUIRE(created.has_value());
  auto listener = std::move(*created);

  auto channel =
      grpc::CreateChannel(std::format("unix:{}", listener->socket_path().string()), grpc::InsecureChannelCredentials());
  auto consoles = ::centurion::v1::ConsoleService::NewStub(channel);

  ::centurion::v1::CreateConsoleSessionRequest request;
  request.set_request_id("01990000-0000-7000-8000-0000000001b1");
  request.set_title("unprobed");
  grpc::ClientContext                           context;
  ::centurion::v1::CreateConsoleSessionResponse response;
  const auto                                    status = consoles->CreateConsoleSession(&context, request, &response);
  INFO(status.error_message());
  CHECK(status.ok());
}
