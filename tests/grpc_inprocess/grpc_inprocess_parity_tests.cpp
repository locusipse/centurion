/**
 * @file
 * @brief Verifies semantic parity between embedded and in-process gRPC calls.
 *
 * The scenario compares canonical statuses, payloads, idempotency, audit evidence, deadlines, cancellation, and watch
 * behavior so the in-process adapter cannot diverge from the reference service path.
 */

// Scenario 1966 — "Happy path: embedded and in-process gRPC are semantically
// identical" (task 5291, ADR-0032 "Transport parity, identity, and secure
// configuration" + "One application authority and one semantic contract").
//
// This harness sends identical authorized reads, mutations, errors, and streams
// through BOTH the embedded application adapter and the in-process gRPC adapter
// and asserts they produce identical normalized application outcomes. Both paths
// route through the ONE shared `centurion::service::dispatch_*` boundary onto the
// ONE owning `run_service`, so parity is structural; what this proves is that the
// in-process gRPC transport itself — Protobuf serialization, the completion
// queue, async coroutine dispatch, and canonical-error/status mapping — perturbs
// none of it.
//
// The asserted invariants (the scenario-1966 verification set):
//   * normalized domain responses (StartRun, GetRun) are field-equal;
//   * canonical error mapping (not_found, invalid_argument) yields an identical
//     ErrorDetail;
//   * the authorization context is identical (both present the trusted embedded
//     principal against the identical embedded composition);
//   * applied limits are identical (an over-limit request is rejected with the
//     same canonical error class on both);
//   * request-ledger / idempotency replay is identical across transports (a
//     repeated request id replays the same durable run, whichever transport
//     created it first);
//   * WatchRun stream event ordering is identical (same events, same order).
//
// ADR-0032 audit parity is asserted below at the same shared dispatch boundary:
// adapters contribute only their normalized ingress transport, never a distinct
// audit or application authority.

#include "embedded_reference.hpp"
#include "inprocess_server.hpp"
#include "rpc_dispatch.hpp"
#include "run_service.hpp"

#include <catch2/catch_test_macros.hpp>

import centurion.async;
import centurion.runtime.policy;
import centurion.store;

#include "centurion/v1/run.grpc.pb.h"

#include <array>
#include <atomic>
#include <centurion/v1/common.pb.h>
#include <centurion/v1/run.pb.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <google/protobuf/util/message_differencer.h>
#include <grpcpp/grpcpp.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace cs      = centurion::service;
namespace cstore  = centurion::store;
namespace casync  = centurion::async;
namespace cdaemon = centurion::daemon;

using ::google::protobuf::util::MessageDifferencer;

constexpr std::string_view definition_id = "01990000-0000-7000-8000-0000000000d1";
constexpr std::string_view stream_run_id = "01990000-0000-7000-8000-0000000000f1";
constexpr std::string_view stream_run_ev = "01990000-0000-7000-8000-0000000000f0";

auto fixed_time() -> cstore::timestamp {
  return cstore::timestamp(std::chrono::milliseconds(1'750'000'000'123));
}

