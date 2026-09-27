/**
 * @file
 * @brief Verifies authenticated loopback listener framing and service routing.
 *
 * The suite exercises socket lifecycle, bearer tokens, frame limits, malformed input, concurrent connections, streaming,
 * cancellation, and canonical run/console dispatch through the real TCP boundary.
 */
#include "console_engine.hpp"
#include "rpc_semantics.hpp"
#include "run_service.hpp"
#include "tcp_listener.hpp"

#include <catch2/catch_test_macros.hpp>

import centurion.notify;
import centurion.runtime.policy;
import centurion.store;
import centurion.async;
import centurion.crypto;

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <centurion/v1/agent.pb.h>
#include <centurion/v1/artifact.pb.h>
#include <centurion/v1/common.pb.h>
#include <centurion/v1/console.pb.h>
#include <centurion/v1/health.pb.h>
#include <centurion/v1/interaction.pb.h>
#include <centurion/v1/run.pb.h>
#include <centurion/v1/workspace.pb.h>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <netinet/in.h>
#include <optional>
#include <signal.h>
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

auto default_admission_snapshots() -> std::pair<std::string, std::string> {
  const auto configuration = centurion::runtime_policy::resolve_configuration({}, {});
  REQUIRE(configuration.has_value());
  return {centurion::runtime_policy::policy_snapshot_json(*configuration),
          centurion::runtime_policy::budget_snapshot_json(*configuration)};
}

#if defined(__linux__)
class scoped_sigpipe_ignore {
  using handler_type = void (*)(int);
  handler_type _previous;

public:
  scoped_sigpipe_ignore() : _previous(::signal(SIGPIPE, SIG_IGN)) {
  }
  ~scoped_sigpipe_ignore() {
    if (_previous != SIG_ERR) {
      ::signal(SIGPIPE, _previous);
    }
  }

  scoped_sigpipe_ignore(const scoped_sigpipe_ignore&)                    = delete;
  auto operator=(const scoped_sigpipe_ignore&) -> scoped_sigpipe_ignore& = delete;
};
#endif