auto message_equal(const ::google::protobuf::Message& lhs, const ::google::protobuf::Message& rhs) -> bool {
  return MessageDifferencer::Equals(lhs, rhs);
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

// A pass-through executor that counts admissions and forwards to a real inner
// executor. It lets a test observe which executor a listener routes an RPC to:
// a mutation must be admitted to the serialized writer queue, a read must not
// (ADR-0032 "SQLite mutations use the serialized writer queue").
class recording_executor final : public casync::executor {
  casync::executor*        _inner;
  std::atomic<std::size_t> _posts{0};

public:
  explicit recording_executor(casync::executor* inner) : _inner(inner) {
  }

  [[nodiscard]] auto posts() const -> std::size_t {
    return _posts.load(std::memory_order_acquire);
  }

  auto try_post(casync::work_item work) -> casync::schedule_status override {
    _posts.fetch_add(1, std::memory_order_acq_rel);
    return _inner->try_post(std::move(work));
  }

  auto try_post_at(std::chrono::steady_clock::time_point deadline, casync::work_item work)
      -> std::expected<casync::timer_registration, casync::schedule_status> override {
    return _inner->try_post_at(deadline, std::move(work));
  }

  [[nodiscard]] auto now() const -> std::chrono::steady_clock::time_point override {
    return _inner->now();
  }

  auto run_one() -> bool override {
    return _inner->run_one();
  }
};

// A writer queue that refuses every admission. It proves a mutation never
// falls back to an independently opened SQLite connection when the daemon's
// serialized writer queue is full.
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

// --- database fixture --------------------------------------------------------

auto migrate(cstore::database& connection) -> void {
  auto migrations = cstore::migrator::load(CENTURION_MIGRATIONS);
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
}

auto insert_definition(cstore::workflow_repository& repository) -> void {
  auto inserted = repository.insert_definition(cstore::workflow_definition{
      .id_                    = std::string(definition_id),
      .name_                  = "grpc-inprocess-parity",
      .version_               = 1,
      .source_                = "return workflow.complete({ ok = true })\n",
      .source_sha256_         = std::string(64, 'c'),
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
  const auto [policy_snapshot, budget_snapshot] = configured_snapshots();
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
  (*request.mutable_input()->mutable_fields())["goal"].set_string_value("parity");
  request.set_auto_resume(true);
  return request;
}

// The whole harness: one migrated database, one running in-process server, and a
// synchronous client stub over its in-process channel. Declaration order fixes a
// safe teardown: the stub/channel are released before the server shuts down, and
// the server shuts down (joining every gRPC-owned thread) before its executors.
struct parity_harness {
  std::filesystem::path                              directory;
  std::filesystem::path                              database_path;
  casync::io_executor                                io;
  casync::blocking_executor                          blocking;
  casync::thread_executor                            writer; // declared before `server` so it outlives the server's shutdown
  std::unique_ptr<cdaemon::inprocess_server>         server;
  std::shared_ptr<grpc::Channel>                     channel;
  std::unique_ptr<::centurion::v1::RunService::Stub> stub;

  explicit parity_harness(std::string policy_snapshot = {}, std::string budget_snapshot = {})
      : directory(std::filesystem::temp_directory_path() /
                  std::format("centurion-grpc-inprocess-{}", static_cast<const void*>(this))),
        database_path(directory / "state.db") {
    std::filesystem::create_directories(directory);
    {
      auto database = cstore::database::open(cstore::options{.path_ = database_path, .create_ = true});
      REQUIRE(database.has_value());
      migrate(*database);
      cstore::workflow_repository repository(*database);
      insert_definition(repository);
      // A run with a deterministic ordered event history for the stream scenario.
      create_run(repository, stream_run_id, stream_run_ev);
      commit_status_changed(repository, stream_run_id, cstore::run_status::pending, cstore::run_status::runnable, 1,
                            "01990000-0000-7000-8000-0000000000f2");
      commit_status_changed(repository, stream_run_id, cstore::run_status::runnable, cstore::run_status::running, 2,
                            "01990000-0000-7000-8000-0000000000f3");
      commit_completed(repository, stream_run_id, 3, "01990000-0000-7000-8000-0000000000f4");
    }
    auto created = cdaemon::inprocess_server::create({.database_path_     = database_path,
                                                      .policy_snapshot_   = std::move(policy_snapshot),
                                                      .budget_snapshot_   = std::move(budget_snapshot),
                                                      .io_executor_       = &io,
                                                      .blocking_executor_ = &blocking,
                                                      .writer_executor_   = &writer});
    INFO((created.has_value() ? std::string{} : created.error()));
    REQUIRE(created.has_value());
    server  = std::move(*created);
    channel = server->in_process_channel();
    stub    = ::centurion::v1::RunService::NewStub(channel);
  }

  ~parity_harness() {
    stub.reset();
    channel.reset();
    server.reset();
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
  }

  parity_harness(const parity_harness&)                    = delete;
  auto operator=(const parity_harness&) -> parity_harness& = delete;
};

// The parity reference is the embedded RunService adapter exposed by the adapter
// library: it opens its own SQLite handle, builds the minimal embedded
// `run_service` composition, and routes through the same shared dispatch
// boundary the in-process gRPC handler uses on its server side.

} // namespace

TEST_CASE("in-process gRPC and embedded calls each persist one equivalent redacted RPC audit entry",
          "[grpc][inprocess][parity][audit]") {
  parity_harness      harness;
  cs::get_run_request request;
  request.set_run_id(std::string(stream_run_id));

  REQUIRE(cdaemon::embedded_get_run(harness.database_path, request).has_value());
  grpc::ClientContext             context;
  ::centurion::v1::GetRunResponse response;
  REQUIRE(harness.stub->GetRun(&context, request, &response).ok());

  auto database = cstore::database::open(cstore::options{.path_ = harness.database_path, .create_ = false});
  REQUIRE(database.has_value());
  cstore::rpc_audit_repository audit(*database);
  auto                         entries = audit.entries();
  REQUIRE(entries.has_value());
  REQUIRE(entries->size() == 2U);
  const auto& embedded  = entries->at(0);
  const auto& inprocess = entries->at(1);
  CHECK(embedded.transport_ == cstore::rpc_audit_transport::embedded);
  CHECK(inprocess.transport_ == cstore::rpc_audit_transport::grpc_in_process);
  CHECK(embedded.service_ == inprocess.service_);
  CHECK(embedded.method_ == inprocess.method_);
  CHECK(embedded.authorization_ == inprocess.authorization_);
  CHECK(embedded.status_code_ == inprocess.status_code_);
  CHECK(embedded.peer_json_ == "{}");
  CHECK(inprocess.peer_json_ == "{}");
  CHECK(embedded.principal_ == inprocess.principal_);
  CHECK(embedded.principal_.starts_with("sha256:"));
  CHECK(embedded.principal_.find(cs::run_service::embedded_principal) == std::string::npos);
}

TEST_CASE("in-process gRPC StartRun mutation and request-ledger replay match the embedded adapter", "[grpc][inprocess][parity]") {
  parity_harness harness;

  const auto request = make_start_request("01990000-0000-7000-8000-000000000a01");

  // Embedded creates the durable run; gRPC repeats the identical request id and
  // must replay the same durable run through the request ledger.
  auto embedded = cdaemon::embedded_start_run(harness.database_path, request);
  REQUIRE(embedded.has_value());

  grpc::ClientContext               context;
  ::centurion::v1::StartRunResponse grpc_response;
  const auto                        status = harness.stub->StartRun(&context, request, &grpc_response);
  INFO(status.error_message());
  REQUIRE(status.ok());

  // Same durable run, same status, same committed sequence, whichever transport
  // created it — the idempotency replay is transport-independent.
  CHECK(grpc_response.run().id() == embedded->run().id());
  CHECK(message_equal(*embedded, grpc_response));

  SECTION("the gRPC transport can create and the embedded adapter replays it") {
    const auto                        second = make_start_request("01990000-0000-7000-8000-000000000a02");
    grpc::ClientContext               second_context;
    ::centurion::v1::StartRunResponse grpc_created;
    const auto                        created = harness.stub->StartRun(&second_context, second, &grpc_created);
    REQUIRE(created.ok());

    auto replayed = cdaemon::embedded_start_run(harness.database_path, second);
    REQUIRE(replayed.has_value());
    CHECK(message_equal(grpc_created, *replayed));
  }
}

TEST_CASE("in-process StartRun persists the frozen configured admission snapshots", "[grpc][inprocess][configuration]") {
  auto [policy, budget] = configured_snapshots();
  parity_harness                    harness(policy, budget);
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

TEST_CASE("in-process gRPC GetRun read matches the embedded adapter", "[grpc][inprocess][parity]") {
  parity_harness harness;

  // Establish a durable run first.
  const auto start   = make_start_request("01990000-0000-7000-8000-000000000b01");
  auto       started = cdaemon::embedded_start_run(harness.database_path, start);
  REQUIRE(started.has_value());
  const auto run_id = started->run().id();

  ::centurion::v1::GetRunRequest request;
  request.set_run_id(run_id);

  auto embedded = cdaemon::embedded_get_run(harness.database_path, request);
  REQUIRE(embedded.has_value());

  grpc::ClientContext             context;
  ::centurion::v1::GetRunResponse grpc_response;
  const auto                      status = harness.stub->GetRun(&context, request, &grpc_response);
  INFO(status.error_message());
  REQUIRE(status.ok());

  CHECK(message_equal(*embedded, grpc_response));
}

TEST_CASE("in-process gRPC canonical errors match the embedded adapter", "[grpc][inprocess][parity]") {
  parity_harness harness;

  SECTION("not_found for an absent run") {
    ::centurion::v1::GetRunRequest request;
    request.set_run_id("01990000-0000-7000-8000-000000000cff");

    auto embedded = cdaemon::embedded_get_run(harness.database_path, request);
    REQUIRE_FALSE(embedded.has_value());

    grpc::ClientContext             context;
    ::centurion::v1::GetRunResponse grpc_response;
    const auto                      status = harness.stub->GetRun(&context, request, &grpc_response);
    REQUIRE_FALSE(status.ok());

    ::centurion::v1::ErrorDetail grpc_detail;
    REQUIRE(grpc_detail.ParseFromString(status.error_details()));
    CHECK(message_equal(embedded.error().detail(), grpc_detail));
    CHECK(grpc_detail.code() == ::centurion::v1::ERROR_CODE_NOT_FOUND);
  }

  SECTION("invalid_argument for a StartRun missing its request id") {
    auto request = make_start_request("");

    auto embedded = cdaemon::embedded_start_run(harness.database_path, request);
    REQUIRE_FALSE(embedded.has_value());

    grpc::ClientContext               context;
    ::centurion::v1::StartRunResponse grpc_response;
    const auto                        status = harness.stub->StartRun(&context, request, &grpc_response);
    REQUIRE_FALSE(status.ok());

    ::centurion::v1::ErrorDetail grpc_detail;
    REQUIRE(grpc_detail.ParseFromString(status.error_details()));
    CHECK(message_equal(embedded.error().detail(), grpc_detail));
    CHECK(embedded.error().code() == cs::error_code::invalid_argument);
  }
}

TEST_CASE("in-process adapter exposes malformed deadline cancellation and replay outcomes without mutation",
          "[grpc][inprocess][parity][negative]") {
  parity_harness harness;

  SECTION("malformed mutation") {
    auto embedded = cdaemon::embedded_start_run(harness.database_path, make_start_request(""));
    REQUIRE_FALSE(embedded.has_value());
    grpc::ClientContext               context;
    ::centurion::v1::StartRunResponse response;
    const auto                        status = harness.stub->StartRun(&context, make_start_request(""), &response);
    REQUIRE(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    ::centurion::v1::ErrorDetail detail;
    REQUIRE(detail.ParseFromString(status.error_details()));
    CHECK(message_equal(detail, embedded.error().detail()));
  }

  SECTION("expired deadline") {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() - std::chrono::seconds(1));
    ::centurion::v1::StartRunResponse response;
    const auto status = harness.stub->StartRun(&context, make_start_request("01990000-0000-7000-8000-000000000d02"), &response);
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

  SECTION("cross-adapter replay remains field-identical") {
    const auto                        request = make_start_request("01990000-0000-7000-8000-000000000d03");
    grpc::ClientContext               context;
    ::centurion::v1::StartRunResponse created;
    REQUIRE(harness.stub->StartRun(&context, request, &created).ok());
    auto replay = cdaemon::embedded_start_run(harness.database_path, request);
    REQUIRE(replay.has_value());
    CHECK(message_equal(created, *replay));
  }

  SECTION("unsupported field masks fail the shared contract explicitly") {
    CHECK_FALSE(cs::rpc_semantics(cs::rpc_operation::start_run).accepts_field_mask_);
    const std::vector<std::string_view> requested{"status"};
    const std::vector<std::string_view> allowlist{"status"};
    const std::vector<std::string_view> immutable;
    const auto                          rejected = cs::validate_field_mask(requested, allowlist, immutable, false);
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code() == cs::error_code::invalid_argument);
  }
}

TEST_CASE("in-process gRPC applies the same request-size limit as the embedded adapter", "[grpc][inprocess][parity]") {
  parity_harness harness;

  const auto limit = cs::rpc_semantics(cs::rpc_operation::start_run).maximum_request_bytes_;
  // Keep the payload above the application limit but below gRPC's default 4 MiB
  // receive ceiling, so the request reaches the shared gate rather than being
  // rejected by the transport itself. This corpus must never turn an unavailable
  // isolating window into a passing no-op: a changed policy must either keep this
  // case observable or update the adapter's explicit message-limit contract.
  REQUIRE(limit + 4096U < 3U * 1024U * 1024U);

  auto request = make_start_request("01990000-0000-7000-8000-000000000d01");
  (*request.mutable_input()->mutable_fields())["pad"].set_string_value(std::string(limit + 4096U, 'x'));

  auto embedded = cdaemon::embedded_start_run(harness.database_path, request);
  REQUIRE_FALSE(embedded.has_value());
  CHECK(embedded.error().code() == cs::error_code::resource_exhausted);

  grpc::ClientContext               context;
  ::centurion::v1::StartRunResponse grpc_response;
  const auto                        status = harness.stub->StartRun(&context, request, &grpc_response);
  REQUIRE_FALSE(status.ok());

  ::centurion::v1::ErrorDetail grpc_detail;
  REQUIRE(grpc_detail.ParseFromString(status.error_details()));
  CHECK(message_equal(embedded.error().detail(), grpc_detail));
  CHECK(grpc_detail.code() == ::centurion::v1::ERROR_CODE_RESOURCE_EXHAUSTED);
}

TEST_CASE("in-process gRPC server refuses to start without the serialized writer executor", "[grpc][inprocess][writer-queue]") {
  // The mutating RPC path (StartRun) requires the daemon's one serialized writer
  // executor; a null writer cannot serialize durable commits, so the server must
  // fail closed rather than admit mutations off-queue (follow-up 5500).
  const auto directory     = std::filesystem::temp_directory_path() / "centurion-grpc-inprocess-nowriter";
  const auto database_path = directory / "state.db";
  std::filesystem::create_directories(directory);
  {
    auto database = cstore::database::open(cstore::options{.path_ = database_path, .create_ = true});
    REQUIRE(database.has_value());
    migrate(*database);
  }
  casync::io_executor       io;
  casync::blocking_executor blocking;
  auto                      created = cdaemon::inprocess_server::create(
      {.database_path_ = database_path, .io_executor_ = &io, .blocking_executor_ = &blocking, .writer_executor_ = nullptr});
  CHECK_FALSE(created.has_value());

  std::error_code ignored;
  std::filesystem::remove_all(directory, ignored);
}

TEST_CASE("in-process gRPC routes a StartRun mutation to the serialized writer queue and a GetRun read off it",
          "[grpc][inprocess][writer-queue]") {
  // Prove the routing directly: the mutating StartRun is admitted to the writer
  // executor, the non-mutating GetRun is not (it runs on the blocking pool). The
  // writer executor is the daemon's single serialized thread_executor, so every
  // admitted mutation is serialized through the one writer queue (ADR-0032,
  // follow-up 5500). No second application authority exists: both RPCs still
  // route through the one shared embedded dispatch boundary onto run_service.
  const auto directory     = std::filesystem::temp_directory_path() / "centurion-grpc-inprocess-routing";
  const auto database_path = directory / "state.db";
  std::filesystem::create_directories(directory);
  {
    auto database = cstore::database::open(cstore::options{.path_ = database_path, .create_ = true});
    REQUIRE(database.has_value());
    migrate(*database);
    cstore::workflow_repository repository(*database);
    insert_definition(repository);
  }

  casync::io_executor       io;
  casync::blocking_executor blocking;
  casync::thread_executor   writer_backend;
  recording_executor        writer(&writer_backend);

  auto created = cdaemon::inprocess_server::create(
      {.database_path_ = database_path, .io_executor_ = &io, .blocking_executor_ = &blocking, .writer_executor_ = &writer});
  REQUIRE(created.has_value());
  auto server  = std::move(*created);
  auto channel = server->in_process_channel();
  auto stub    = ::centurion::v1::RunService::NewStub(channel);

  // A StartRun mutation must be admitted to the recording writer executor.
  const auto start = make_start_request("01990000-0000-7000-8000-000000000e01");
  {
    grpc::ClientContext               context;
    ::centurion::v1::StartRunResponse response;
    const auto                        status = stub->StartRun(&context, start, &response);
    INFO(status.error_message());
    REQUIRE(status.ok());
  }
  const auto writer_posts_after_mutation = writer.posts();
  CHECK(writer_posts_after_mutation >= 1);

  // A GetRun read must NOT touch the writer executor — it runs on the blocking pool.
  const auto run_id = [&] {
    grpc::ClientContext               context;
    ::centurion::v1::StartRunResponse response;
    // Replay the same request id to fetch the run id without another mutation path.
    REQUIRE(stub->StartRun(&context, start, &response).ok());
    return response.run().id();
  }();
  const auto writer_posts_before_read = writer.posts();
  {
    ::centurion::v1::GetRunRequest request;
    request.set_run_id(run_id);
    grpc::ClientContext             context;
    ::centurion::v1::GetRunResponse response;
    const auto                      status = stub->GetRun(&context, request, &response);
    INFO(status.error_message());
    REQUIRE(status.ok());
  }
  CHECK(writer.posts() == writer_posts_before_read);

  stub.reset();
  channel.reset();
  server.reset();
  std::error_code ignored;
  std::filesystem::remove_all(directory, ignored);
}

TEST_CASE("in-process gRPC fails a StartRun with resource exhaustion when the serialized writer queue is saturated",
          "[grpc][inprocess][writer-queue]") {
  // The only permitted mutation route is the daemon's serialized writer queue.
  // If that queue cannot admit work, StartRun must surface the canonical
  // RESOURCE_EXHAUSTED result; executing embedded_start_run on any other thread
  // or a fresh SQLite connection would incorrectly succeed.
  const auto directory     = std::filesystem::temp_directory_path() / "centurion-grpc-inprocess-writer-saturated";
  const auto database_path = directory / "state.db";
  std::filesystem::create_directories(directory);
  {
    auto database = cstore::database::open(cstore::options{.path_ = database_path, .create_ = true});
    REQUIRE(database.has_value());
    migrate(*database);
    cstore::workflow_repository repository(*database);
    insert_definition(repository);
  }

  casync::io_executor       io;
  casync::blocking_executor blocking;
  saturated_executor        writer;
  auto                      created = cdaemon::inprocess_server::create(
      {.database_path_ = database_path, .io_executor_ = &io, .blocking_executor_ = &blocking, .writer_executor_ = &writer});
  REQUIRE(created.has_value());
  auto server  = std::move(*created);
  auto channel = server->in_process_channel();
  auto stub    = ::centurion::v1::RunService::NewStub(channel);

  grpc::ClientContext               context;
  ::centurion::v1::StartRunResponse response;
  const auto status = stub->StartRun(&context, make_start_request("01990000-0000-7000-8000-000000000e02"), &response);

  REQUIRE_FALSE(status.ok());
  CHECK(status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED);
  CHECK(writer.posts() == 1);
  CHECK(response.run().id().empty());
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(status.error_details()));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_RESOURCE_EXHAUSTED);

  stub.reset();
  channel.reset();
  server.reset();
  std::error_code ignored;
  std::filesystem::remove_all(directory, ignored);
}

TEST_CASE("in-process gRPC WatchRun replay streams the same events in the same order as the embedded adapter",
          "[grpc][inprocess][parity]") {
  parity_harness harness;

  ::centurion::v1::WatchRunRequest request;
  request.set_run_id(std::string(stream_run_id));
  request.set_after_sequence(0);
  request.set_replay_only(true);

  auto embedded = cdaemon::embedded_watch_run(harness.database_path, request);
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

  // Same number of events, each field-equal, in strictly increasing sequence.
  REQUIRE(streamed.size() == embedded->size());
  std::uint64_t previous = 0;
  for (std::size_t index = 0; index < streamed.size(); ++index) {
    CHECK(message_equal((*embedded)[index], streamed[index]));
    const auto sequence = streamed[index].event().sequence();
    CHECK(sequence > previous);
    previous = sequence;
  }
}

TEST_CASE("in-process WatchRun gates cursor-stable keepalives behind the additive request opt-in",
          "[grpc][inprocess][keepalive][compatibility]") {
  using namespace std::chrono_literals;
  parity_harness             harness;
  constexpr std::string_view idle_run_id = "01990000-0000-7000-8000-0000000000d1";
  auto                       database = cstore::database::open(cstore::options{.path_ = harness.database_path, .create_ = false});
  REQUIRE(database.has_value());
  cstore::workflow_repository repository(*database);
  create_run(repository, idle_run_id, "01990000-0000-7000-8000-0000000000d2");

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

  auto events = repository.events(idle_run_id, 0U);
  REQUIRE(events.has_value());
  CHECK(events->size() == 1U);
}

TEST_CASE("in-process gRPC WatchRun records one internal audit outcome for a non-resumable oversized replay item",
          "[grpc][inprocess][parity][audit][adr-0034]") {
  parity_harness             harness;
  constexpr std::string_view oversized_run_id = "01990000-0000-7000-8000-0000000000c1";
  {
    auto database = cstore::database::open(cstore::options{.path_ = harness.database_path, .create_ = false});
    REQUIRE(database.has_value());
    cstore::workflow_repository repository(*database);
    create_run(repository, oversized_run_id, "01990000-0000-7000-8000-0000000000c2");
    commit_status_changed(repository, oversized_run_id, cstore::run_status::pending, cstore::run_status::runnable, 1,
                          "01990000-0000-7000-8000-0000000000c3");
    commit_status_changed(repository, oversized_run_id, cstore::run_status::runnable, cstore::run_status::running, 2,
                          "01990000-0000-7000-8000-0000000000c4");
    commit_completed_with_large_result(repository, oversized_run_id, 3, "01990000-0000-7000-8000-0000000000c5");
  }

  cs::watch_run_request request;
  request.set_run_id(std::string(oversized_run_id));
  request.set_replay_only(true);
  grpc::ClientContext               context;
  auto                              reader = harness.stub->WatchRun(&context, request);
  ::centurion::v1::WatchRunResponse response;
  CHECK_FALSE(reader->Read(&response));
  const auto status = reader->Finish();
  INFO(status.error_message());
  REQUIRE(status.error_code() == grpc::StatusCode::INTERNAL);

  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(status.error_details()));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_INTERNAL);
  REQUIRE(detail.details_size() == 1);
  ::centurion::v1::StreamCursorDetail cursor;
  REQUIRE(detail.details(0).UnpackTo(&cursor));
  CHECK(cursor.stream() == "centurion.v1.RunService.WatchRun");
  CHECK(cursor.last_safe_sequence() == 3U);

  auto database = cstore::database::open(cstore::options{.path_ = harness.database_path, .create_ = false});
  REQUIRE(database.has_value());
  cstore::rpc_audit_repository audit(*database);
  auto                         entries = audit.entries();
  REQUIRE(entries.has_value());
  REQUIRE(entries->size() == 1U);
  CHECK(entries->front().transport_ == cstore::rpc_audit_transport::grpc_in_process);
  CHECK(entries->front().status_code_ == "internal");
}

TEST_CASE("embedded WatchRun records one internal audit outcome for a non-resumable oversized replay item",
          "[grpc][inprocess][parity][audit][adr-0034]") {
  parity_harness             harness;
  constexpr std::string_view oversized_run_id = "01990000-0000-7000-8000-0000000000c6";
  {
    auto database = cstore::database::open(cstore::options{.path_ = harness.database_path, .create_ = false});
    REQUIRE(database.has_value());
    cstore::workflow_repository repository(*database);
    create_run(repository, oversized_run_id, "01990000-0000-7000-8000-0000000000c7");
    commit_status_changed(repository, oversized_run_id, cstore::run_status::pending, cstore::run_status::runnable, 1,
                          "01990000-0000-7000-8000-0000000000c8");
    commit_status_changed(repository, oversized_run_id, cstore::run_status::runnable, cstore::run_status::running, 2,
                          "01990000-0000-7000-8000-0000000000c9");
    commit_completed_with_large_result(repository, oversized_run_id, 3, "01990000-0000-7000-8000-0000000000ca");
  }

  cs::watch_run_request request;
  request.set_run_id(std::string(oversized_run_id));
  request.set_replay_only(true);
  auto embedded = cdaemon::embedded_watch_run(harness.database_path, request);
  REQUIRE_FALSE(embedded.has_value());
  CHECK(embedded.error().code() == cs::error_code::internal);
  ::centurion::v1::StreamCursorDetail cursor;
  REQUIRE(embedded.error().detail().details_size() == 1);
  REQUIRE(embedded.error().detail().details(0).UnpackTo(&cursor));
  CHECK(cursor.stream() == "centurion.v1.RunService.WatchRun");
  CHECK(cursor.last_safe_sequence() == 3U);

  auto database = cstore::database::open(cstore::options{.path_ = harness.database_path, .create_ = false});
  REQUIRE(database.has_value());
  cstore::rpc_audit_repository audit(*database);
  auto                         entries = audit.entries();
  REQUIRE(entries.has_value());
  REQUIRE(entries->size() == 1U);
  CHECK(entries->front().transport_ == cstore::rpc_audit_transport::embedded);
  CHECK(entries->front().status_code_ == "internal");
}