constexpr std::uint8_t method_start_run            = 1;
constexpr std::uint8_t method_get_run              = 2;
constexpr std::uint8_t method_watch_run            = 3;
constexpr std::uint8_t method_create_console       = 4;
constexpr std::uint8_t method_get_console          = 5;
constexpr std::uint8_t method_list_consoles        = 6;
constexpr std::uint8_t method_close_console        = 7;
constexpr std::uint8_t method_check_health         = 8;
constexpr std::uint8_t method_submit_console       = 9;
constexpr std::uint8_t method_watch_console        = 10;
constexpr std::uint8_t method_command_catalog      = 11;
constexpr std::uint8_t method_prepare_run_follow   = 13;
constexpr std::uint8_t method_list_interactions    = 17;
constexpr std::uint8_t method_answer_interaction   = 18;
constexpr std::uint8_t method_register_workspace   = 19;
constexpr std::uint8_t method_unregister_workspace = 20;
constexpr std::uint8_t method_list_workspaces      = 21;
constexpr std::uint8_t method_show_workspace       = 22;
constexpr std::uint8_t method_select_workspace     = 23;
constexpr std::uint8_t method_get_agent_turn       = 29;
// ArtifactService loopback method bytes (ADR-0032), written from the daemon's
// wire contract, not read out of the implementation: the `centurion.v1` proto
// carries no method-byte numbering, so these bytes are the transport's own,
// contiguous after the run/console/agent block in canonical order.
constexpr std::uint8_t method_get_artifact           = 30;
constexpr std::uint8_t method_list_artifacts         = 31;
constexpr std::uint8_t method_download_artifact      = 32;
constexpr std::uint8_t method_begin_artifact_upload  = 33;
constexpr std::uint8_t method_upload_artifact        = 34;
constexpr std::uint8_t method_get_artifact_upload    = 35;
constexpr std::uint8_t method_commit_artifact_upload = 36;
constexpr std::uint8_t frame_message                 = 1;
constexpr std::uint8_t frame_end                     = 2;
constexpr std::uint8_t frame_error                   = 3;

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

  [[nodiscard]] auto project_path() const -> std::filesystem::path {
    return _path / "project";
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

auto execute_sql(const std::filesystem::path& path, std::string_view sql) -> void {
  sqlite3* raw{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      message{};
  const auto code = sqlite3_exec(raw, std::string(sql).c_str(), nullptr, nullptr, &message);
  INFO((message == nullptr ? "" : message));
  sqlite3_free(message);
  REQUIRE(code == SQLITE_OK);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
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

auto create_run(centurion::store::workflow_repository& repository, std::string_view run_id, std::string started_payload = "{}")
    -> void {
  auto created = repository.create_run(centurion::store::new_workflow_run{
      .id_                    = std::string(run_id),
      .definition_id_         = std::string(definition_id),
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = default_admission_snapshots().first,
      .budget_snapshot_json_  = default_admission_snapshots().second,
      .auto_resume_           = true,
      .event_id_              = std::string(run_id),
      .correlation_id_        = std::string(run_id),
      .started_payload_json_  = std::move(started_payload),
      .created_at_            = fixed_time(),
  });
  INFO((created.has_value() ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());
}

// Give an existing run console lineage owned by a *foreign* principal, so the
// loopback caller neither owns nor is entitled to the run. The wire-facing
// run_service must then gate the run to a not-found projection (WatchRun task
// 5301, GetRun task 5319) — which it can do only when the listener composition
// passes a non-null console_repository (task 5325).
auto link_run_to_foreign_console(const std::filesystem::path& path, std::string_view run_id) -> void {
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  const auto sql     = std::format(R"sql(
insert into console_sessions (id, owner_principal, status, created_at, updated_at)
values ('01990000-0000-7000-8000-000000009080', 'principal:operator', 'open', 1, 1);
insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at)
values ('01990000-0000-7000-8000-000000009081', '01990000-0000-7000-8000-000000009080', 1,
        'command_request', '{{}}', 1);
insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
values ('01990000-0000-7000-8000-000000009080', '{}',
        '01990000-0000-7000-8000-000000009081', 'workflow_command', 1);
)sql",
                                   run_id);
  char*      failure = nullptr;
  INFO(sql);
  REQUIRE(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, &failure) == SQLITE_OK);
  sqlite3_free(failure);
  sqlite3_close(raw);
}

// Admit an existing run under a host-installed bundle owned by a *foreign*
// principal, so the loopback caller neither started nor may read it. Written raw
// because installation is a host-process capability with no wire operation, and
// because the point of the case below is what the *listener composition* does
// with a row the daemon could legitimately hold.
//
// A bundle-admitted run carries no console link — the schema fences the two
// admission paths against each other — so the console gate cannot cover this run.
// Only a non-null bundle repository on the listener's run_service can.
//
// The lifecycle row is part of what `install` would have written (migration 0028):
// the admission fence fails closed on a bundle whose lifecycle is unknown, so a
// bundle seeded without one would admit nothing and this case would be refused by
// the wrong rule.
auto admit_run_to_foreign_bundle(const std::filesystem::path& path, std::string_view run_id) -> void {
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  const auto sql     = std::format(R"sql(
insert into workflow_bundles (id, bundle_name, bundle_version, qualified_name, definition_id,
                              input_contract_json, input_contract_sha256, authorized_principals_json, installed_at)
values ('01990000-0000-7000-8000-000000009090', 'acme.foreign', 1, 'acme.foreign@1', '{}',
        '{{"schema_version":1,"required":{{}},"additional_properties":true}}',
        '{}', '["principal:operator"]', 1);
insert into workflow_bundle_lifecycle (bundle_id, bundle_name, bundle_version, admission_state, updated_at)
values ('01990000-0000-7000-8000-000000009090', 'acme.foreign', 1, 'published', 1);
insert into rpc_requests (request_id, principal, api_version, service, method, request_sha256, status, created_at)
values ('01990000-0000-7000-8000-000000009091', 'principal:operator', 'centurion.v1',
        'centurion.v1.RunService', 'StartBundleRun', '{}', 'running', 1);
insert into bundle_run_admissions (run_id, bundle_id, principal, rpc_request_id, admitted_at)
values ('{}', '01990000-0000-7000-8000-000000009090', 'principal:operator',
        (select id from rpc_requests where request_id = '01990000-0000-7000-8000-000000009091'), 1);
)sql",
                                   definition_id, std::string(64, 'c'), std::string(64, 'd'), run_id);
  char*      failure = nullptr;
  INFO(sql);
  const auto code = sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, &failure);
  INFO((failure == nullptr ? std::string{} : std::string(failure)));
  CHECK(code == SQLITE_OK);
  sqlite3_free(failure);
  sqlite3_close(raw);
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
                      std::string_view event_id, std::string result_json = R"json({"ok":true})json") -> void {
  auto trans = repository.transition_run(centurion::store::run_transition{
      .run_id_             = std::string(run_id),
      .expected_status_    = centurion::store::run_status::running,
      .expected_sequence_  = expected_seq,
      .target_status_      = centurion::store::run_status::completed,
      .result_json_        = result_json,
      .error_json_         = std::nullopt,
      .event_id_           = std::string(event_id),
      .event_type_         = "workflow.completed",
      .command_key_        = std::nullopt,
      .activity_id_        = std::nullopt,
      .causation_event_id_ = std::nullopt,
      .correlation_id_     = std::string(run_id),
      .payload_json_       = std::format(R"json({{"result":{}}})json", result_json),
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
#if defined(MSG_NOSIGNAL)
    constexpr int send_flags = MSG_NOSIGNAL;
#else
    constexpr int send_flags = 0;
#endif
    const auto written = ::send(fd, cursor, remaining, send_flags);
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

// Raw (non-hex) SHA-256 of `content`, matching the `bytes` shape the artifact
// digest carries on the wire (mirrors the helper in artifact_service_tests.cpp).
auto digest_bytes(std::string_view content) -> std::string {
  const auto  hex    = centurion::crypto::sha256_hex(content);
  const auto  nibble = [](char c) -> int { return c <= '9' ? c - '0' : c - 'a' + 10; };
  std::string raw(hex.size() / 2U, '\0');
  for (std::size_t index = 0; index < raw.size(); ++index)
    raw[index] = static_cast<char>((nibble(hex[index * 2U]) << 4) | nibble(hex[index * 2U + 1U]));
  return raw;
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

// ---------------------------------------------------------------------------
// Host-lifecycle drain gate (ADR-0050 / ADR-0051, tasks 6742 / 6740).
//
// Stands in for `centurion::host::admission_gate` at the same erased seam the
// daemon composes: two probes that grant an opaque lease while the host accepts
// and return `nullptr` once it drains. The two probes are counted *separately*,
// because the whole point of the seam is that the two lease classes are taken in
// different positions -- the admission lease inside `run_service`, at the durable
// boundary under the transaction that moves lifecycle state, and the quiescence
// lease at the transport, enclosing the write. A single counter would pass just
// as happily with both leases taken in one place, which is the arrangement
// ADR-0051 rejects.
// ---------------------------------------------------------------------------
class drain_gate {
  std::atomic<bool> _admitting{true};
  std::atomic<bool> _permitting{true};
  std::atomic<int>  _admission_granted{0};
  std::atomic<int>  _admission_refused{0};
  std::atomic<int>  _quiescence_granted{0};
  std::atomic<int>  _quiescence_refused{0};
  std::atomic<int>  _outstanding{0};

  auto lease() -> std::shared_ptr<void> {
    _outstanding.fetch_add(1, std::memory_order_acq_rel);
    // Non-owning alias: the deleter runs when the holder drops the lease, which is
    // exactly the observable a drain waits on.
    return {this, [](void* self) { static_cast<drain_gate*>(self)->_outstanding.fetch_sub(1, std::memory_order_acq_rel); }};
  }

public:
  [[nodiscard]] auto admission() -> centurion::service::admission_probe {
    return [this]() -> centurion::service::admission_lease {
      if (!_admitting.load(std::memory_order_acquire)) {
        _admission_refused.fetch_add(1, std::memory_order_acq_rel);
        return nullptr;
      }
      _admission_granted.fetch_add(1, std::memory_order_acq_rel);
      return lease();
    };
  }

  [[nodiscard]] auto quiescence() -> centurion::service::quiescence_probe {
    return [this]() -> centurion::service::quiescence_lease {
      if (!_permitting.load(std::memory_order_acquire)) {
        _quiescence_refused.fetch_add(1, std::memory_order_acq_rel);
        return nullptr;
      }
      _quiescence_granted.fetch_add(1, std::memory_order_acq_rel);
      return lease();
    };
  }

  auto drain() -> void {
    _admitting.store(false, std::memory_order_release);
    _permitting.store(false, std::memory_order_release);
  }

  /** @brief Refuse only new submissions, so an admission refusal is observable on its own. */
  auto close_admission_only() -> void {
    _admitting.store(false, std::memory_order_release);
  }

  [[nodiscard]] auto admission_granted() const -> int {
    return _admission_granted.load(std::memory_order_acquire);
  }
  [[nodiscard]] auto admission_refused() const -> int {
    return _admission_refused.load(std::memory_order_acquire);
  }
  [[nodiscard]] auto quiescence_granted() const -> int {
    return _quiescence_granted.load(std::memory_order_acquire);
  }
  [[nodiscard]] auto quiescence_refused() const -> int {
    return _quiescence_refused.load(std::memory_order_acquire);
  }
  [[nodiscard]] auto outstanding() const -> int {
    return _outstanding.load(std::memory_order_acquire);
  }
};

// The loopback method byte for each canonical operation, written here from the
// daemon's wire contract exactly as the framing constants above are, and kept
// exhaustive by a switch with no `default:` so an operation appended to the enum
// is a build error in this file rather than a silently unswept arm. The two
// bundle operations are the transport's declared exclusion (tcp_listener.cpp's
// `unrouted_on_loopback`) and map to no byte.
auto loopback_method_for(centurion::service::rpc_operation operation) -> std::optional<std::uint8_t> {
  using centurion::service::rpc_operation;
  switch (operation) {
  case rpc_operation::start_run:
    return 1;
  case rpc_operation::get_run:
    return 2;
  case rpc_operation::watch_run:
    return 3;
  case rpc_operation::create_console:
    return 4;
  case rpc_operation::get_console:
    return 5;
  case rpc_operation::list_consoles:
    return 6;
  case rpc_operation::close_console:
    return 7;
  case rpc_operation::check_health:
    return 8;
  case rpc_operation::submit_console:
    return 9;
  case rpc_operation::watch_console:
    return 10;
  case rpc_operation::command_catalog:
    return 11;
  case rpc_operation::refresh_models:
    return 12;
  case rpc_operation::prepare_run_follow:
    return 13;
  case rpc_operation::pause_run:
    return 14;
  case rpc_operation::resume_run:
    return 15;
  case rpc_operation::cancel_run:
    return 16;
  case rpc_operation::list_interactions:
    return 17;
  case rpc_operation::answer_interaction:
    return 18;
  case rpc_operation::register_workspace:
    return 19;
  case rpc_operation::unregister_workspace:
    return 20;
  case rpc_operation::list_workspaces:
    return 21;
  case rpc_operation::show_workspace:
    return 22;
  case rpc_operation::select_workspace:
    return 23;
  case rpc_operation::list_models:
    return 24;
  case rpc_operation::explain_model:
    return 25;
  case rpc_operation::get_console_model_selection:
    return 26;
  case rpc_operation::select_console_model:
    return 27;
  case rpc_operation::watch_models:
    return 28;
  case rpc_operation::get_agent_turn:
    return 29;
  case rpc_operation::get_artifact:
    return 30;
  case rpc_operation::list_artifacts:
    return 31;
  case rpc_operation::download_artifact:
    return 32;
  case rpc_operation::begin_artifact_upload:
    return 33;
  case rpc_operation::upload_artifact:
    return 34;
  case rpc_operation::get_artifact_upload:
    return 35;
  case rpc_operation::commit_artifact_upload:
    return 36;
  case rpc_operation::abort_artifact_upload:
    return 37;
  case rpc_operation::list_run_executions:
    return 38;
  case rpc_operation::start_bundle_run:
  case rpc_operation::list_workflow_bundles:
    return std::nullopt;
  }
  return std::nullopt;
}

// Every loopback method byte whose canonical semantics row says a durable commit
// may occur, derived from `rpc_semantics(...).mutating_` rather than typed out.
// A hand-written list is exactly what silently misses the arm nobody remembered;
// this one cannot, because the same bit is what routes a call to the writer queue
// in the listener and what gates it there.
auto mutating_loopback_methods() -> std::vector<std::uint8_t> {
  std::vector<std::uint8_t> methods;
  for (std::size_t value = 0; value < centurion::service::rpc_operation_count; ++value) {
    const auto operation = static_cast<centurion::service::rpc_operation>(value);
    const auto method    = loopback_method_for(operation);
    if (method && centurion::service::rpc_semantics(operation).mutating_) {
      methods.push_back(*method);
    }
  }
  return methods;
}

// Row counts for every user table in the migrated schema, so "writes nothing
// durable" is asserted against the whole store rather than against the three
// tables the author happened to think of. A refusal that leaves a run, an event,
// a ledger admission, an audit record, an upload, a console row or anything else
// behind moves one of these counts.
auto durable_row_counts(const std::filesystem::path& path) -> std::map<std::string, std::int64_t> {
  sqlite3* raw{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  std::vector<std::string> tables;
  sqlite3_stmt*            statement{};
  REQUIRE(sqlite3_prepare_v2(raw, "select name from sqlite_master where type='table' and name not like 'sqlite_%'", -1,
                             &statement, nullptr) == SQLITE_OK);
  while (sqlite3_step(statement) == SQLITE_ROW) {
    tables.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0)));
  }
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE_FALSE(tables.empty());
  std::map<std::string, std::int64_t> counts;
  for (const auto& table : tables) {
    sqlite3_stmt* counter{};
    const auto    sql = std::format("select count(*) from \"{}\"", table);
    REQUIRE(sqlite3_prepare_v2(raw, sql.c_str(), -1, &counter, nullptr) == SQLITE_OK);
    REQUIRE(sqlite3_step(counter) == SQLITE_ROW);
    counts.emplace(table, sqlite3_column_int64(counter, 0));
    REQUIRE(sqlite3_finalize(counter) == SQLITE_OK);
  }
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
  return counts;
}

// Compare two whole-schema snapshots table by table, so a failure names the table
// that moved instead of printing two opaque maps.
//
// `expected_deltas` is an allowance that must be spelled out per case, never a
// blanket exclusion: a table left out of it is asserted to be untouched, and a
// table named in it is asserted to have moved by *exactly* that much. The one
// legitimate allowance on a refusal path is `rpc_audit_entries`, the redacted
// observability record the shared dispatch boundary writes for every call whose
// outcome it classifies -- including a refusal. That is not domain state and not
// a ledger row, and naming it here keeps it from being quietly absorbed.
auto check_durable_silence(const std::map<std::string, std::int64_t>& before, const std::map<std::string, std::int64_t>& after,
                           const std::map<std::string, std::int64_t>& expected_deltas = {}) -> void {
  REQUIRE(before.size() == after.size());
  for (const auto& [table, count] : before) {
    INFO("table " << table);
    const auto found = after.find(table);
    REQUIRE(found != after.end());
    const auto allowance = expected_deltas.find(table);
    const auto expected  = count + (allowance == expected_deltas.end() ? 0 : allowance->second);
    CHECK(found->second == expected);
  }
  for (const auto& [table, delta] : expected_deltas) {
    INFO("allowance names table " << table);
    CHECK(before.contains(table));
    CHECK(delta != 0); // a zero allowance is the default, so naming one is a mistake
  }
}

// The run's current durable event sequence, so a control request carries the
// fence the store actually holds rather than one counted by hand in the test.
auto run_event_sequence(const std::filesystem::path& path, std::string_view run_id) -> std::uint64_t {
  sqlite3* raw{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement{};
  REQUIRE(sqlite3_prepare_v2(raw, "select last_event_sequence from workflow_runs where id = ?1", -1, &statement, nullptr) ==
          SQLITE_OK);
  REQUIRE(sqlite3_bind_text(statement, 1, run_id.data(), static_cast<int>(run_id.size()), SQLITE_TRANSIENT) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto sequence = static_cast<std::uint64_t>(sqlite3_column_int64(statement, 0));
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
  return sequence;
}

// Read one error frame and return its classified detail.
auto read_error_detail(int fd) -> ::centurion::v1::ErrorDetail {
  auto frame = read_frame(fd);
  REQUIRE(frame.has_value());
  REQUIRE(frame->kind_ == frame_error);
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(frame->payload_));
  return detail;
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
  std::unique_ptr<centurion::service::console_engine>  console_engine;
  std::unique_ptr<centurion::service::tcp_listener>    listener;
  // The resolved `workspace.tools.enabled` this listener was built with, kept so
  // a health case can assert what its own daemon was configured to offer rather
  // than restating a literal.
  bool workspace_tools_enabled{false};
  // Observes the listener's post-commit run-control signal from inside the writer
  // job, which is the only position from which "the lease was still held when the
  // write committed" can be asserted rather than inferred.
  std::function<void(std::string_view, bool, bool)> control_observer;
  // Retained so `restart` can compose a second listener over the same database,
  // which is how "a fresh host" is modelled without a second workspace.
  drain_gate*                                          gate{nullptr};
  std::optional<std::pair<std::size_t, std::uint64_t>> artifact_limits_;

  explicit fixture(std::string_view name, std::optional<std::pair<std::size_t, std::uint64_t>> artifact_limits = std::nullopt,
                   bool enable_workspace_tools = false, drain_gate* lifecycle_gate = nullptr)
      : workspace(name), workspace_tools_enabled(enable_workspace_tools), gate(lifecycle_gate),
        artifact_limits_(artifact_limits) {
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
    console_engine = std::make_unique<centurion::service::console_engine>(workspace.database_path());
    REQUIRE(console_engine->reconcile().has_value());

    auto created = centurion::service::tcp_listener::create(listener_configuration());
    INFO((created.has_value() ? std::string_view{} : created.error()));
    REQUIRE(created.has_value());
    listener = std::move(*created);
  }

  /** @brief Build the listener configuration this fixture serves, so a case can vary one field. */
  [[nodiscard]] auto listener_configuration() -> centurion::service::tcp_listener::config {
    auto configuration = centurion::service::tcp_listener::config{
        .database_path_           = workspace.database_path(),
        .port_                    = 0,
        .notifier_                = &notifier,
        .poll_interval_           = std::chrono::milliseconds(50),
        .expected_token_          = std::string(valid_token),
        .io_executor_             = &io_executor,
        .blocking_executor_       = &blocking_executor,
        .writer_executor_         = &writer_executor,
        .console_engine_          = console_engine.get(),
        .workspace_tools_enabled_ = workspace_tools_enabled,
        .control_signal_ =
            [this](std::string_view run_id, bool stop_workflow, bool stop_activities) {
              if (control_observer)
                control_observer(run_id, stop_workflow, stop_activities);
            },
    };
    if (artifact_limits_) {
      configuration.artifact_chunk_bytes_ = artifact_limits_->first;
      configuration.artifact_total_bytes_ = artifact_limits_->second;
    }
    if (gate != nullptr) {
      configuration.admission_  = gate->admission();
      configuration.quiescence_ = gate->quiescence();
    }
    return configuration;
  }

  /**
   * @brief Replace the listener with a freshly composed one over the same database.
   *
   * Models "the next host" for a replay case: the durable state survives, every
   * in-memory lease and connection does not.
   */
  auto restart(drain_gate* replacement_gate) -> void {
    listener->shutdown();
    listener.reset();
    gate         = replacement_gate;
    auto created = centurion::service::tcp_listener::create(listener_configuration());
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

TEST_CASE("loopback Run RPCs persist one redacted audit entry at the shared dispatch boundary",
          "[service][tcp][listener][audit]") {
  fixture                    harness("loopback-audit");
  constexpr std::string_view request_id = "01990000-0000-7000-8000-000000000102";
  const int                  fd         = connect_loopback(harness.port());

  REQUIRE(send_request(fd, method_start_run, start_run_payload(request_id)));
  auto started = read_frame(fd);
  REQUIRE(started.has_value());
  REQUIRE(started->kind_ == frame_message);
  ::centurion::v1::StartRunResponse start_response;
  REQUIRE(start_response.ParseFromString(started->payload_));
  auto start_end = read_frame(fd);
  REQUIRE(start_end.has_value());
  REQUIRE(start_end->kind_ == frame_end);

  REQUIRE(send_request(fd, method_get_run, get_run_payload(start_response.run().id())));
  auto got = read_frame(fd);
  REQUIRE(got.has_value());
  REQUIRE(got->kind_ == frame_message);
  auto get_end = read_frame(fd);
  REQUIRE(get_end.has_value());
  REQUIRE(get_end->kind_ == frame_end);
  ::close(fd);

  auto database =
      centurion::store::database::open(centurion::store::options{.path_ = harness.workspace.database_path(), .create_ = false});
  REQUIRE(database.has_value());
  centurion::store::rpc_audit_repository audit(*database);
  auto                                   entries = audit.entries();
  REQUIRE(entries.has_value());
  REQUIRE(entries->size() == 2U);
  CHECK(entries->at(0).transport_ == centurion::store::rpc_audit_transport::loopback);
  CHECK(entries->at(1).transport_ == centurion::store::rpc_audit_transport::loopback);
  CHECK(entries->at(0).authorization_ == centurion::store::rpc_audit_authorization::allowed);
  CHECK(entries->at(1).authorization_ == centurion::store::rpc_audit_authorization::allowed);
  CHECK(entries->at(0).status_code_ == "ok");
  CHECK(entries->at(1).status_code_ == "ok");
  CHECK(entries->at(0).service_ == "centurion.v1.RunService");
  CHECK(entries->at(0).method_ == "StartRun");
  CHECK(entries->at(1).service_ == "centurion.v1.RunService");
  CHECK(entries->at(1).method_ == "GetRun");
  CHECK(entries->at(0).principal_ == entries->at(1).principal_);
  CHECK(entries->at(0).principal_.starts_with("sha256:"));
  CHECK(entries->at(0).principal_.find(valid_token) == std::string::npos);
  CHECK(entries->at(0).peer_json_ == "{}");
  CHECK(entries->at(1).peer_json_ == "{}");
}

TEST_CASE("loopback listener records one audit outcome for a rejected live WatchRun", "[service][tcp][listener][audit]") {
  fixture harness("loopback-live-watch-audit-rejection");

  // Parsing is intentionally separate from the shared dispatch validation.
  // An unknown field therefore reaches dispatch_follow_run's pre-dispatch
  // request gate, which owns the refusal audit record and must not be recorded
  // again by the listener's terminal-observation path.
  ::centurion::v1::WatchRunRequest request;
  request.set_run_id("01990000-0000-7000-8000-000000000103");
  request.GetReflection()->MutableUnknownFields(&request)->AddVarint(99, 1);
  std::string payload;
  REQUIRE(request.SerializeToString(&payload));

  const int fd = connect_loopback(harness.port());
  REQUIRE(send_request(fd, method_watch_run, payload));
  auto response = read_frame(fd);
  REQUIRE(response.has_value());
  REQUIRE(response->kind_ == frame_error);
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(response->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT);
  ::close(fd);

  auto database =
      centurion::store::database::open(centurion::store::options{.path_ = harness.workspace.database_path(), .create_ = false});
  REQUIRE(database.has_value());
  centurion::store::rpc_audit_repository audit(*database);
  auto                                   entries = audit.entries();
  REQUIRE(entries.has_value());
  REQUIRE(entries->size() == 1U);
  CHECK(entries->front().transport_ == centurion::store::rpc_audit_transport::loopback);
  CHECK(entries->front().authorization_ == centurion::store::rpc_audit_authorization::allowed);
  CHECK(entries->front().status_code_ == "invalid_argument");
  CHECK(entries->front().service_ == "centurion.v1.RunService");
  CHECK(entries->front().method_ == "WatchRun");
}

TEST_CASE("loopback listener round-trips authorized console lifecycle queries and health capabilities",
          "[service][tcp][listener][console][authorization]") {
  fixture    harness("console-lifecycle");
  const int  fd           = connect_loopback(harness.port());
  const auto send_message = [fd](std::uint8_t method, const auto& message) {
    std::string payload;
    REQUIRE(message.SerializeToString(&payload));
    REQUIRE(send_request(fd, method, payload));
  };

  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005170");
  create.set_title("tcp console");
  send_message(method_create_console, create);
  auto created_frame = read_frame(fd);
  REQUIRE(created_frame.has_value());
  REQUIRE(created_frame->kind_ == frame_message);
  ::centurion::v1::CreateConsoleSessionResponse created;
  REQUIRE(created.ParseFromString(created_frame->payload_));
  CHECK(created.session().title() == "tcp console");
  REQUIRE(read_frame(fd)->kind_ == frame_end);

  ::centurion::v1::GetConsoleSessionRequest get;
  get.set_console_session_id(created.session().id());
  send_message(method_get_console, get);
  auto get_frame = read_frame(fd);
  REQUIRE(get_frame.has_value());
  ::centurion::v1::GetConsoleSessionResponse got;
  REQUIRE(got.ParseFromString(get_frame->payload_));
  CHECK(got.session().id() == created.session().id());
  REQUIRE(read_frame(fd)->kind_ == frame_end);

  ::centurion::v1::ListConsoleSessionsRequest list;
  list.mutable_page()->set_page_size(10);
  send_message(method_list_consoles, list);
  auto list_frame = read_frame(fd);
  REQUIRE(list_frame.has_value());
  ::centurion::v1::ListConsoleSessionsResponse listed;
  REQUIRE(listed.ParseFromString(list_frame->payload_));
  REQUIRE(listed.sessions_size() == 1);
  CHECK(listed.sessions(0).id() == created.session().id());
  REQUIRE(read_frame(fd)->kind_ == frame_end);

  ::centurion::v1::SubmitConsoleInputRequest submit;
  submit.set_request_id("01990000-0000-7000-8000-000000005172");
  submit.set_console_session_id(created.session().id());
  submit.set_input(std::format("/workflow run {}", definition_id));
  send_message(method_submit_console, submit);
  auto submit_frame = read_frame(fd);
  REQUIRE(submit_frame.has_value());
  REQUIRE(submit_frame->kind_ == frame_message);
  ::centurion::v1::SubmitConsoleInputResponse submitted;
  REQUIRE(submitted.ParseFromString(submit_frame->payload_));
  CHECK(submitted.result().disposition() == ::centurion::v1::CONSOLE_INPUT_DISPOSITION_COMMAND);
  REQUIRE(submitted.result().has_input_entry());
  REQUIRE(submitted.result().has_result_entry());
  CHECK(submitted.result().input_entry().run_links_size() == 1);
  REQUIRE(read_frame(fd)->kind_ == frame_end);
  const auto run_id = submitted.result().input_entry().run_links(0).run_id();

  ::centurion::v1::PrepareRunFollowRequest prepare_follow;
  prepare_follow.set_console_session_id(created.session().id());
  prepare_follow.set_run_id(run_id);
  prepare_follow.set_after_sequence(0U);
  send_message(method_prepare_run_follow, prepare_follow);
  auto directive_frame = read_frame(fd);
  REQUIRE(directive_frame.has_value());
  REQUIRE(directive_frame->kind_ == frame_message);
  ::centurion::v1::PrepareRunFollowResponse directive;
  REQUIRE(directive.ParseFromString(directive_frame->payload_));
  CHECK(directive.result().run_id() == run_id);
  CHECK(directive.result().after_sequence() == 0U);
  CHECK(directive.result().current_sequence() == 1U);
  REQUIRE(read_frame(fd)->kind_ == frame_end);

  prepare_follow.set_after_sequence(2U);
  send_message(method_prepare_run_follow, prepare_follow);
  auto future = read_frame(fd);
  REQUIRE(future.has_value());
  CHECK(future->kind_ == frame_error);
  ::centurion::v1::ErrorDetail future_error;
  REQUIRE(future_error.ParseFromString(future->payload_));
  CHECK(future_error.code() == ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT);

  prepare_follow.set_console_session_id("01990000-0000-7000-8000-000000009999");
  prepare_follow.set_after_sequence(0U);
  send_message(method_prepare_run_follow, prepare_follow);
  auto hidden = read_frame(fd);
  REQUIRE(hidden.has_value());
  CHECK(hidden->kind_ == frame_error);
  ::centurion::v1::ErrorDetail hidden_error;
  REQUIRE(hidden_error.ParseFromString(hidden->payload_));
  CHECK(hidden_error.code() == ::centurion::v1::ERROR_CODE_NOT_FOUND);

  ::centurion::v1::CloseConsoleSessionRequest close;
  close.set_request_id("01990000-0000-7000-8000-000000005171");
  close.set_console_session_id(created.session().id());
  send_message(method_close_console, close);
  auto close_frame = read_frame(fd);
  REQUIRE(close_frame.has_value());
  ::centurion::v1::CloseConsoleSessionResponse closed;
  REQUIRE(closed.ParseFromString(close_frame->payload_));
  CHECK(closed.session().status() == ::centurion::v1::CONSOLE_SESSION_STATUS_CLOSED);
  REQUIRE(read_frame(fd)->kind_ == frame_end);

  ::centurion::v1::CheckRequest check;
  check.set_service("centurion.v1.ConsoleService");
  send_message(method_check_health, check);
  auto health_frame = read_frame(fd);
  REQUIRE(health_frame.has_value());
  ::centurion::v1::CheckResponse health;
  REQUIRE(health.ParseFromString(health_frame->payload_));
  REQUIRE(health.capabilities().contains("centurion.console"));
  CHECK(health.capabilities().at("centurion.console") == 1U);
  REQUIRE(health.capabilities().contains("centurion.agent.generalized_turns"));
  REQUIRE(read_frame(fd)->kind_ == frame_end);

  ::centurion::v1::GetAgentTurnRequest inspect;
  inspect.set_console_session_id(created.session().id());
  inspect.set_turn_id("01990000-0000-7000-8000-000000005179");
  send_message(method_get_agent_turn, inspect);
  auto absent_turn = read_frame(fd);
  REQUIRE(absent_turn.has_value());
  CHECK(absent_turn->kind_ == frame_error);
  ::centurion::v1::ErrorDetail absent_turn_error;
  REQUIRE(absent_turn_error.ParseFromString(absent_turn->payload_));
  CHECK(absent_turn_error.code() == ::centurion::v1::ERROR_CODE_NOT_FOUND);

  ::centurion::v1::GetConsoleCommandCatalogRequest catalog_request;
  send_message(method_command_catalog, catalog_request);
  auto catalog_frame = read_frame(fd);
  REQUIRE(catalog_frame.has_value());
  ::centurion::v1::GetConsoleCommandCatalogResponse catalog;
  REQUIRE(catalog.ParseFromString(catalog_frame->payload_));
  CHECK(catalog.catalog().version() == 9U);
  CHECK(catalog.catalog().commands_size() == 20);
  REQUIRE(read_frame(fd)->kind_ == frame_end);

  ::close(fd);
}

TEST_CASE("loopback listener dispatches workspace registry queries through the authenticated service",
          "[service][tcp][listener][workspace][authorization]") {
  fixture harness("workspace-service");
  std::filesystem::create_directories(harness.workspace.project_path());
  // Reconcile the compiled read-tool definition even though this case asserts
  // the tool keys *absent*: it satisfies the operational axis so the opt-in is
  // the single variable separating this case from its enabled counterpart. With
  // the definition left unreconciled the pair would vary two axes at once and
  // would not fail a regression that dropped only the configuration conjunct.
  {
    centurion::store::tool_registry_repository tools(*harness.writer_database);
    REQUIRE(tools.reconcile(centurion::store::compiled_workspace_read_file_definition(fixed_time())).has_value());
  }
  const int  fd           = connect_loopback(harness.port());
  const auto send_message = [fd](std::uint8_t method, const auto& message) {
    std::string payload;
    REQUIRE(message.SerializeToString(&payload));
    REQUIRE(send_request(fd, method, payload));
  };

  ::centurion::v1::RegisterWorkspaceRequest request;
  request.set_request_id("01990000-0000-7000-8000-000000005190");
  request.set_display_name("TCP project");
  request.mutable_registration()->set_mode(::centurion::v1::WORKSPACE_REGISTRATION_MODE_HOST_NATIVE);
  request.mutable_registration()->set_canonical_host_path(harness.workspace.project_path().string());
  request.mutable_registration()->set_daemon_path(harness.workspace.project_path().string());
  request.mutable_registration()->set_mount_mode(::centurion::v1::WORKSPACE_MOUNT_MODE_READ_WRITE);
  send_message(method_register_workspace, request);
  auto registered_frame = read_frame(fd);
  REQUIRE(registered_frame.has_value());
  REQUIRE(registered_frame->kind_ == frame_message);
  ::centurion::v1::RegisterWorkspaceResponse registered;
  REQUIRE(registered.ParseFromString(registered_frame->payload_));
  CHECK(registered.result().workspace().display_name() == "TCP project");
  REQUIRE(read_frame(fd)->kind_ == frame_end);

  send_message(method_register_workspace, request);
  auto replay_frame = read_frame(fd);
  REQUIRE(replay_frame.has_value());
  ::centurion::v1::RegisterWorkspaceResponse replay;
  REQUIRE(replay.ParseFromString(replay_frame->payload_));
  CHECK(replay.result().replayed());
  CHECK(replay.result().workspace().id() == registered.result().workspace().id());
  REQUIRE(read_frame(fd)->kind_ == frame_end);

  ::centurion::v1::ListWorkspacesRequest list;
  send_message(method_list_workspaces, list);
  auto list_frame = read_frame(fd);
  REQUIRE(list_frame.has_value());
  ::centurion::v1::ListWorkspacesResponse listed;
  REQUIRE(listed.ParseFromString(list_frame->payload_));
  REQUIRE(listed.workspaces_size() == 1);
  CHECK(listed.workspaces(0).id() == registered.result().workspace().id());
  REQUIRE(read_frame(fd)->kind_ == frame_end);

  ::centurion::v1::ShowWorkspaceRequest show;
  show.set_workspace_id(registered.result().workspace().id());
  send_message(method_show_workspace, show);
  auto show_frame = read_frame(fd);
  REQUIRE(show_frame.has_value());
  ::centurion::v1::ShowWorkspaceResponse shown;
  REQUIRE(shown.ParseFromString(show_frame->payload_));
  CHECK(shown.workspace().id() == registered.result().workspace().id());
  REQUIRE(read_frame(fd)->kind_ == frame_end);

  ::centurion::v1::CheckRequest health_request;
  health_request.set_service("centurion.v1.WorkspaceService");
  send_message(method_check_health, health_request);
  auto health_frame = read_frame(fd);
  REQUIRE(health_frame.has_value());
  ::centurion::v1::CheckResponse health;
  REQUIRE(health.ParseFromString(health_frame->payload_));
  // The registry and selection keys carry their readiness in the value and are
  // advertised on every deployment: they govern whether an *operator* may
  // register and select a workspace, and are deliberately not gated on the
  // model-facing opt-in.
  CHECK(health.capabilities().at("centurion.workspace.registry") == 1U);
  CHECK(health.capabilities().at("centurion.workspace.selection") == 1U);
  // The two model-facing tool keys are absent *because this daemon's
  // `workspace.tools.enabled` opt-in is clear* — its `false` default — not
  // because the daemon has no compiled read tool: it was reconciled above, so
  // the operational axis is satisfied here. Anchor the negative to the
  // configuration the fixture actually built, so this reads as one side of a
  // gate rather than as a permanent absence. The other side is pinned end-to-end
  // over the same socket by "loopback listener advertises the workspace tool
  // keys once the opt-in is set and the definition is reconciled"; together the
  // two cases fail any change that starts advertising unconditionally.
  REQUIRE_FALSE(harness.workspace_tools_enabled);
  CHECK_FALSE(health.capabilities().contains("workspace.read_file.v1"));
  CHECK_FALSE(health.capabilities().contains("filesystem.workspace.read"));
  REQUIRE(read_frame(fd)->kind_ == frame_end);
  ::close(fd);
}

// The enabled side of the gate asserted above, over the real socket rather than
// against a hand-composed adapter: the listener's own probe chain, built per
// dispatch on that dispatch's connection, must publish both tool keys at version
// 1 once the opt-in is set and the compiled definition is reconciled at its
// frozen digest. This advertises; it grants nothing. What a turn may actually
// call is still gated by the durable workspace grant and the frozen agent
// snapshot, and no runtime behavior changes with the flag.
TEST_CASE("loopback listener advertises the workspace tool keys once the opt-in is set and the definition is reconciled",
          "[service][tcp][listener][workspace][capability][health]") {
  fixture harness("workspace-tool-advertised", std::nullopt, true);
  REQUIRE(harness.workspace_tools_enabled);
  centurion::store::tool_registry_repository tools(*harness.writer_database);
  REQUIRE(tools.reconcile(centurion::store::compiled_workspace_read_file_definition(fixed_time())).has_value());

  const int  fd           = connect_loopback(harness.port());
  const auto send_message = [fd](std::uint8_t method, const auto& message) {
    std::string payload;
    REQUIRE(message.SerializeToString(&payload));
    REQUIRE(send_request(fd, method, payload));
  };

  ::centurion::v1::CheckRequest health_request;
  health_request.set_service("centurion.v1.WorkspaceService");
  send_message(method_check_health, health_request);
  auto health_frame = read_frame(fd);
  REQUIRE(health_frame.has_value());
  ::centurion::v1::CheckResponse health;
  REQUIRE(health.ParseFromString(health_frame->payload_));
  CHECK(health.capabilities().at("centurion.workspace.registry") == 1U);
  CHECK(health.capabilities().at("centurion.workspace.selection") == 1U);
  // Version 1 exactly. These keys are never emitted as `0`: an absent value is
  // what `authorize_rpc_capability` rejects on, so a zero would pass the gate.
  REQUIRE(health.capabilities().contains("workspace.read_file.v1"));
  CHECK(health.capabilities().at("workspace.read_file.v1") == 1U);
  REQUIRE(health.capabilities().contains("filesystem.workspace.read"));
  CHECK(health.capabilities().at("filesystem.workspace.read") == 1U);
  REQUIRE(read_frame(fd)->kind_ == frame_end);
  ::close(fd);
}

// The dispatch consequence of a failing capability probe, over the real socket:
// every operation bound to `centurion.workspace.registry` is refused before it
// reaches a repository once the registry schema this daemon queries stops being
// queryable. Advertisement is covered above; this is the effect the fail-closed
// design exists to produce, and it is asserted end to end because the gate runs
// in the listener's own per-dispatch probe chain, not in an adapter a test can
// hand-compose.
//
// The probe is made to *fail* rather than merely report unready: dropping the
// grants table the registry projection joins is exactly the schema drift
// `probe_registry`'s `LIMIT 0` projection exists to detect. The selection
// projection reads a different table and stays queryable, so the two layers
// degrade independently — which is what makes the refusals below attributable
// to the registry key rather than to a wholesale broken database.
TEST_CASE("loopback listener refuses every registry-bound workspace operation when the registry probe fails",
          "[service][tcp][listener][workspace][capability][authorization]") {
  fixture harness("workspace-registry-probe-failure");
  std::filesystem::create_directories(harness.workspace.project_path());

  const auto send_on = [](int fd, std::uint8_t method, const auto& message) {
    std::string payload;
    REQUIRE(message.SerializeToString(&payload));
    REQUIRE(send_request(fd, method, payload));
  };

  // Register one workspace first, so the refusals below are a change of daemon
  // state and not a surface that never worked. This also gives ShowWorkspace and
  // UnregisterWorkspace a real target: they are refused at the gate for the
  // workspace they would otherwise have found.
  ::centurion::v1::RegisterWorkspaceRequest registration;
  registration.set_request_id("01990000-0000-7000-8000-000000005260");
  registration.set_display_name("probe-failure project");
  registration.mutable_registration()->set_mode(::centurion::v1::WORKSPACE_REGISTRATION_MODE_HOST_NATIVE);
  registration.mutable_registration()->set_canonical_host_path(harness.workspace.project_path().string());
  registration.mutable_registration()->set_daemon_path(harness.workspace.project_path().string());
  registration.mutable_registration()->set_mount_mode(::centurion::v1::WORKSPACE_MOUNT_MODE_READ_WRITE);

  std::string workspace_id;
  {
    const int healthy_fd = connect_loopback(harness.port());
    send_on(healthy_fd, method_register_workspace, registration);
    auto registered_frame = read_frame(healthy_fd);
    REQUIRE(registered_frame.has_value());
    REQUIRE(registered_frame->kind_ == frame_message);
    ::centurion::v1::RegisterWorkspaceResponse registered;
    REQUIRE(registered.ParseFromString(registered_frame->payload_));
    workspace_id = registered.result().workspace().id();
    REQUIRE_FALSE(workspace_id.empty());
    REQUIRE(read_frame(healthy_fd)->kind_ == frame_end);
    ::close(healthy_fd);
  }

  // Break the registry projection. Probes are built per dispatch on that
  // dispatch's own connection, so a connection opened after this point sees the
  // failure without any listener restart.
  execute_sql(harness.workspace.database_path(), "drop table workspace_grants;");

  const int fd = connect_loopback(harness.port());

  // Health first: the registry key is still *present* — it has been in the
  // published contract since the registry landed and clients index it — but now
  // carries `0`, while selection still carries 1. This is the emission side of
  // the asymmetry the gate is built around: a health `0` is not a gate pass,
  // because the gate consults the probe (which answers `nullopt` here), never
  // the health map's `.value_or(0U)` rendering of it.
  ::centurion::v1::CheckRequest health_request;
  health_request.set_service("centurion.v1.WorkspaceService");
  send_on(fd, method_check_health, health_request);
  auto health_frame = read_frame(fd);
  REQUIRE(health_frame.has_value());
  REQUIRE(health_frame->kind_ == frame_message);
  ::centurion::v1::CheckResponse health;
  REQUIRE(health.ParseFromString(health_frame->payload_));
  REQUIRE(health.capabilities().contains("centurion.workspace.registry"));
  CHECK(health.capabilities().at("centurion.workspace.registry") == 0U);
  CHECK(health.capabilities().at("centurion.workspace.selection") == 1U);
  REQUIRE(read_frame(fd)->kind_ == frame_end);

  // The canonical refusal: `unavailable`, naming the unresolved capability, one
  // error frame and no partial result. Not a crash, not a hang, and not the
  // SQLite failure the repository would have produced had the operation been
  // admitted — the message is what proves the gate, and not the store, refused.
  //
  // The typed detail is asserted here, on the bytes that actually crossed the
  // socket, rather than only against the in-process gate. That matters because
  // the detail has to survive three steps a unit test does not exercise: the
  // canonical error contract's typed-detail validator (which fails an unaccepted
  // detail closed by rewriting the whole error to `internal`), `error::detail()`
  // packing it into `ErrorDetail.details`, and the frame encoder serializing it.
  // A client parsing this frame is exactly what the enum value and the field
  // exist for, so this is the assertion that proves the producer reaches one.
  const auto refused_as_unavailable = [&](std::uint8_t method, const auto& message) {
    send_on(fd, method, message);
    auto frame = read_frame(fd);
    REQUIRE(frame.has_value());
    REQUIRE(frame->kind_ == frame_error);
    ::centurion::v1::ErrorDetail detail;
    REQUIRE(detail.ParseFromString(frame->payload_));
    // Unchanged by the typed detail: both were the contract before it existed and
    // remain the contract, so a client reading only these two fields is unaffected.
    CHECK(detail.code() == ::centurion::v1::ERROR_CODE_UNAVAILABLE);
    CHECK(detail.message() == "required capability centurion.workspace.registry is not advertised");
    // Exactly one detail, and it is the workspace one. `internal` here would mean
    // the detail was rejected by the error contract rather than attached.
    REQUIRE(detail.details_size() == 1);
    ::centurion::v1::WorkspaceErrorDetail workspace_detail;
    REQUIRE(detail.details(0).UnpackTo(&workspace_detail));
    CHECK(workspace_detail.reason() == ::centurion::v1::WORKSPACE_FAILURE_REASON_CAPABILITY_UNAVAILABLE);
    REQUIRE(workspace_detail.has_required_capability());
    CHECK(workspace_detail.required_capability() == "centurion.workspace.registry");
    // The key named is the one the gate refused on, which the client can already
    // read out of the health map above — so it can correlate the refusal to the
    // `0` it just saw, which is the whole point of naming it.
    CHECK(health.capabilities().at(workspace_detail.required_capability()) == 0U);
    // No unvalidated caller input echoed back on a pre-validation refusal.
    CHECK_FALSE(workspace_detail.has_workspace_id());
    CHECK_FALSE(workspace_detail.has_current_revision());
  };

  // RegisterWorkspace is the case this exists for; the other three registry-bound
  // operations share the key in `rpc_semantics` and must share its fate, so a
  // change that gated only the mutating ones is caught here.
  registration.set_request_id("01990000-0000-7000-8000-000000005261");
  refused_as_unavailable(method_register_workspace, registration);

  ::centurion::v1::ListWorkspacesRequest list;
  refused_as_unavailable(method_list_workspaces, list);

  ::centurion::v1::ShowWorkspaceRequest show;
  show.set_workspace_id(workspace_id);
  refused_as_unavailable(method_show_workspace, show);

  ::centurion::v1::UnregisterWorkspaceRequest unregister;
  unregister.set_request_id("01990000-0000-7000-8000-000000005262");
  unregister.set_workspace_id(workspace_id);
  unregister.set_expected_revision(1U);
  refused_as_unavailable(method_unregister_workspace, unregister);

  // SelectWorkspace is bound to `centurion.workspace.selection`, whose projection
  // is untouched, so it must clear the capability gate. It still fails — its
  // console and workspace do not resolve — but it must not fail as an
  // unadvertised capability, which is what makes the four refusals above
  // attributable to the registry key.
  ::centurion::v1::SelectWorkspaceRequest select;
  select.set_request_id("01990000-0000-7000-8000-000000005263");
  select.set_console_session_id("01990000-0000-7000-8000-000000005264");
  select.set_workspace_id(workspace_id);
  select.set_expected_workspace_revision(1U);
  send_on(fd, method_select_workspace, select);
  auto select_frame = read_frame(fd);
  REQUIRE(select_frame.has_value());
  REQUIRE(select_frame->kind_ == frame_error);
  ::centurion::v1::ErrorDetail select_detail;
  REQUIRE(select_detail.ParseFromString(select_frame->payload_));
  CHECK_FALSE(select_detail.message().contains("is not advertised"));
  // And it must not be typed as a capability refusal either. A workspace failure
  // that is genuinely something else — here, an unresolvable console and
  // workspace — carries whatever detail its own path produces, but never reason
  // 8, which now belongs exclusively to the capability gate. Without this, a
  // producer that stamped `CAPABILITY_UNAVAILABLE` onto every workspace failure
  // would still satisfy the four positive assertions above.
  for (const auto& carried : select_detail.details()) {
    ::centurion::v1::WorkspaceErrorDetail typed;
    if (carried.UnpackTo(&typed))
      CHECK(typed.reason() != ::centurion::v1::WORKSPACE_FAILURE_REASON_CAPABILITY_UNAVAILABLE);
  }

  ::close(fd);
}

// The other half of the registry probe's contract, and the half that used to be
// missing. The case above drops a whole table the projection joins; this one
// takes away a single `workspaces` column that the probe does *not* name but the
// registry read path does.
//
// `register_root` and the show path format `workspace_columns` into their first
// statement, so once `canonical_daemon_path` is gone under that name they fail at
// prepare time. A probe that listed only `w.id, w.revision, w.status` would still
// compile here and keep advertising `centurion.workspace.registry`, admitting
// every registry operation into a store that cannot serve it — the gate would
// have declared healthy exactly the drift it exists to detect. Because the probe
// derives its workspaces-side projection from that same list, it fails first and
// the operations are refused at the gate instead.
//
// The column is *renamed* rather than dropped because SQLite refuses to drop a
// column named by a CHECK constraint or a trigger, and this one is named by both.
// The effect on every statement that projects it is identical: no such column.
TEST_CASE("loopback listener refuses registry operations when a workspaces column the read path projects is renamed away",
          "[service][tcp][listener][workspace][capability][authorization]") {
  fixture harness("workspace-registry-column-drift");
  std::filesystem::create_directories(harness.workspace.project_path());

  const auto send_on = [](int fd, std::uint8_t method, const auto& message) {
    std::string payload;
    REQUIRE(message.SerializeToString(&payload));
    REQUIRE(send_request(fd, method, payload));
  };

  execute_sql(harness.workspace.database_path(), "alter table workspaces rename column canonical_daemon_path to daemon_path;");

  const int fd = connect_loopback(harness.port());

  // Advertisement narrows first: the registry key stays present (it is a
  // published always-present key) but now carries `0`, while selection — whose
  // projection reads `console_session_workspaces` and is untouched — stays at 1.
  // Two independently probed layers, one broken.
  ::centurion::v1::CheckRequest health_request;
  health_request.set_service("centurion.v1.WorkspaceService");
  send_on(fd, method_check_health, health_request);
  auto health_frame = read_frame(fd);
  REQUIRE(health_frame.has_value());
  REQUIRE(health_frame->kind_ == frame_message);
  ::centurion::v1::CheckResponse health;
  REQUIRE(health.ParseFromString(health_frame->payload_));
  REQUIRE(health.capabilities().contains("centurion.workspace.registry"));
  CHECK(health.capabilities().at("centurion.workspace.registry") == 0U);
  CHECK(health.capabilities().at("centurion.workspace.selection") == 1U);
  REQUIRE(read_frame(fd)->kind_ == frame_end);

  // And the refusal is the capability gate's, not the store's. `RegisterWorkspace`
  // is the operation whose very first statement projects the renamed column, so
  // without the probe covering it this is precisely the call that would have been
  // admitted and then failed as an opaque SQLite error.
  ::centurion::v1::RegisterWorkspaceRequest registration;
  registration.set_request_id("01990000-0000-7000-8000-000000005270");
  registration.set_display_name("column-drift project");
  registration.mutable_registration()->set_mode(::centurion::v1::WORKSPACE_REGISTRATION_MODE_HOST_NATIVE);
  registration.mutable_registration()->set_canonical_host_path(harness.workspace.project_path().string());
  registration.mutable_registration()->set_daemon_path(harness.workspace.project_path().string());
  registration.mutable_registration()->set_mount_mode(::centurion::v1::WORKSPACE_MOUNT_MODE_READ_WRITE);

  const auto refused_as_unavailable = [&](std::uint8_t method, const auto& message) {
    send_on(fd, method, message);
    auto frame = read_frame(fd);
    REQUIRE(frame.has_value());
    REQUIRE(frame->kind_ == frame_error);
    ::centurion::v1::ErrorDetail detail;
    REQUIRE(detail.ParseFromString(frame->payload_));
    CHECK(detail.code() == ::centurion::v1::ERROR_CODE_UNAVAILABLE);
    CHECK(detail.message() == "required capability centurion.workspace.registry is not advertised");
  };

  refused_as_unavailable(method_register_workspace, registration);
  ::centurion::v1::ListWorkspacesRequest list;
  refused_as_unavailable(method_list_workspaces, list);

  ::close(fd);
}

TEST_CASE("loopback listener dispatches typed interaction list and answer operations", "[service][tcp][listener][interaction]") {
  fixture                    harness("interaction-service");
  constexpr std::string_view run_id         = "01990000-0000-7000-8000-000000005210";
  constexpr std::string_view console_id     = "01990000-0000-7000-8000-000000005220";
  constexpr std::string_view interaction_id = "01990000-0000-7000-8000-000000005230";
  create_run(*harness.writer, run_id);
  commit_status_changed(*harness.writer, run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01990000-0000-7000-8000-000000005211");
  commit_status_changed(*harness.writer, run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01990000-0000-7000-8000-000000005212");
  const auto principal = centurion::service::loopback_token_principal(valid_token);
  execute_sql(harness.workspace.database_path(), std::format(R"sql(
INSERT INTO console_sessions (id, owner_principal, status, created_at, updated_at)
VALUES ('{}', '{}', 'open', 1, 1);
INSERT INTO console_entries (id, console_session_id, sequence, kind, content_json, created_at)
VALUES ('01990000-0000-7000-8000-000000005221', '{}', 1, 'command_request', '{{}}', 1);
INSERT INTO console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
VALUES ('{}', '{}', '01990000-0000-7000-8000-000000005221', 'workflow_command', 1);
)sql",
                                                             console_id, principal, console_id, console_id, run_id));
  centurion::store::interaction_repository interactions(*harness.writer_database);
  auto                                     admitted =
      interactions.admit({.value_ = {.id_                  = std::string(interaction_id),
                                     .run_id_              = std::string(run_id),
                                     .command_key_         = "approve",
                                     .activity_id_         = std::nullopt,
                                     .session_id_          = std::nullopt,
                                     .interaction_version_ = 1,
                                     .type_                = centurion::store::interaction_type::approval,
                                     .status_              = centurion::store::interaction_status::pending,
                                     .prompt_              = "Proceed?",
                                     .options_json_        = std::nullopt,
                                     .spec_json_           = R"json({"prompt":"Proceed?","type":"approval","version":1})json",
                                     .spec_sha256_         = "2bfad897a33d14f581146a66b1da6dd4a187255a5b95e2a19bd5a606b258b21d",
                                     .response_json_       = std::nullopt,
                                     .response_sha256_     = std::nullopt,
                                     .requested_event_sequence_ = 4,
                                     .terminal_event_sequence_  = std::nullopt,
                                     .requested_at_             = fixed_time() + std::chrono::milliseconds(4),
                                     .resolved_at_              = std::nullopt,
                                     .expires_at_               = std::nullopt},
                          .expected_event_sequence_     = 3,
                          .expected_control_generation_ = 0,
                          .event_id_                    = "01990000-0000-7000-8000-000000005231",
                          .correlation_id_              = std::string(run_id)});
  REQUIRE(admitted.has_value());

  const int  fd           = connect_loopback(harness.port());
  const auto send_message = [fd](std::uint8_t method, const auto& message) {
    std::string payload;
    REQUIRE(message.SerializeToString(&payload));
    REQUIRE(send_request(fd, method, payload));
  };
  ::centurion::v1::ListInteractionsRequest list;
  list.set_console_session_id(console_id);
  send_message(method_list_interactions, list);
  auto listed_frame = read_frame(fd);
  REQUIRE(listed_frame.has_value());
  REQUIRE(listed_frame->kind_ == frame_message);
  ::centurion::v1::ListInteractionsResponse listed;
  REQUIRE(listed.ParseFromString(listed_frame->payload_));
  REQUIRE(listed.interactions_size() == 1);
  CHECK(listed.interactions(0).id() == interaction_id);
  CHECK(listed.interactions(0).prompt() == "Proceed?");
  REQUIRE(read_frame(fd)->kind_ == frame_end);

  ::centurion::v1::AnswerInteractionRequest answer;
  answer.set_request_id("01990000-0000-7000-8000-000000005240");
  answer.set_console_session_id(console_id);
  answer.set_interaction_id(interaction_id);
  answer.set_answer("approve");
  answer.set_expected_run_sequence(4);
  send_message(method_answer_interaction, answer);
  auto answered_frame = read_frame(fd);
  REQUIRE(answered_frame.has_value());
  REQUIRE(answered_frame->kind_ == frame_message);
  ::centurion::v1::AnswerInteractionResponse answered;
  REQUIRE(answered.ParseFromString(answered_frame->payload_));
  CHECK(answered.result().interaction().response() == "approve");
  CHECK(answered.result().run_released());
  REQUIRE(read_frame(fd)->kind_ == frame_end);

  ::centurion::v1::CheckRequest check;
  check.set_service("centurion.v1.InteractionService");
  send_message(method_check_health, check);
  auto health = read_frame(fd);
  REQUIRE(health.has_value());
  CHECK(health->kind_ == frame_message);
  REQUIRE(read_frame(fd)->kind_ == frame_end);
  ::close(fd);
}

TEST_CASE("loopback listener streams committed console entries live over a real TCP connection",
          "[service][tcp][listener][console][watch][stream]") {
  using namespace std::chrono_literals;
  fixture    harness("console-watch-live");
  const int  control_fd   = connect_loopback(harness.port());
  const auto send_message = [](int fd, std::uint8_t method, const auto& message) {
    std::string payload;
    REQUIRE(message.SerializeToString(&payload));
    REQUIRE(send_request(fd, method, payload));
  };

  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000005198");
  send_message(control_fd, method_create_console, create);
  auto created_frame = read_frame(control_fd);
  REQUIRE(created_frame.has_value());
  ::centurion::v1::CreateConsoleSessionResponse created;
  REQUIRE(created.ParseFromString(created_frame->payload_));
  REQUIRE(read_frame(control_fd)->kind_ == frame_end);

  const int                            watch_fd = connect_loopback(harness.port());
  ::centurion::v1::WatchConsoleRequest watch;
  watch.set_console_session_id(created.session().id());
  send_message(watch_fd, method_watch_console, watch);
  std::this_thread::sleep_for(20ms);

  ::centurion::v1::SubmitConsoleInputRequest submit;
  submit.set_request_id("01990000-0000-7000-8000-000000005199");
  submit.set_console_session_id(created.session().id());
  submit.set_input(std::format("/workflow run {}", definition_id));
  send_message(control_fd, method_submit_console, submit);
  REQUIRE(read_frame(control_fd)->kind_ == frame_message);
  REQUIRE(read_frame(control_fd)->kind_ == frame_end);

  for (std::uint64_t expected = 1; expected <= 2; ++expected) {
    auto frame = read_frame(watch_fd);
    REQUIRE(frame.has_value());
    REQUIRE(frame->kind_ == frame_message);
    ::centurion::v1::WatchConsoleResponse response;
    REQUIRE(response.ParseFromString(frame->payload_));
    CHECK(response.entry().console_session_id() == created.session().id());
    CHECK(response.entry().sequence() == expected);
  }

  ::close(watch_fd);
  ::close(control_fd);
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
        .console_engine_    = harness.console_engine.get(),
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

  SECTION("missing injected console engine") {
    auto created = centurion::service::tcp_listener::create(centurion::service::tcp_listener::config{
        .database_path_     = harness.workspace.database_path(),
        .port_              = 0,
        .notifier_          = &harness.notifier,
        .poll_interval_     = std::chrono::milliseconds(50),
        .expected_token_    = std::string(valid_token),
        .io_executor_       = &harness.io_executor,
        .blocking_executor_ = &harness.blocking_executor,
        .writer_executor_   = &harness.writer_executor,
    });
    REQUIRE_FALSE(created.has_value());
    CHECK(created.error() == "loopback listener requires an injected console engine");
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

// Task 5325: durable guard on the fail-open console-repository branch. The
// wire-facing listener composition must construct run_service with a non-null
// console_repository so a run bearing foreign console lineage is gated to a
// not-found projection on BOTH GetRun and WatchRun (which share
// authorize_run_lineage as of task 5319). authorize_run_lineage fails open —
// returning an ungated {} — only when _console_repository is null, which is
// legitimate solely for the embedded single-principal and test compositions. A
// refactor that dropped the production console_repository would silently reopen
// that authorization bypass; this test catches it, because the gated run would
// then be served over the wire instead of hidden.
TEST_CASE("loopback listener gates a foreign-console run on GetRun and WatchRun through a non-null console repository",
          "[service][tcp][listener][authorization][lineage]") {
  fixture                    harness("listener-foreign-lineage");
  constexpr std::string_view gated_run_id    = "01990000-0000-7000-8000-000000009010";
  constexpr std::string_view baseline_run_id = "01990000-0000-7000-8000-000000009011";
  create_run(*harness.writer, gated_run_id);
  create_run(*harness.writer, baseline_run_id);
  // Only the first run acquires console lineage, and its console is owned by a
  // principal the loopback caller is not.
  link_run_to_foreign_console(harness.workspace.database_path(), gated_run_id);

  const int fd = connect_loopback(harness.port());

  // GetRun on the foreign-lineage run is indistinguishable from an absent run.
  REQUIRE(send_request(fd, method_get_run, get_run_payload(gated_run_id)));
  auto get_frame = read_frame(fd);
  REQUIRE(get_frame.has_value());
  REQUIRE(get_frame->kind_ == frame_error);
  ::centurion::v1::ErrorDetail get_detail;
  REQUIRE(get_detail.ParseFromString(get_frame->payload_));
  CHECK(get_detail.code() == ::centurion::v1::ERROR_CODE_NOT_FOUND);

  // WatchRun (replay-only, no console named) enforces the same gate through the
  // shared lineage rule and never streams the run's events.
  REQUIRE(send_request(fd, method_watch_run, watch_run_payload(gated_run_id, 0, true)));
  auto watch_frame = read_frame(fd);
  REQUIRE(watch_frame.has_value());
  REQUIRE(watch_frame->kind_ == frame_error);
  ::centurion::v1::ErrorDetail watch_detail;
  REQUIRE(watch_detail.ParseFromString(watch_frame->payload_));
  CHECK(watch_detail.code() == ::centurion::v1::ERROR_CODE_NOT_FOUND);

  // Positive control: a run with no console lineage stays on the ungated baseline
  // run surface, so the not-found projections above are the lineage gate at work,
  // not a run the listener simply cannot serve.
  REQUIRE(send_request(fd, method_get_run, get_run_payload(baseline_run_id)));
  auto baseline_frame = read_frame(fd);
  REQUIRE(baseline_frame.has_value());
  REQUIRE(baseline_frame->kind_ == frame_message);
  ::centurion::v1::GetRunResponse baseline_response;
  REQUIRE(baseline_response.ParseFromString(baseline_frame->payload_));
  CHECK(baseline_response.run().id() == baseline_run_id);

  ::close(fd);
}

// Task 6470 review FINDING-1: the bundle-axis twin of the guard above, and it
// exists for the identical reason. `authorize_run_lineage` consults the bundle
// admission only when the service was composed with a non-null
// `bundle_repository`; with it null the call reaches the console lineage check,
// where a bundle-admitted run is *not* linked (the schema forbids it carrying a
// console link at all), so the gate returns an ungated result and the run is
// served over the wire.
//
// The consequence is not theoretical: this listener authenticates every caller to
// one shared-token principal, so any holder of that token could read another
// principal's bundle-admitted run — its durable input and its complete event
// history — through GetRun, WatchRun, or FollowRun. None of those are bundle
// methods, so the fact that this transport routes no bundle method does not help;
// the run was admitted over the Unix listener into the same database.
//
// A refactor that dropped `&bundle_repository` from the listener composition would
// silently reopen that authorization bypass. This test catches it: the gated run
// would then be served instead of hidden, on all three read operations.
TEST_CASE("loopback listener gates a foreign-bundle run on GetRun, WatchRun and FollowRun through a non-null bundle repository",
          "[service][tcp][listener][authorization][bundle]") {
  fixture                    harness("listener-foreign-bundle");
  constexpr std::string_view gated_run_id    = "01990000-0000-7000-8000-000000009020";
  constexpr std::string_view baseline_run_id = "01990000-0000-7000-8000-000000009021";
  create_run(*harness.writer, gated_run_id);
  create_run(*harness.writer, baseline_run_id);
  // Only the first run is admitted under a bundle, and its admitting principal is
  // not the loopback caller.
  admit_run_to_foreign_bundle(harness.workspace.database_path(), gated_run_id);

  const int fd = connect_loopback(harness.port());

  // GetRun on the foreign-bundle run is indistinguishable from an absent run.
  REQUIRE(send_request(fd, method_get_run, get_run_payload(gated_run_id)));
  auto get_frame = read_frame(fd);
  REQUIRE(get_frame.has_value());
  REQUIRE(get_frame->kind_ == frame_error);
  ::centurion::v1::ErrorDetail get_detail;
  REQUIRE(get_detail.ParseFromString(get_frame->payload_));
  CHECK(get_detail.code() == ::centurion::v1::ERROR_CODE_NOT_FOUND);

  // WatchRun (replay-only) shares authorize_run_lineage and never streams the
  // run's events.
  REQUIRE(send_request(fd, method_watch_run, watch_run_payload(gated_run_id, 0, true)));
  auto watch_frame = read_frame(fd);
  REQUIRE(watch_frame.has_value());
  REQUIRE(watch_frame->kind_ == frame_error);
  ::centurion::v1::ErrorDetail watch_detail;
  REQUIRE(watch_detail.ParseFromString(watch_frame->payload_));
  CHECK(watch_detail.code() == ::centurion::v1::ERROR_CODE_NOT_FOUND);

  // FollowRun (the live, non-replay-only branch) is asserted separately rather
  // than assumed to follow from WatchRun: it reaches the gate through
  // dispatch_follow_run, a different call path, and it is the operation that would
  // stream the run's history indefinitely if it ever admitted.
  const int follow_fd = connect_loopback(harness.port());
  REQUIRE(send_request(follow_fd, method_watch_run, watch_run_payload(gated_run_id, 0, false)));
  auto follow_frame = read_frame(follow_fd);
  REQUIRE(follow_frame.has_value());
  REQUIRE(follow_frame->kind_ == frame_error);
  ::centurion::v1::ErrorDetail follow_detail;
  REQUIRE(follow_detail.ParseFromString(follow_frame->payload_));
  CHECK(follow_detail.code() == ::centurion::v1::ERROR_CODE_NOT_FOUND);
  ::close(follow_fd);

  // Positive control: a run with no bundle admission stays on the ungated baseline
  // run surface, so the three not-found projections above are the ownership gate at
  // work rather than a run the listener simply cannot serve.
  REQUIRE(send_request(fd, method_get_run, get_run_payload(baseline_run_id)));
  auto baseline_frame = read_frame(fd);
  REQUIRE(baseline_frame.has_value());
  REQUIRE(baseline_frame->kind_ == frame_message);
  ::centurion::v1::GetRunResponse baseline_response;
  REQUIRE(baseline_response.ParseFromString(baseline_frame->payload_));
  CHECK(baseline_response.run().id() == baseline_run_id);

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

TEST_CASE("a replay-only WatchRun outliving the unary default deadline keeps every committed event",
          "[service][tcp][listener][watch][deadline][replay]") {
  // The post-dispatch boundary check used to run for every non-mutating operation
  // and replace `output` wholesale with a single `deadline_exceeded` frame. For a
  // replay-only WatchRun that output vector holds the entire buffered event set, so
  // a replay outliving the 30s unary default destroyed committed domain events —
  // which ADR-0032 forbids ("no committed domain event is discarded").
  //
  // Two things now prevent that: the transport wires `requested_deadline_` to the
  // stream's declared 24h maximum instead of inheriting the 30s unary default, and
  // streaming operations are exempt from the unary boundary check entirely. The
  // deadline arithmetic itself is asserted in run_service_tests.cpp
  // ("canonical RPC streams keep their declared long-lived deadline") because
  // crossing 30s of real time in this suite is not acceptable; this case pins the
  // end-to-end invariant that the buffered set survives to the client intact.
  fixture                    harness("watch-replay-deadline");
  constexpr std::string_view run_id = "01990000-0000-7000-8000-000000000701";
  create_run(*harness.writer, run_id);
  commit_status_changed(*harness.writer, run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01990000-0000-7000-8000-0000000007b1");
  commit_status_changed(*harness.writer, run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01990000-0000-7000-8000-0000000007b2");
  commit_completed(*harness.writer, run_id, 3, "01990000-0000-7000-8000-0000000007b3");

  const int fd = connect_loopback(harness.port());
  REQUIRE(send_request(fd, method_watch_run, watch_run_payload(run_id, 0, true)));

  // Every committed event survives, in durable sequence order, with no gap.
  for (std::uint64_t sequence = 1U; sequence <= 4U; ++sequence) {
    auto frame = read_frame(fd);
    REQUIRE(frame.has_value());
    INFO("sequence " << sequence);
    REQUIRE(frame->kind_ == frame_message);
    ::centurion::v1::WatchRunResponse response;
    REQUIRE(response.ParseFromString(frame->payload_));
    CHECK(response.event().run_id() == run_id);
    CHECK(response.event().sequence() == sequence);
  }

  // ...and the stream ends normally rather than in a spurious deadline error.
  auto end = read_frame(fd);
  REQUIRE(end.has_value());
  CHECK(end->kind_ == frame_end);
  CHECK(end->kind_ != frame_error);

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

TEST_CASE("loopback bounded WatchRun drains or resumes without losing a committed event",
          "[service][tcp][listener][watch][backpressure][resume][security-gate]") {
  // End-to-end guard for the committed-event-loss regression (ADR-0032). The run
  // is durably terminal before the follow starts, so the producer reads all four
  // events in one page; the consumer refuses a non-terminal frame while later
  // frames are queued -- the shape that used to drop the refused event.
  //
  // The refusal is forced by an observable gate (`stream_output_refuse_nth_frame_`)
  // instead of racing a large frame against a shrunken socket buffer. The old
  // timing coincidence sometimes drained fully and never exercised the refusal, so
  // the guard was probabilistic; forcing the second stream frame to be refused
  // makes the refuse-then-resume path run on every invocation and the outcome
  // deterministic. Post-fix the client sees event 1, a resumable exhaustion pinned
  // at cursor 1, and a gap-free re-read of 2-4.
  //
  // Whether the producer has already set `producer_complete_` at the instant of
  // the refusal is a server-side thread race this end-to-end test does not pin;
  // the deterministic proof that the completion guard is overridden without losing
  // the refused cursor lives in the bounded_stream unit tests (the
  // "[cancel][resume][adr-0032]" cases), which gate that ordering exactly.
  fixture                    harness("watch-slow-consumer");
  constexpr std::string_view run_id = "01990000-0000-7000-8000-000000000401";
  create_run(*harness.writer, run_id);
  commit_status_changed(*harness.writer, run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01990000-0000-7000-8000-0000000004a1");
  commit_status_changed(*harness.writer, run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01990000-0000-7000-8000-0000000004a2");
  commit_completed(*harness.writer, run_id, 3, "01990000-0000-7000-8000-0000000004a3");

  auto bounded = centurion::service::tcp_listener::create(centurion::service::tcp_listener::config{
      .database_path_            = harness.workspace.database_path(),
      .port_                     = 0,
      .notifier_                 = &harness.notifier,
      .poll_interval_            = std::chrono::milliseconds(50),
      .max_stream_output_frames_ = 1,
      // Force the second stream frame (event sequence 2) to be refused. Event 1 is
      // accepted, so the sink's last accepted cursor is 1 and the refused event 2
      // is still queued behind the terminal event 4.
      .stream_output_refuse_nth_frame_ = 2,
      .expected_token_                 = std::string(valid_token),
      .io_executor_                    = &harness.io_executor,
      .blocking_executor_              = &harness.blocking_executor,
      .writer_executor_                = &harness.writer_executor,
      .console_engine_                 = harness.console_engine.get(),
  });
  REQUIRE(bounded.has_value());

  const int fd = connect_loopback((*bounded)->port());
  REQUIRE(send_request(fd, method_watch_run, watch_run_payload(run_id, 0, false)));

  std::uint64_t last_accepted = 0;
  bool          exhausted     = false;
  while (true) {
    auto frame = read_frame(fd);
    REQUIRE(frame.has_value());
    if (frame->kind_ == frame_end) {
      REQUIRE(last_accepted == 4U);
      break;
    }
    if (frame->kind_ == frame_error) {
      ::centurion::v1::ErrorDetail detail;
      REQUIRE(detail.ParseFromString(frame->payload_));
      CHECK(detail.code() == ::centurion::v1::ERROR_CODE_RESOURCE_EXHAUSTED);
      CHECK(detail.message().find(std::format("resume after_sequence={}", last_accepted)) != std::string::npos);
      exhausted = true;
      break;
    }

    REQUIRE(frame->kind_ == frame_message);
    ::centurion::v1::WatchRunResponse response;
    REQUIRE(response.ParseFromString(frame->payload_));
    REQUIRE(response.event().sequence() == last_accepted + 1U);
    last_accepted = response.event().sequence();
  }
  ::close(fd);

  if (exhausted) {
    const int resumed_fd = connect_loopback(harness.port());
    REQUIRE(send_request(resumed_fd, method_watch_run, watch_run_payload(run_id, last_accepted, true)));
    for (std::uint64_t sequence = last_accepted + 1U; sequence <= 4; ++sequence) {
      auto frame = read_frame(resumed_fd);
      REQUIRE(frame.has_value());
      REQUIRE(frame->kind_ == frame_message);
      ::centurion::v1::WatchRunResponse response;
      REQUIRE(response.ParseFromString(frame->payload_));
      CHECK(response.event().sequence() == sequence);
    }
    auto end = read_frame(resumed_fd);
    REQUIRE(end.has_value());
    REQUIRE(end->kind_ == frame_end);
    ::close(resumed_fd);
  }
}

TEST_CASE("loopback enforces per-operation request bounds and safe unknown-field handling before repository access",
          "[service][tcp][listener][rpc][bounds][unknown-fields]") {
  fixture harness("rpc-operation-validation");

  auto unknown = ::centurion::v1::GetRunRequest{};
  unknown.GetReflection()->MutableUnknownFields(&unknown)->AddVarint(99, 1);
  int fd = connect_loopback(harness.listener->port());
  REQUIRE(send_request(fd, method_get_run, unknown.SerializeAsString()));
  auto frame = read_frame(fd);
  REQUIRE(frame.has_value());
  REQUIRE(frame->kind_ == frame_error);
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(frame->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT);
  CHECK(detail.message() == "request contains unknown fields");
  ::close(fd);

  fd = connect_loopback(harness.listener->port());
  REQUIRE(send_request(fd, method_get_run, std::string(4U * 1024U + 1U, 'x')));
  frame = read_frame(fd);
  REQUIRE(frame.has_value());
  REQUIRE(frame->kind_ == frame_error);
  REQUIRE(detail.ParseFromString(frame->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_RESOURCE_EXHAUSTED);
  ::close(fd);
}

// ADR-0034: an item that exceeds the serialization bound on its own is not
// resumable. Reconnecting from the last-safe cursor re-reads the same item and
// terminates identically, so the server must not report `resource_exhausted` and
// promise forward progress that cannot happen. The second leg of this test
// reconnects at the last-safe cursor and asserts the identical termination — the
// unbounded reconnect loop the `internal` mapping exists to make visible.
TEST_CASE("loopback WatchRun terminates an oversized item with internal and the last delivered cursor",
          "[service][tcp][listener][watch][serialization][resume]") {
  fixture                    harness("watch-serialization-bound");
  constexpr std::string_view run_id = "01990000-0000-7000-8000-000000000402";
  create_run(*harness.writer, run_id);
  commit_status_changed(*harness.writer, run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01990000-0000-7000-8000-0000000004b1");
  commit_status_changed(*harness.writer, run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01990000-0000-7000-8000-0000000004b2");
  commit_completed(*harness.writer, run_id, 3, "01990000-0000-7000-8000-0000000004b3",
                   std::format("{{\"padding\":\"{}\"}}", std::string(1024U * 1024U, 'x')));

  const auto assert_oversized_item_termination = [&harness, run_id](std::uint64_t cursor, bool replay_only) {
    const int fd = connect_loopback(harness.port());
    REQUIRE(send_request(fd, method_watch_run, watch_run_payload(run_id, cursor, replay_only)));

    for (auto sequence = cursor + 1U; sequence <= 3U; ++sequence) {
      ::centurion::v1::WatchRunResponse response;
      do {
        auto frame = read_frame(fd);
        REQUIRE(frame.has_value());
        REQUIRE(frame->kind_ == frame_message);
        REQUIRE(response.ParseFromString(frame->payload_));
        if (response.has_keepalive()) {
          CHECK_FALSE(response.has_event());
          CHECK(response.keepalive().last_sequence() == sequence - 1U);
        }
      } while (response.has_keepalive());
      REQUIRE(response.has_event());
      REQUIRE(response.event().sequence() == sequence);
    }

    auto rejected = read_frame(fd);
    REQUIRE(rejected.has_value());
    REQUIRE(rejected->kind_ == frame_error);
    ::centurion::v1::ErrorDetail detail;
    REQUIRE(detail.ParseFromString(rejected->payload_));
    // ADR-0034: the oversized item maps to `internal`, never `resource_exhausted`
    // (which would promise a resumable reconnect) and never `out_of_range` (which
    // reads as a cursor fault and invites the same retry; the wire enum has no
    // out-of-range member, so `resource_exhausted` is the live wrong answer).
    CHECK(detail.code() == ::centurion::v1::ERROR_CODE_INTERNAL);
    CHECK(detail.code() != ::centurion::v1::ERROR_CODE_RESOURCE_EXHAUSTED);
    // ADR-0032 requires a *typed* last-safe durable cursor, not a cursor formatted
    // into the human-readable message. The message text is not the resume contract.
    // Under `internal` the cursor is operator inspection evidence, not a resume point.
    REQUIRE(detail.details_size() == 1);
    ::centurion::v1::StreamCursorDetail resume;
    REQUIRE(detail.details(0).UnpackTo(&resume));
    CHECK(resume.stream() == "centurion.v1.RunService.WatchRun");
    CHECK(resume.last_safe_sequence() == 3U);
    ::close(fd);
  };

  assert_oversized_item_termination(0, false);
  // Reconnecting from the reported last-safe cursor re-reads the same oversized
  // item and terminates identically: the non-resumability ADR-0034 classifies.
  assert_oversized_item_termination(3, true);
}

// WatchConsole (:860) and WatchModels (:979) both close the connection after a
// replay-only stream overflows (`close_after = !replay_only || serialization_failed`
// reduces to `serialization_failed` on the replay-only branch). WatchRun's
// replay-only branch previously never set `close_after`, so an overflowed
// replay-only WatchRun left the connection open — the lone disposition asymmetry
// among the three streams. This pins the two halves of the aligned disposition:
// a clean replay leaves the connection reusable; an overflow termination closes it.
TEST_CASE("loopback WatchRun replay-only overflow closes the connection while a clean replay keeps it open",
          "[service][tcp][listener][watch][replay][disposition]") {
#if defined(__linux__)
  // The overflow leg sends a follow-up request that races the server-initiated
  // close; ignore SIGPIPE the way the oversized-frame test does.
  scoped_sigpipe_ignore ignore_sigpipe;
#endif
  fixture harness("watch-replay-disposition");

  // A clean replay-only WatchRun leaves the connection open: a follow-up GetRun on
  // the same socket is served, proving `close_after` stayed false.
  constexpr std::string_view clean_run_id = "01990000-0000-7000-8000-000000000801";
  create_run(*harness.writer, clean_run_id);
  const int clean_fd = connect_loopback(harness.port());
  REQUIRE(send_request(clean_fd, method_watch_run, watch_run_payload(clean_run_id, 0, true)));
  auto replayed = read_frame(clean_fd);
  REQUIRE(replayed.has_value());
  REQUIRE(replayed->kind_ == frame_message);
  auto clean_end = read_frame(clean_fd);
  REQUIRE(clean_end.has_value());
  REQUIRE(clean_end->kind_ == frame_end);
  REQUIRE(send_request(clean_fd, method_get_run, get_run_payload(clean_run_id)));
  auto reused = read_frame(clean_fd);
  REQUIRE(reused.has_value());
  CHECK(reused->kind_ == frame_message); // connection was reused, not closed
  ::close(clean_fd);

  // An overflowing replay-only WatchRun (oversized terminal event) terminates with
  // the typed error and then closes the connection: a follow-up GetRun on the same
  // socket receives no frame because the peer has hung up.
  constexpr std::string_view overflow_run_id = "01990000-0000-7000-8000-000000000802";
  create_run(*harness.writer, overflow_run_id);
  commit_status_changed(*harness.writer, overflow_run_id, centurion::store::run_status::pending,
                        centurion::store::run_status::runnable, 1, "01990000-0000-7000-8000-0000000008b1");
  commit_status_changed(*harness.writer, overflow_run_id, centurion::store::run_status::runnable,
                        centurion::store::run_status::running, 2, "01990000-0000-7000-8000-0000000008b2");
  commit_completed(*harness.writer, overflow_run_id, 3, "01990000-0000-7000-8000-0000000008b3",
                   std::format("{{\"padding\":\"{}\"}}", std::string(1024U * 1024U, 'x')));
  const int overflow_fd = connect_loopback(harness.port());
#if defined(SO_NOSIGPIPE)
  const int nosigpipe = 1;
  ::setsockopt(overflow_fd, SOL_SOCKET, SO_NOSIGPIPE, &nosigpipe, sizeof(nosigpipe));
#endif
  REQUIRE(send_request(overflow_fd, method_watch_run, watch_run_payload(overflow_run_id, 0, true)));

  // The non-oversized events replay, then the oversized terminal event trips the
  // typed termination frame.
  std::optional<framed_response> rejected;
  while (true) {
    auto frame = read_frame(overflow_fd);
    REQUIRE(frame.has_value());
    if (frame->kind_ == frame_error) {
      rejected = std::move(frame);
      break;
    }
    REQUIRE(frame->kind_ == frame_message);
  }
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(rejected->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_INTERNAL);

  // close_after is now true, so the peer closed: a follow-up request gets EOF, not a
  // served response. An unaligned (still-open) connection would answer the GetRun.
  static_cast<void>(send_request(overflow_fd, method_get_run, get_run_payload(overflow_run_id)));
  auto after_close = read_frame(overflow_fd);
  CHECK_FALSE(after_close.has_value());
  ::close(overflow_fd);
}

TEST_CASE("loopback listener rejects an oversized frame with a classified error", "[service][tcp][listener][security-gate]") {
#if defined(__linux__)
  // libuv's Unix test runner ignores SIGPIPE process-wide. Mirror that test
  // harness policy while deliberately racing writes against a peer close.
  scoped_sigpipe_ignore ignore_sigpipe;
#endif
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
      .console_engine_    = harness.console_engine.get(),
  });
  REQUIRE(small.has_value());

  const int fd = connect_loopback((*small)->port());
  REQUIRE(send_raw_header(fd, method_get_run, 4096)); // declared length far exceeds the 64-byte cap
  auto frame = read_frame(fd);
  REQUIRE(frame.has_value());
  REQUIRE(frame->kind_ == frame_error);
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(frame->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_RESOURCE_EXHAUSTED);

  ::close(fd);

  const int                    streaming_fd = connect_loopback((*small)->port());
  std::array<unsigned char, 5> header{};
  header[0] = method_watch_console;
  header[4] = 64; // individually valid declaration, followed by adversarial excess bytes
  REQUIRE(send_all(streaming_fd, header.data(), header.size()));
  const std::string excess(256, 'x');
  REQUIRE(send_all(streaming_fd, excess.data(), excess.size()));
  auto streaming_frame = read_frame(streaming_fd);
  REQUIRE(streaming_frame.has_value());
  REQUIRE(streaming_frame->kind_ == frame_error);
  REQUIRE(detail.ParseFromString(streaming_frame->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_UNAUTHENTICATED);
  ::close(streaming_fd);
}

TEST_CASE("loopback listener rejects malformed protobuf and secret-bearing authentication without echo or instability",
          "[service][tcp][listener][auth][protobuf][redaction][security-gate]") {
  fixture harness("hostile-wire-input");

  constexpr std::string_view secret_fixture = "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff";
  const int                  denied_fd      = connect_loopback(harness.port());
  REQUIRE(send_request_with_token(denied_fd, method_submit_console, secret_fixture, "secret-bearing-malformed-payload"));
  auto denied = read_frame(denied_fd);
  REQUIRE(denied.has_value());
  REQUIRE(denied->kind_ == frame_error);
  ::centurion::v1::ErrorDetail detail;
  REQUIRE(detail.ParseFromString(denied->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_UNAUTHENTICATED);
  CHECK_FALSE(detail.message().contains(secret_fixture));
  CHECK_FALSE(detail.message().contains("secret-bearing-malformed-payload"));
  ::close(denied_fd);

  const int malformed_fd = connect_loopback(harness.port());
  REQUIRE(send_request(malformed_fd, method_submit_console, std::string{"\x0f\xff\x7f", 3}));
  auto malformed = read_frame(malformed_fd);
  REQUIRE(malformed.has_value());
  REQUIRE(malformed->kind_ == frame_error);
  REQUIRE(detail.ParseFromString(malformed->payload_));
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_INVALID_ARGUMENT);
  CHECK(detail.message() == "malformed request payload");
  ::close(malformed_fd);

  const int                     probe_fd = connect_loopback(harness.port());
  ::centurion::v1::CheckRequest check;
  std::string                   payload;
  REQUIRE(check.SerializeToString(&payload));
  REQUIRE(send_request(probe_fd, method_check_health, payload));
  auto healthy = read_frame(probe_fd);
  REQUIRE(healthy.has_value());
  REQUIRE(healthy->kind_ == frame_message);
  ::centurion::v1::CheckResponse response;
  REQUIRE(response.ParseFromString(healthy->payload_));
  CHECK(response.status() == ::centurion::v1::HEALTH_STATUS_SERVING);
  REQUIRE(read_frame(probe_fd)->kind_ == frame_end);
  ::close(probe_fd);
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

TEST_CASE("loopback listener shutdown observes drain progress only through published edges",
          "[service][tcp][listener][shutdown][concurrency]") {
  fixture                    harness("shutdown-drain-race");
  constexpr std::string_view run_id = "01990000-0000-7000-8000-000000000502";
  create_run(*harness.writer, run_id);

  // Several connections leave the loop thread mutating its connection list and
  // in-flight job count exactly while the shutting-down thread evaluates the
  // drain condition. The drain state is loop-owned, so the waiter must read
  // only the edges the loop publishes; under ThreadSanitizer a waiter that
  // reads the loop-owned fields directly reports here.
  std::vector<int> sockets;
  for (int index = 0; index < 6; ++index) {
    const int fd = connect_loopback(harness.port());
    REQUIRE(fd >= 0);
    sockets.push_back(fd);
    REQUIRE(send_request(fd, index % 2 == 0 ? method_watch_run : method_get_run,
                         index % 2 == 0 ? watch_run_payload(run_id, 0, false) : get_run_payload(run_id)));
  }

  auto done = std::async(std::launch::async, [&harness] { harness.listener->shutdown(); });
  REQUIRE(done.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
  done.get();
  // Shutdown is idempotent and must not re-enter the wait once drained.
  harness.listener->shutdown();

  for (const int fd : sockets) {
    ::close(fd);
  }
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
      .console_engine_    = harness.console_engine.get(),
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

TEST_CASE("loopback listener reconciles stale console turns before becoming reachable",
          "[service][tcp][listener][console][readiness][recovery]") {
  fixture                              harness("console-readiness-reconcile");
  constexpr std::string_view           session_id = "01990000-0000-7000-8000-000000005401";
  constexpr std::string_view           entry_id   = "01990000-0000-7000-8000-000000005402";
  constexpr std::string_view           turn_id    = "01990000-0000-7000-8000-000000005403";
  constexpr std::string_view           run_id     = "01990000-0000-7000-8000-000000005404";
  const auto                           principal  = centurion::service::loopback_token_principal(valid_token);
  centurion::store::console_repository consoles(*harness.writer_database);
  REQUIRE(consoles
              .create_session({.id_              = std::string(session_id),
                               .owner_principal_ = principal,
                               .title_           = "stale turn",
                               .created_at_      = fixed_time()})
              .has_value());
  const auto admission = centurion::store::console_turn_admission{
      .principal_                  = principal,
      .input_entry_                = {.id_                 = std::string(entry_id),
                                      .console_session_id_ = std::string(session_id),
                                      .kind_               = centurion::store::console_entry_kind::user_input,
                                      .commit_key_         = std::nullopt,
                                      .content_json_       = R"json({"text":"hello"})json",
                                      .created_at_         = fixed_time()},
      .turn_id_                    = std::string(turn_id),
      .response_commit_key_        = "response:listener-readiness",
      .terminal_notice_commit_key_ = "notice:listener-readiness",
      .run_                        = {.id_                    = std::string(run_id),
                                      .definition_id_         = std::string(definition_id),
                                      .parent_run_id_         = std::nullopt,
                                      .root_run_id_           = std::nullopt,
                                      .continued_from_run_id_ = std::nullopt,
                                      .history_generation_    = 0,
                                      .parent_command_key_    = std::nullopt,
                                      .input_json_            = "{}",
                                      .policy_snapshot_json_  = default_admission_snapshots().first,
                                      .budget_snapshot_json_  = default_admission_snapshots().second,
                                      .auto_resume_           = true,
                                      .event_id_              = "01990000-0000-7000-8000-000000005405",
                                      .correlation_id_        = std::string(run_id),
                                      .started_payload_json_  = "{}",
                                      .created_at_            = fixed_time()},
  };
  REQUIRE(consoles
              .admit_turn(admission, {.principal_      = principal,
                                      .request_id_     = "01990000-0000-7000-8000-000000005406",
                                      .api_version_    = "centurion.v1",
                                      .service_        = "centurion.v1.ConsoleService",
                                      .method_         = "SubmitConsoleInput",
                                      .request_sha256_ = std::string(64, 'a')})
              .has_value());
  commit_status_changed(*harness.writer, run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01990000-0000-7000-8000-000000005407");
  commit_status_changed(*harness.writer, run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01990000-0000-7000-8000-000000005408");
  REQUIRE(harness.writer
              ->transition_run({.run_id_             = std::string(run_id),
                                .expected_status_    = centurion::store::run_status::running,
                                .expected_sequence_  = 3,
                                .target_status_      = centurion::store::run_status::failed,
                                .result_json_        = std::nullopt,
                                .error_json_         = R"json({"code":"failed"})json",
                                .event_id_           = "01990000-0000-7000-8000-000000005409",
                                .event_type_         = "workflow.failed",
                                .command_key_        = std::nullopt,
                                .activity_id_        = std::nullopt,
                                .causation_event_id_ = std::nullopt,
                                .correlation_id_     = std::string(run_id),
                                .payload_json_       = R"json({"error":{"code":"failed"}})json",
                                .created_at_         = fixed_time() + std::chrono::milliseconds(1)})
              .has_value());

  centurion::service::console_engine unreconciled(harness.workspace.database_path());
  auto                               ready = centurion::service::tcp_listener::create(centurion::service::tcp_listener::config{
      .database_path_     = harness.workspace.database_path(),
      .port_              = 0,
      .notifier_          = &harness.notifier,
      .poll_interval_     = std::chrono::milliseconds(50),
      .expected_token_    = std::string(valid_token),
      .io_executor_       = &harness.io_executor,
      .blocking_executor_ = &harness.blocking_executor,
      .writer_executor_   = &harness.writer_executor,
      .console_engine_    = &unreconciled,
  });
  REQUIRE(ready.has_value());
  const int                            fd = connect_loopback((*ready)->port());
  ::centurion::v1::WatchConsoleRequest watch;
  watch.set_console_session_id(std::string(session_id));
  watch.set_replay_only(true);
  std::string watch_payload;
  REQUIRE(watch.SerializeToString(&watch_payload));
  REQUIRE(send_request(fd, method_watch_console, watch_payload));
  for (const auto expected_kind :
       {::centurion::v1::CONSOLE_ENTRY_KIND_USER_INPUT, ::centurion::v1::CONSOLE_ENTRY_KIND_DAEMON_NOTICE}) {
    auto frame = read_frame(fd);
    REQUIRE(frame.has_value());
    REQUIRE(frame->kind_ == frame_message);
    ::centurion::v1::WatchConsoleResponse response;
    REQUIRE(response.ParseFromString(frame->payload_));
    CHECK(response.entry().kind() == expected_kind);
    REQUIRE(response.entry().has_turn());
    CHECK(response.entry().turn().id() == turn_id);
    CHECK(response.entry().turn().input_entry_id() == entry_id);
    CHECK(response.entry().turn().run_id() == run_id);
    CHECK(response.entry().turn().status() == ::centurion::v1::CONSOLE_TURN_STATUS_FAILED);
    CHECK_FALSE(response.entry().turn().terminal_notice_entry_id().empty());
    if (expected_kind == ::centurion::v1::CONSOLE_ENTRY_KIND_DAEMON_NOTICE) {
      CHECK(response.entry().turn().terminal_notice_entry_id() == response.entry().id());
    }
    REQUIRE(response.entry().run_links_size() == 1);
    CHECK(response.entry().run_links(0).run_id() == run_id);
    CHECK(response.entry().run_links(0).source_entry_id() == entry_id);
    CHECK(response.entry().run_links(0).relationship() == ::centurion::v1::CONSOLE_RUN_RELATIONSHIP_CHAT_TURN);
  }
  REQUIRE(read_frame(fd)->kind_ == frame_end);
  ::close(fd);

  auto reconciled_turn = consoles.turn_for_entry(entry_id);
  REQUIRE(reconciled_turn.has_value());
  REQUIRE(reconciled_turn->has_value());
  CHECK((**reconciled_turn).status_ == centurion::store::console_turn_status::failed);
  auto transcript = consoles.watch_page(principal, session_id, 0, 10);
  REQUIRE(transcript.has_value());
  REQUIRE(transcript->entries_.size() == 2U);
  CHECK(transcript->entries_.back().kind_ == centurion::store::console_entry_kind::daemon_notice);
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
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_UNAUTHENTICATED);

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
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_UNAUTHENTICATED);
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
  CHECK(detail.code() == ::centurion::v1::ERROR_CODE_UNAUTHENTICATED);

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

TEST_CASE("loopback listener shutdown drains an admitted serialized writer job",
          "[service][tcp][listener][ledger][shutdown][fault-matrix][recovery]") {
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
  centurion::service::console_engine console_engine(workspace.database_path());
  REQUIRE(console_engine.reconcile().has_value());

  auto default_bind = centurion::service::tcp_listener::create(centurion::service::tcp_listener::config{
      .database_path_     = workspace.database_path(),
      .port_              = 0,
      .notifier_          = &notifier,
      .poll_interval_     = std::chrono::milliseconds(50),
      .expected_token_    = std::string(valid_token),
      .io_executor_       = &io_executor,
      .blocking_executor_ = &blocking_executor,
      .writer_executor_   = &writer_executor,
      .console_engine_    = &console_engine,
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
      .console_engine_      = &console_engine,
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

TEST_CASE("loopback listener round-trips an authorized artifact begin/upload/commit/download over a real socket",
          "[service][tcp][listener][artifact]") {
  // End-to-end proof that the ArtifactService is wire-reachable over loopback:
  // begin -> upload (multiple client-sent chunk frames) -> commit -> metadata
  // reads -> server-streamed download, with the downloaded bytes and digest
  // matching what was uploaded. The lineage is created over the same wire
  // (create console + submit a `/workflow run`) so authorization runs against a
  // console owned by the loopback principal, exactly as a real client would.
  constexpr std::size_t chunk_size = 1024U;
  const std::string     content    = std::string(chunk_size, 'a') + std::string(100U, 'b');

  // The values differ from the public listener defaults. Seeing this chunk
  // size in the real socket response proves the transport preserves the
  // daemon-composed service-plane snapshot instead of recreating a local
  // artifact_service with stale limits.
  fixture    harness("artifact-round-trip", std::pair{chunk_size, std::uint64_t{4U * 1024U}});
  const int  fd           = connect_loopback(harness.port());
  const auto send_message = [fd](std::uint8_t method, const auto& message) {
    std::string payload;
    REQUIRE(message.SerializeToString(&payload));
    REQUIRE(send_request(fd, method, payload));
  };
  // Read one unary reply: exactly one message frame followed by an end frame.
  const auto read_unary = [fd](auto& response) {
    auto message = read_frame(fd);
    REQUIRE(message.has_value());
    if (message->kind_ == frame_error) {
      ::centurion::v1::ErrorDetail detail;
      REQUIRE(detail.ParseFromString(message->payload_));
      INFO(detail.message());
      FAIL("unexpected error frame");
    }
    REQUIRE(message->kind_ == frame_message);
    REQUIRE(response.ParseFromString(message->payload_));
    auto end = read_frame(fd);
    REQUIRE(end.has_value());
    REQUIRE(end->kind_ == frame_end);
  };

  // Console + run lineage owned by the loopback principal.
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000006010");
  create.set_title("artifact console");
  send_message(method_create_console, create);
  ::centurion::v1::CreateConsoleSessionResponse created;
  read_unary(created);
  const auto console_id = created.session().id();

  ::centurion::v1::SubmitConsoleInputRequest submit;
  submit.set_request_id("01990000-0000-7000-8000-000000006011");
  submit.set_console_session_id(console_id);
  submit.set_input(std::format("/workflow run {}", definition_id));
  send_message(method_submit_console, submit);
  ::centurion::v1::SubmitConsoleInputResponse submitted;
  read_unary(submitted);
  REQUIRE(submitted.result().input_entry().run_links_size() == 1);
  const auto run_id = submitted.result().input_entry().run_links(0).run_id();

  // Health advertises the artifact-transfer capabilities so the dispatch gate
  // authorizes artifact calls when the confined roots are ready (task 5287).
  ::centurion::v1::CheckRequest check;
  send_message(method_check_health, check);
  ::centurion::v1::CheckResponse health;
  read_unary(health);
  REQUIRE(health.capabilities().contains("centurion.artifacts.metadata"));
  REQUIRE(health.capabilities().contains("centurion.artifacts.download"));
  REQUIRE(health.capabilities().contains("centurion.artifacts.upload"));
  CHECK(health.capabilities().at("centurion.artifacts.upload") == 1U);

  // BeginArtifactUpload.
  ::centurion::v1::BeginArtifactUploadRequest begin;
  begin.set_request_id("01990000-0000-7000-8000-000000006012");
  begin.set_console_session_id(console_id);
  begin.set_run_id(run_id);
  begin.set_kind(::centurion::v1::ARTIFACT_KIND_BINARY);
  begin.set_media_type("application/octet-stream");
  begin.set_size_bytes(content.size());
  begin.mutable_digest()->set_algorithm(::centurion::v1::ARTIFACT_DIGEST_ALGORITHM_SHA256);
  begin.mutable_digest()->set_value(digest_bytes(content));
  send_message(method_begin_artifact_upload, begin);
  ::centurion::v1::BeginArtifactUploadResponse begun;
  read_unary(begun);
  const auto upload_id  = begun.upload().id();
  const auto generation = begun.upload().generation();
  CHECK(begun.upload().status() == ::centurion::v1::ARTIFACT_UPLOAD_STATUS_STAGING);
  CHECK(begun.upload().chunk_size_bytes() == chunk_size);

  // UploadArtifact: the client streams the body as a sequence of exact-offset
  // chunk frames on one connection (unary per chunk — the loopback framing does
  // not carry a client stream; each frame is an independent call whose durable
  // committed offset provides exactly-once, ADR-0032). Every non-final chunk is
  // exactly the fixed chunk size.
  for (std::uint64_t offset = 0; offset < content.size();) {
    const auto                             length = std::min<std::uint64_t>(chunk_size, content.size() - offset);
    ::centurion::v1::UploadArtifactRequest upload;
    upload.set_request_id("01990000-0000-7000-8000-000000006012");
    upload.set_console_session_id(console_id);
    upload.set_upload_id(upload_id);
    upload.set_generation(generation);
    upload.set_offset(offset);
    upload.set_data(content.substr(offset, length));
    send_message(method_upload_artifact, upload);
    ::centurion::v1::UploadArtifactResponse uploaded;
    read_unary(uploaded);
    CHECK(uploaded.upload().committed_offset() == offset + length);
    offset += length;
  }

  // GetArtifactUpload reports the fully-staged durable offset before commit.
  ::centurion::v1::GetArtifactUploadRequest get_upload;
  get_upload.set_console_session_id(console_id);
  get_upload.set_upload_id(upload_id);
  send_message(method_get_artifact_upload, get_upload);
  ::centurion::v1::GetArtifactUploadResponse got_upload;
  read_unary(got_upload);
  CHECK(got_upload.upload().committed_offset() == content.size());

  // CommitArtifactUpload publishes the immutable artifact.
  ::centurion::v1::CommitArtifactUploadRequest commit;
  commit.set_request_id("01990000-0000-7000-8000-000000006013");
  commit.set_console_session_id(console_id);
  commit.set_upload_id(upload_id);
  commit.set_generation(generation);
  send_message(method_commit_artifact_upload, commit);
  ::centurion::v1::CommitArtifactUploadResponse committed;
  read_unary(committed);
  CHECK_FALSE(committed.achieved_state());
  const auto artifact_id = committed.artifact().id();
  CHECK(committed.artifact().size_bytes() == content.size());
  CHECK(committed.artifact().digest().value() == digest_bytes(content));

  // GetArtifact metadata read.
  ::centurion::v1::GetArtifactRequest get_artifact;
  get_artifact.set_console_session_id(console_id);
  get_artifact.set_artifact_id(artifact_id);
  send_message(method_get_artifact, get_artifact);
  ::centurion::v1::GetArtifactResponse got_artifact;
  read_unary(got_artifact);
  CHECK(got_artifact.artifact().id() == artifact_id);
  CHECK(got_artifact.artifact().size_bytes() == content.size());

  // ListArtifacts includes the published artifact.
  ::centurion::v1::ListArtifactsRequest list;
  list.set_console_session_id(console_id);
  list.mutable_page()->set_page_size(10);
  list.set_run_id(run_id);
  send_message(method_list_artifacts, list);
  ::centurion::v1::ListArtifactsResponse listed;
  read_unary(listed);
  REQUIRE(listed.artifacts_size() >= 1);
  CHECK(std::ranges::any_of(listed.artifacts(), [&](const auto& artifact) { return artifact.id() == artifact_id; }));

  // Force the second download frame to be refused after the first fixed chunk.
  // The listener must return resource_exhausted with a typed byte-offset cursor,
  // never a clean truncated end.
  auto bounded = centurion::service::tcp_listener::create(centurion::service::tcp_listener::config{
      .database_path_                  = harness.workspace.database_path(),
      .port_                           = 0,
      .notifier_                       = &harness.notifier,
      .poll_interval_                  = std::chrono::milliseconds(50),
      .max_stream_output_frames_       = 32,
      .stream_output_refuse_nth_frame_ = 2,
      .expected_token_                 = std::string(valid_token),
      .io_executor_                    = &harness.io_executor,
      .blocking_executor_              = &harness.blocking_executor,
      .writer_executor_                = &harness.writer_executor,
      .console_engine_                 = harness.console_engine.get(),
  });
  REQUIRE(bounded.has_value());

  ::centurion::v1::DownloadArtifactRequest download;
  download.set_console_session_id(console_id);
  download.set_artifact_id(artifact_id);
  download.set_offset(0);
  std::string encoded_download;
  REQUIRE(download.SerializeToString(&encoded_download));
  const int bounded_fd = connect_loopback((*bounded)->port());
  REQUIRE(send_request(bounded_fd, method_download_artifact, encoded_download));

  auto first_frame = read_frame(bounded_fd);
  REQUIRE(first_frame.has_value());
  REQUIRE(first_frame->kind_ == frame_message);
  ::centurion::v1::DownloadArtifactResponse first_chunk;
  REQUIRE(first_chunk.ParseFromString(first_frame->payload_));
  REQUIRE(first_chunk.has_chunk());
  CHECK(first_chunk.chunk().offset() == 0U);
  REQUIRE(first_chunk.chunk().data().size() == chunk_size);

  auto refused = read_frame(bounded_fd);
  REQUIRE(refused.has_value());
  REQUIRE(refused->kind_ == frame_error);
  ::centurion::v1::ErrorDetail refusal;
  REQUIRE(refusal.ParseFromString(refused->payload_));
  CHECK(refusal.code() == ::centurion::v1::ERROR_CODE_RESOURCE_EXHAUSTED);
  REQUIRE(refusal.details_size() == 1);
  ::centurion::v1::StreamCursorDetail resume;
  REQUIRE(refusal.details(0).UnpackTo(&resume));
  CHECK(resume.stream() == "centurion.v1.ArtifactService.DownloadArtifact");
  CHECK(resume.last_safe_sequence() == 0U);
  CHECK(resume.last_safe_offset() == chunk_size);
  ::close(bounded_fd);

  // Resume from the typed last-safe offset through the normal listener. The
  // trailing bytes and terminal digest join the accepted prefix without a gap
  // or duplicate.
  download.set_offset(resume.last_safe_offset());
  send_message(method_download_artifact, download);
  std::string reassembled  = first_chunk.chunk().data();
  bool        saw_complete = false;
  while (true) {
    auto frame = read_frame(fd);
    REQUIRE(frame.has_value());
    if (frame->kind_ == frame_end)
      break;
    REQUIRE(frame->kind_ == frame_message);
    ::centurion::v1::DownloadArtifactResponse response;
    REQUIRE(response.ParseFromString(frame->payload_));
    if (response.has_chunk()) {
      CHECK(response.chunk().offset() == reassembled.size());
      reassembled += response.chunk().data();
    } else if (response.has_complete()) {
      CHECK(response.complete().total_size_bytes() == content.size());
      CHECK(response.complete().digest().value() == digest_bytes(content));
      saw_complete = true;
    }
  }
  CHECK(saw_complete);
  CHECK(reassembled == content);

  ::close(fd);
}

// ---------------------------------------------------------------------------
// Host-lifecycle drain leases on the loopback transport (ADR-0050, ADR-0051,
// decision 1096, task 6742). The seventeen durable mutations this transport
// serves include PauseRun (14), ResumeRun (15) and AnswerInteraction (18),
// which no other transport serves at all.
// ---------------------------------------------------------------------------

TEST_CASE("every mutating loopback method takes a quiescence lease and is refused durably silently while draining",
          "[service][tcp][listener][drain][SCN-2929][SCN-2930][SCN-2931]") {
  drain_gate gate;
  fixture    harness("drain-every-mutation", std::nullopt, false, &gate);

  const auto mutating = mutating_loopback_methods();
  // The count is stated so a mutation added to (or removed from) the loopback
  // surface has to be looked at deliberately, and the three methods this
  // transport alone serves are named because they are the reason the task exists.
  CHECK(mutating.size() == 17);
  const auto serves = [&mutating](std::uint8_t method) {
    return std::find(mutating.begin(), mutating.end(), method) != mutating.end();
  };
  CHECK(serves(14)); // PauseRun
  CHECK(serves(15)); // ResumeRun
  CHECK(serves(18)); // AnswerInteraction

  // --- Accepting: every mutating arm takes exactly one quiescence lease. ---
  //
  // The payload is deliberately empty. A mutating call with no payload is
  // refused *somewhere* on every arm, so the outcome carries no information --
  // but the lease count does, and it is taken before the frame is parsed, so an
  // empty payload still proves the gate was consulted on that arm. If the lease
  // were taken further in, past the parse or inside a per-method branch, these
  // counts would not move.
  for (const auto method : mutating) {
    INFO("accepting method byte " << static_cast<int>(method));
    const auto before = gate.quiescence_granted();
    const int  fd     = connect_loopback(harness.port());
    REQUIRE(send_request(fd, method, std::string{}));
    REQUIRE(read_frame(fd).has_value());
    ::close(fd);
    CHECK(gate.quiescence_granted() == before + 1);
  }
  CHECK(gate.quiescence_refused() == 0);

  // A non-mutating arm takes no quiescence lease: the gate covers durable writes,
  // and gating reads would refuse work a draining host can still serve.
  {
    const auto before = gate.quiescence_granted();
    const int  fd     = connect_loopback(harness.port());
    REQUIRE(send_request(fd, method_check_health, std::string{}));
    REQUIRE(read_frame(fd).has_value());
    ::close(fd);
    CHECK(gate.quiescence_granted() == before);
  }

  // --- Draining: every mutating arm refuses, retryably, and writes nothing. ---
  const auto before_drain = durable_row_counts(harness.workspace.database_path());
  gate.drain();
  for (const auto method : mutating) {
    INFO("draining method byte " << static_cast<int>(method));
    const int fd = connect_loopback(harness.port());
    REQUIRE(send_request(fd, method, std::string{}));
    const auto detail = read_error_detail(fd);
    ::close(fd);
    // `unavailable`, not `invalid_argument`: the refusal precedes the parse. An
    // implementation that gated after parsing would answer the empty payload with
    // a classification of its own and fail here.
    CHECK(detail.code() == ::centurion::v1::ERROR_CODE_UNAVAILABLE);
    CHECK(detail.retryable());
  }
  CHECK(gate.quiescence_refused() == static_cast<int>(mutating.size()));
  // Durable silence, asserted against every table in the schema rather than
  // inferred from the returned code.
  check_durable_silence(before_drain, durable_row_counts(harness.workspace.database_path()));

  // Reads are still served while draining: a drain stops durable writes, not the
  // whole transport.
  {
    const int fd = connect_loopback(harness.port());
    REQUIRE(send_request(fd, method_check_health, std::string{}));
    auto frame = read_frame(fd);
    REQUIRE(frame.has_value());
    CHECK(frame->kind_ == frame_message);
    ::close(fd);
  }
}

TEST_CASE("run pause, resume and interaction answers are leased and durably silent on the only transport that serves them",
          "[service][tcp][listener][drain][interaction][SCN-2931]") {
  drain_gate                 gate;
  fixture                    harness("drain-run-control", std::nullopt, false, &gate);
  constexpr std::string_view run_id         = "01990000-0000-7000-8000-000000006210";
  constexpr std::string_view console_id     = "01990000-0000-7000-8000-000000006220";
  constexpr std::string_view interaction_id = "01990000-0000-7000-8000-000000006230";
  create_run(*harness.writer, run_id);
  commit_status_changed(*harness.writer, run_id, centurion::store::run_status::pending, centurion::store::run_status::runnable, 1,
                        "01990000-0000-7000-8000-000000006211");
  commit_status_changed(*harness.writer, run_id, centurion::store::run_status::runnable, centurion::store::run_status::running, 2,
                        "01990000-0000-7000-8000-000000006212");
  const auto principal = centurion::service::loopback_token_principal(valid_token);
  execute_sql(harness.workspace.database_path(), std::format(R"sql(
INSERT INTO console_sessions (id, owner_principal, status, created_at, updated_at)
VALUES ('{}', '{}', 'open', 1, 1);
INSERT INTO console_entries (id, console_session_id, sequence, kind, content_json, created_at)
VALUES ('01990000-0000-7000-8000-000000006221', '{}', 1, 'command_request', '{{}}', 1);
INSERT INTO console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
VALUES ('{}', '{}', '01990000-0000-7000-8000-000000006221', 'workflow_command', 1);
)sql",
                                                             console_id, principal, console_id, console_id, run_id));

  // Admitted while the run is cleanly running, before any control request moves its
  // sequence or generation: the admission fence is the store's, not this test's, and
  // the point of the case is the drain lease rather than the fence.
  centurion::store::interaction_repository interactions(*harness.writer_database);
  auto                                     admitted =
      interactions.admit({.value_ = {.id_                  = std::string(interaction_id),
                                     .run_id_              = std::string(run_id),
                                     .command_key_         = "approve",
                                     .activity_id_         = std::nullopt,
                                     .session_id_          = std::nullopt,
                                     .interaction_version_ = 1,
                                     .type_                = centurion::store::interaction_type::approval,
                                     .status_              = centurion::store::interaction_status::pending,
                                     .prompt_              = "Proceed?",
                                     .options_json_        = std::nullopt,
                                     .spec_json_           = R"json({"prompt":"Proceed?","type":"approval","version":1})json",
                                     .spec_sha256_         = "2bfad897a33d14f581146a66b1da6dd4a187255a5b95e2a19bd5a606b258b21d",
                                     .response_json_       = std::nullopt,
                                     .response_sha256_     = std::nullopt,
                                     .requested_event_sequence_ = 4,
                                     .terminal_event_sequence_  = std::nullopt,
                                     .requested_at_             = fixed_time() + std::chrono::milliseconds(4),
                                     .resolved_at_              = std::nullopt,
                                     .expires_at_               = std::nullopt},
                          .expected_event_sequence_     = 3,
                          .expected_control_generation_ = 0,
                          .event_id_                    = "01990000-0000-7000-8000-000000006231",
                          .correlation_id_              = std::string(run_id)});
  INFO((admitted.has_value() ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());

  const int  fd           = connect_loopback(harness.port());
  const auto send_message = [fd](std::uint8_t method, const auto& message) {
    std::string payload;
    REQUIRE(message.SerializeToString(&payload));
    REQUIRE(send_request(fd, method, payload));
  };

  // The lease must strictly enclose the durable write, not merely be sampled
  // before it. `control_signal_` fires inside the writer job, after the control
  // transaction commits, so an outstanding lease observed there is the enclosure
  // itself. A probe-and-drop implementation reads zero here.
  std::atomic<int> outstanding_at_commit{-1};
  harness.control_observer = [&gate, &outstanding_at_commit](std::string_view, bool, bool) {
    outstanding_at_commit.store(gate.outstanding(), std::memory_order_release);
  };

  ::centurion::v1::PauseRunRequest pause;
  pause.set_request_id("01990000-0000-7000-8000-000000006241");
  pause.set_console_session_id(console_id);
  pause.set_run_id(std::string(run_id));
  pause.set_expected_event_sequence(run_event_sequence(harness.workspace.database_path(), run_id));
  send_message(14, pause);
  auto paused_frame = read_frame(fd);
  REQUIRE(paused_frame.has_value());
  if (paused_frame->kind_ == frame_error) {
    ::centurion::v1::ErrorDetail detail;
    REQUIRE(detail.ParseFromString(paused_frame->payload_));
    FAIL("pause refused: " << detail.message());
  }
  REQUIRE(paused_frame->kind_ == frame_message);
  REQUIRE(read_frame(fd)->kind_ == frame_end);
  CHECK(outstanding_at_commit.load(std::memory_order_acquire) >= 1);
  // Run control is a write against *existing* state, so it takes a quiescence
  // lease and no admission lease: it is not a new submission to admit.
  CHECK(gate.quiescence_granted() == 1);
  CHECK(gate.admission_granted() == 0);

  // Resume releases a *safely* paused run, and the safe point is committed by the
  // workflow supervisor when the run reaches one -- machinery this listener test
  // does not run. The durable status the supervisor would have written is set
  // directly, so the resume under test is refused or admitted on the drain lease
  // rather than on a precondition this fixture could never satisfy.
  execute_sql(harness.workspace.database_path(),
              std::format("UPDATE workflow_runs SET status = 'paused' WHERE id = '{}';", run_id));

  ::centurion::v1::ResumeRunRequest resume;
  resume.set_request_id("01990000-0000-7000-8000-000000006242");
  resume.set_console_session_id(console_id);
  resume.set_run_id(std::string(run_id));
  resume.set_expected_event_sequence(run_event_sequence(harness.workspace.database_path(), run_id));
  send_message(15, resume);
  auto resumed_frame = read_frame(fd);
  REQUIRE(resumed_frame.has_value());
  if (resumed_frame->kind_ == frame_error) {
    ::centurion::v1::ErrorDetail detail;
    REQUIRE(detail.ParseFromString(resumed_frame->payload_));
    FAIL("resume refused: " << detail.message());
  }
  REQUIRE(resumed_frame->kind_ == frame_message);
  REQUIRE(read_frame(fd)->kind_ == frame_end);
  CHECK(gate.quiescence_granted() == 2);

  // --- Draining: each of the three is refused, and nothing durable moves. ---
  const auto before_drain = durable_row_counts(harness.workspace.database_path());
  gate.drain();

  const auto refuse = [&](std::uint8_t method, const auto& message) {
    INFO("draining method byte " << static_cast<int>(method));
    std::string payload;
    REQUIRE(message.SerializeToString(&payload));
    const int refused_fd = connect_loopback(harness.port());
    REQUIRE(send_request(refused_fd, method, payload));
    const auto detail = read_error_detail(refused_fd);
    ::close(refused_fd);
    CHECK(detail.code() == ::centurion::v1::ERROR_CODE_UNAVAILABLE);
    CHECK(detail.retryable());
  };

  refuse(14, pause);
  refuse(15, resume);
  ::centurion::v1::AnswerInteractionRequest answer;
  answer.set_request_id("01990000-0000-7000-8000-000000006240");
  answer.set_console_session_id(console_id);
  answer.set_interaction_id(interaction_id);
  answer.set_answer("approve");
  answer.set_expected_run_sequence(4);
  refuse(18, answer);

  check_durable_silence(before_drain, durable_row_counts(harness.workspace.database_path()));
  // The refused answer left the interaction pending rather than half-resolved.
  const auto pending = interactions.get(interaction_id);
  REQUIRE(pending.has_value());
  REQUIRE(pending->has_value());
  CHECK((*pending)->status_ == centurion::store::interaction_status::pending);
  ::close(fd);
}

TEST_CASE("a new submission takes its admission lease at the durable boundary, not at the frame edge",
          "[service][tcp][listener][drain][SCN-2929][SCN-2930]") {
  // Both gates are declared before the fixture, so both outlive the listener that
  // holds probes closing over them. The reverse order is a stack-use-after-scope:
  // a listener shutdown drains queued writer jobs, and each job releases the lease
  // it carries as it is destroyed. `centuriond` satisfies the same ordering by
  // declaring its `host_lifecycle` ahead of its `runtime` (main.cpp).
  drain_gate                 gate;
  drain_gate                 fresh;
  fixture                    harness("drain-admission-position", std::nullopt, false, &gate);
  constexpr std::string_view first_request  = "01990000-0000-7000-8000-000000006301";
  constexpr std::string_view second_request = "01990000-0000-7000-8000-000000006302";

  // Accepting: the start commits, and takes both lease classes -- the quiescence
  // lease at the transport, enclosing the write, and the admission lease inside
  // `run_service`, under the transaction that moves the run's lifecycle state.
  // Reverting the probe forwarded into `run_service` leaves the admission count
  // at zero, which is what makes this an assertion rather than a restatement.
  const int fd = connect_loopback(harness.port());
  REQUIRE(send_request(fd, method_start_run, start_run_payload(first_request)));
  auto started = read_frame(fd);
  REQUIRE(started.has_value());
  REQUIRE(started->kind_ == frame_message);
  ::centurion::v1::StartRunResponse start_response;
  REQUIRE(start_response.ParseFromString(started->payload_));
  const auto committed_run = start_response.run().id();
  REQUIRE(read_frame(fd)->kind_ == frame_end);
  CHECK(gate.admission_granted() == 1);
  CHECK(gate.quiescence_granted() == 1);
  ::close(fd);

  // Closing admission alone -- the host stops accepting new submissions while
  // durable writes against existing state are still permitted -- must refuse the
  // start from inside `run_service`, with that position's own message, and write
  // nothing. A transport that had merely probed at the frame edge would admit it.
  const auto before = durable_row_counts(harness.workspace.database_path());
  gate.close_admission_only();
  {
    const int refused_fd = connect_loopback(harness.port());
    REQUIRE(send_request(refused_fd, method_start_run, start_run_payload(second_request)));
    const auto detail = read_error_detail(refused_fd);
    ::close(refused_fd);
    CHECK(detail.code() == ::centurion::v1::ERROR_CODE_UNAVAILABLE);
    CHECK(detail.retryable());
    CHECK(detail.message() == "host is draining and is not accepting new runs");
  }
  CHECK(gate.admission_refused() == 1);
  // Nothing durable but the dispatch boundary's redacted audit record moves. In
  // particular `rpc_requests` does not: ADR-0048 forbids a *durable* refusal, which
  // would commit a failure under an identity that may already have succeeded and
  // strand it permanently, and that is precisely the ledger row this refusal does
  // not write. The replay below is what that buys.
  const auto after_refusal = durable_row_counts(harness.workspace.database_path());
  check_durable_silence(before, after_refusal, {{"rpc_audit_entries", 1}});
  CHECK(after_refusal.at("rpc_requests") == before.at("rpc_requests"));
  CHECK(after_refusal.at("workflow_runs") == before.at("workflow_runs"));
  CHECK(after_refusal.at("workflow_events") == before.at("workflow_events"));

  // The next host replays the identity that committed and admits the one that was
  // refused: the refusal left no ledger row to strand the second request under.
  harness.restart(&fresh);
  const int next_fd = connect_loopback(harness.port());
  REQUIRE(send_request(next_fd, method_start_run, start_run_payload(first_request)));
  auto replayed = read_frame(next_fd);
  REQUIRE(replayed.has_value());
  REQUIRE(replayed->kind_ == frame_message);
  ::centurion::v1::StartRunResponse replay_response;
  REQUIRE(replay_response.ParseFromString(replayed->payload_));
  CHECK(replay_response.run().id() == committed_run);
  REQUIRE(read_frame(next_fd)->kind_ == frame_end);

  REQUIRE(send_request(next_fd, method_start_run, start_run_payload(second_request)));
  auto retried = read_frame(next_fd);
  REQUIRE(retried.has_value());
  REQUIRE(retried->kind_ == frame_message);
  ::centurion::v1::StartRunResponse retry_response;
  REQUIRE(retry_response.ParseFromString(retried->payload_));
  CHECK(retry_response.run().id() != committed_run);
  REQUIRE(read_frame(next_fd)->kind_ == frame_end);
  ::close(next_fd);
}

TEST_CASE("a loopback composition that sets no probe admits and permits everything, exactly as before",
          "[service][tcp][listener][drain][SCN-2933]") {
  // The stock fixture composes no probe, which is what every embedded, test and
  // CLI caller relies on: nothing to drain, so nothing to gate.
  fixture harness("drain-unprobed");
  CHECK_FALSE(static_cast<bool>(harness.listener_configuration().admission_));
  CHECK_FALSE(static_cast<bool>(harness.listener_configuration().quiescence_));

  const int                                    fd = connect_loopback(harness.port());
  ::centurion::v1::CreateConsoleSessionRequest create;
  create.set_request_id("01990000-0000-7000-8000-000000006401");
  create.set_title("unprobed console");
  std::string payload;
  REQUIRE(create.SerializeToString(&payload));
  REQUIRE(send_request(fd, method_create_console, payload));
  auto frame = read_frame(fd);
  REQUIRE(frame.has_value());
  CHECK(frame->kind_ == frame_message);
  REQUIRE(read_frame(fd)->kind_ == frame_end);
  ::close(fd);
}

TEST_CASE("a half-wired probe pair is refused at listener construction", "[service][tcp][listener][drain][SCN-2933]") {
  // An empty probe legitimately means "no host lifecycle", so it cannot also be
  // allowed to mean "the other probe was forgotten": the two are indistinguishable
  // at runtime, and the difference between them is a drain that waits and one that
  // does not (decision 1096).
  drain_gate gate;
  fixture    harness("drain-half-wired");

  auto admission_only        = harness.listener_configuration();
  admission_only.admission_  = gate.admission();
  admission_only.quiescence_ = {};
  auto rejected_admission    = centurion::service::tcp_listener::create(std::move(admission_only));
  REQUIRE_FALSE(rejected_admission.has_value());
  CHECK(rejected_admission.error() == "loopback listener requires both host lifecycle probes or neither");

  auto quiescence_only        = harness.listener_configuration();
  quiescence_only.admission_  = {};
  quiescence_only.quiescence_ = gate.quiescence();
  auto rejected_quiescence    = centurion::service::tcp_listener::create(std::move(quiescence_only));
  REQUIRE_FALSE(rejected_quiescence.has_value());
  CHECK(rejected_quiescence.error() == "loopback listener requires both host lifecycle probes or neither");

  auto both        = harness.listener_configuration();
  both.admission_  = gate.admission();
  both.quiescence_ = gate.quiescence();
  auto accepted    = centurion::service::tcp_listener::create(std::move(both));
  INFO((accepted.has_value() ? std::string_view{} : accepted.error()));
  REQUIRE(accepted.has_value());
  (*accepted)->shutdown();

  // And neither probe stays legal, which is the shipped embedded composition.
  auto unprobed = centurion::service::tcp_listener::create(harness.listener_configuration());
  REQUIRE(unprobed.has_value());
  (*unprobed)->shutdown();
}
