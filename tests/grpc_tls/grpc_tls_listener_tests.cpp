/**
 * @file
 * @brief Verifies mutual-TLS listener identity, authorization, and service behavior.
 *
 * The scenarios cover certificate material, fingerprint principals, scopes, remote binding, canonical RPC parity,
 * streaming, resource bounds, rotation, and fail-closed startup or peer rejection.
 */

// Scenario 1968 — "Error path: TLS identity and authorization fail closed"
// (task 5293, ADR-0032 "Transport parity, identity, and secure configuration" +
// "gRPC completion and shutdown ownership").
//
// This harness proves the NEGATIVES the remote TLS/TCP listener owns, at the
// transport-free identity seam where the fail-closed decision actually lives
// (`tls_identity.hpp`) plus the listener's default-off admission gate and its
// redacted audit descriptor:
//
//   * default-off: with the remote policy disabled (or enabled-but-incomplete),
//     the listener performs NO TCP bind and admits nothing;
//   * enabled happy path: a known/mapped leaf fingerprint authenticates to its
//     exact principal and scopes;
//   * unmapped fingerprint: rejected, fail closed;
//   * negative identity: a leaf whose subject, issuer, CA fingerprint, prefix, or
//     case-folded fingerprint is mapped — but whose EXACT leaf fingerprint is not —
//     does NOT authenticate;
//   * absent / malformed certificate: fails closed;
//   * redaction: the audit/effective-config descriptor retains only version
//     digests — no certificate or key bytes.
//
// The identity layer treats a presented certificate as OPAQUE DER bytes: gRPC and
// the TLS layer already validated its X.509 structure, trust chain, hostname, and
// validity (an untrusted, expired, or absent client certificate is refused at the
// handshake, before RPC dispatch), and our layer only fingerprints the leaf DER
// and maps it. So DER byte stand-ins exercise the exact fingerprint→principal path
// faithfully. The committed test-only PKI below additionally drives the live TLS
// 1.3 listener and proves its configured mutual-authentication credential policy.

#include "centurion/v1/artifact.grpc.pb.h"
#include "centurion/v1/console.grpc.pb.h"
#include "centurion/v1/run.grpc.pb.h"
#include "console_engine.hpp"
#include "console_service.hpp"
#include "tls_identity.hpp"
#include "tls_listener.hpp"

#include <catch2/catch_test_macros.hpp>

import centurion.async;
import centurion.config;
import centurion.crypto;
import centurion.runtime.policy;
import centurion.store;

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <grpcpp/grpcpp.h>
#include <grpcpp/security/credentials.h>
#include <grpcpp/security/tls_certificate_provider.h>
#include <grpcpp/security/tls_credentials_options.h>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

namespace casync  = centurion::async;
namespace ccfg    = centurion::config;
namespace ccrypto = centurion::crypto;
namespace cdaemon = centurion::daemon;
namespace cstore  = centurion::store;
namespace gtls    = grpc::experimental;

constexpr std::string_view lineage_definition_id = "01992000-0000-7000-8000-000000000001";
constexpr std::string_view lineage_run_id        = "01992000-0000-7000-8000-000000000002";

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
  static unsigned counter = 0;
  return counter++;
}

// Wrap opaque DER bytes as a PEM certificate block, exactly as gRPC delivers a
// peer leaf via the x509_pem_cert auth-context property.
auto to_pem(std::string_view der) -> std::string {
  return std::format("-----BEGIN CERTIFICATE-----\n{}\n-----END CERTIFICATE-----\n", ccrypto::base64_encode(der));
}

auto der_fingerprint(std::string_view der) -> std::string {
  return ccrypto::sha256_hex(der);
}

auto digest_bytes(std::string_view content) -> std::string {
  const auto  hex    = ccrypto::sha256_hex(content);
  const auto  nibble = [](char value) -> int { return value <= '9' ? value - '0' : value - 'a' + 10; };
  std::string raw(hex.size() / 2U, '\0');
  for (std::size_t index = 0; index < raw.size(); ++index)
    raw[index] = static_cast<char>((nibble(hex[index * 2U]) << 4) | nibble(hex[index * 2U + 1U]));
  return raw;
}

auto uppercased(std::string_view value) -> std::string {
  std::string result(value);
  std::ranges::transform(result, result.begin(), [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
  return result;
}

auto principal(std::string fingerprint, std::string name,
               std::vector<std::string> scopes = {"run.start", "run.observe", "artifact.read", "artifact.write",
                                                  "transcript.read", "session.read"}) -> ccfg::certificate_principal {
  return ccfg::certificate_principal{
      .fingerprint_ = std::move(fingerprint), .principal_ = std::move(name), .scopes_ = std::move(scopes)};
}

auto enabled_snapshot(std::vector<ccfg::certificate_principal> principals) -> ccfg::service_plane_snapshot {
  ccfg::service_plane_snapshot snapshot;
  snapshot.remote_.enabled_     = true;
  snapshot.remote_.bind_        = "127.0.0.1:0";
  snapshot.remote_.trust_roots_ = "/nonexistent/roots.pem"; // never read by the identity core
  snapshot.remote_.certificate_ = "/nonexistent/cert.pem";
  snapshot.remote_.private_key_ = "/nonexistent/key.pem";
  snapshot.remote_.principals_  = std::move(principals);
  return snapshot;
}

// An owner-only temp directory for the redaction test's real reference files.
struct temp_dir {
  std::filesystem::path dir;

  temp_dir() : dir(std::filesystem::path("/tmp") / std::format("cu-tls-{}-{}", ::getpid(), next_counter())) {
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
  }

  ~temp_dir() {
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
  }

  auto write(std::string_view name, std::string_view contents) const -> std::filesystem::path {
    const auto path = dir / name;
    std::ofstream(path, std::ios::binary) << contents;
    return path;
  }

  temp_dir(const temp_dir&)                    = delete;
  auto operator=(const temp_dir&) -> temp_dir& = delete;
};

auto fixture(std::string_view name) -> std::filesystem::path {
  return std::filesystem::path(CENTURION_TLS_TEST_PKI) / name;
}

auto read_fixture(std::string_view name) -> std::string {
  std::ifstream stream(fixture(name), std::ios::binary);
  REQUIRE(stream.good());
  return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

auto migrate(cstore::database& connection) -> void {
  auto migrations = cstore::migrator::load(CENTURION_MIGRATIONS);
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(connection);
  REQUIRE(applied.has_value());
}

auto seed_foreign_console_run(const std::filesystem::path& database_path) -> void {
  const auto [policy_snapshot, budget_snapshot] = configured_snapshots();
  auto database = cstore::database::open(cstore::options{.path_ = database_path, .create_ = false});
  REQUIRE(database.has_value());
  cstore::workflow_repository workflows(*database);
  const auto                  created_definition = workflows.insert_definition(cstore::workflow_definition{
      .id_                    = std::string(lineage_definition_id),
      .name_                  = "tls-lineage",
      .version_               = 1,
      .source_                = "return workflow.complete({ ok = true })\n",
      .source_sha256_         = std::string(64, 'a'),
      .lua_version_           = "5.5",
      .engine_version_        = "1",
      .capabilities_json_     = "{}",
      .default_policy_json_   = "{}",
      .origin_                = cstore::workflow_origin::builtin,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = cstore::timestamp(std::chrono::milliseconds(1'750'000'000'123)),
  });
  REQUIRE(created_definition.has_value());
  const auto created_run = workflows.create_run(cstore::new_workflow_run{
      .id_                    = std::string(lineage_run_id),
      .definition_id_         = std::string(lineage_definition_id),
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = "{}",
      .policy_snapshot_json_  = policy_snapshot,
      .budget_snapshot_json_  = budget_snapshot,
      .auto_resume_           = true,
      .event_id_              = "01992000-0000-7000-8000-000000000003",
      .correlation_id_        = std::string(lineage_run_id),
      .started_payload_json_  = "{}",
      .created_at_            = cstore::timestamp(std::chrono::milliseconds(1'750'000'000'123)),
  });
  REQUIRE(created_run.has_value());

  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(database_path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  constexpr std::string_view sql     = R"sql(
insert into console_sessions (id, owner_principal, status, created_at, updated_at)
values ('01992000-0000-7000-8000-000000000004', 'tls-run-owner', 'open', 1, 1);
insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at)
values ('01992000-0000-7000-8000-000000000005', '01992000-0000-7000-8000-000000000004', 1,
        'command_request', '{}', 1);
insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
values ('01992000-0000-7000-8000-000000000004', '01992000-0000-7000-8000-000000000002',
        '01992000-0000-7000-8000-000000000005', 'workflow_command', 1);
)sql";
  char*                      failure = nullptr;
  REQUIRE(sqlite3_exec(raw, sql.data(), nullptr, nullptr, &failure) == SQLITE_OK);
  sqlite3_free(failure);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
}

auto artifact_upload_count(const std::filesystem::path& database_path) -> std::int64_t {
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(database_path.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement = nullptr;
  REQUIRE(sqlite3_prepare_v2(raw, "select count(*) from artifact_uploads;", -1, &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto count = sqlite3_column_int64(statement, 0);
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
  return count;
}

auto workflow_run_count(const std::filesystem::path& database_path) -> std::int64_t {
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(database_path.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement = nullptr;
  REQUIRE(sqlite3_prepare_v2(raw, "select count(*) from workflow_runs;", -1, &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto count = sqlite3_column_int64(statement, 0);
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(raw) == SQLITE_OK);
  return count;
}

auto append_failed_catalog_revision(const std::filesystem::path& database_path, std::string snapshot_id, std::string request_id,
                                    cstore::catalog_revision_hook hook = {}) -> std::uint64_t {
  auto database = cstore::database::open(cstore::options{.path_ = database_path, .create_ = false});
  REQUIRE(database.has_value());
  cstore::model_registry_repository  models(*database, std::move(hook));
  const cstore::model_registry_entry registry_entry{
      .id_                       = "01992000-0000-7000-8000-000000000030",
      .provider_                 = "openai",
      .model_                    = "tls-live-watch-model",
      .registry_generation_      = "tls-live-watch-generation",
      .entry_version_            = "1",
      .endpoint_adapter_         = "openai-chat-completions-v1",
      .streaming_chat_           = true,
      .tool_calls_               = true,
      .structured_output_        = false,
      .streaming_review_         = cstore::model_capability_review::supported,
      .tool_calls_review_        = cstore::model_capability_review::supported,
      .structured_output_review_ = cstore::model_capability_review::not_reviewed,
      .context_limit_            = 128'000,
      .output_limit_             = 16'384,
      .priority_                 = 10,
      .status_                   = cstore::model_registry_status::active,
      .chat_support_status_      = cstore::model_chat_support::supported,
      .interaction_mode_         = cstore::model_interaction_mode::text_chat,
      .model_family_             = "tls-live-watch",
      .support_reason_           = "compatibility_contract_passed",
      .seed_digest_              = std::string(64, 'b'),
      .created_at_               = cstore::timestamp(std::chrono::milliseconds(1'750'000'000'299)),
      .retired_at_               = std::nullopt,
  };
  REQUIRE(models.reconcile(std::span{&registry_entry, 1}).has_value());
  REQUIRE(models
              .record_failed_refresh({.id_                = std::move(snapshot_id),
                                      .source_            = cstore::model_discovery_source::manual,
                                      .principal_         = "tls-run-owner",
                                      .request_id_        = std::move(request_id),
                                      .status_            = cstore::model_discovery_status::failed,
                                      .failure_class_     = "transport_failure",
                                      .catalog_digest_    = std::nullopt,
                                      .discovered_count_  = 0U,
                                      .qualified_count_   = 0U,
                                      .unqualified_count_ = 0U,
                                      .started_at_        = cstore::timestamp(std::chrono::milliseconds(1'750'000'000'300)),
                                      .completed_at_      = cstore::timestamp(std::chrono::milliseconds(1'750'000'000'301))})
              .has_value());
  auto sequence = models.latest_catalog_revision_sequence();
  REQUIRE(sequence.has_value());
  return *sequence;
}

auto tls_credentials(std::string_view certificate = {}, std::string_view private_key = {})
    -> std::shared_ptr<grpc::ChannelCredentials> {
  auto provider = std::make_shared<gtls::InMemoryCertificateProvider>();
  REQUIRE(provider->UpdateRoot(read_fixture("trusted-ca.pem")).ok());
  if (!certificate.empty()) {
    std::vector<gtls::IdentityKeyOrSignerCertPair> identity{
        {.private_key = read_fixture(private_key), .certificate_chain = read_fixture(certificate)}};
    REQUIRE(provider->UpdateIdentityKeyCertPair(std::move(identity)).ok());
  }
  gtls::TlsChannelCredentialsOptions options;
  options.set_root_certificate_provider(provider);
  if (!certificate.empty()) {
    options.set_identity_certificate_provider(provider);
  }
  options.set_min_tls_version(TLS1_3);
  options.set_max_tls_version(TLS1_3);
  return gtls::TlsCredentials(options);
}

/**
 * @brief The two host-lifecycle probes a composition supplies together (decision 1096).
 *
 * Passed as one value rather than two parameters because they are one composition choice: a test
 * that could pass only one of them would be modelling a state the listener refuses to construct.
 */
struct lifecycle_probes {
  centurion::service::admission_probe  admission_{};
  centurion::service::quiescence_probe quiescence_{};
};

struct live_tls_harness {
  temp_dir                                            runtime;
  std::filesystem::path                               database_path{runtime.dir / "state.db"};
  casync::io_executor                                 io;
  casync::blocking_executor                           blocking;
  casync::thread_executor                             writer;
  ccfg::service_plane_snapshot                        snapshot;
  std::string                                         policy_snapshot_;
  std::string                                         budget_snapshot_;
  std::unique_ptr<centurion::service::console_engine> consoles;
  std::unique_ptr<cdaemon::tls_listener>              listener;
  lifecycle_probes                                    probes_{};

  explicit live_tls_harness(std::string              mapped_principal = "tls-mapped-client",
                            std::vector<std::string> scopes = {"run.start", "run.observe", "artifact.read", "artifact.write",
                                                               "transcript.read", "session.read"},
                            casync::blocking_executor_config blocking_config = {}, std::size_t subscriber_items = 128U,
                            std::size_t subscriber_bytes = 8U * 1024U * 1024U, std::string policy_snapshot = {},
                            std::string budget_snapshot = {}, lifecycle_probes probes = {})
      : blocking(blocking_config), policy_snapshot_(std::move(policy_snapshot)), budget_snapshot_(std::move(budget_snapshot)),
        probes_(std::move(probes)) {
    auto database = cstore::database::open(cstore::options{.path_ = database_path, .create_ = true});
    REQUIRE(database.has_value());
    migrate(*database);
    seed_foreign_console_run(database_path);
    consoles                           = std::make_unique<centurion::service::console_engine>(database_path);
    snapshot.remote_.enabled_          = true;
    snapshot.remote_.bind_             = "127.0.0.1:0";
    snapshot.remote_.trust_roots_      = fixture("trusted-ca.pem");
    snapshot.remote_.certificate_      = fixture("server.pem");
    snapshot.remote_.private_key_      = fixture("server.key");
    snapshot.limits_.subscriber_items_ = subscriber_items;
    snapshot.limits_.subscriber_bytes_ = subscriber_bytes;
    const auto fingerprint             = cdaemon::leaf_der_fingerprint(read_fixture("mapped-client.pem"));
    REQUIRE_FALSE(fingerprint.empty());
    snapshot.remote_.principals_ = {principal(fingerprint, std::move(mapped_principal), std::move(scopes))};
    start_listener();
  }

  auto start_listener() -> void {
    auto created = cdaemon::tls_listener::create({
        .snapshot_          = &snapshot,
        .database_path_     = database_path,
        .policy_snapshot_   = policy_snapshot_,
        .budget_snapshot_   = budget_snapshot_,
        .io_executor_       = &io,
        .blocking_executor_ = &blocking,
        .writer_executor_   = &writer,
        .console_engine_    = consoles.get(),
        .admission_         = probes_.admission_,
        .quiescence_        = probes_.quiescence_,
    });
    INFO((created.has_value() ? std::string{} : created.error()));
    REQUIRE(created.has_value());
    listener = std::move(*created);
  }

  auto call(std::shared_ptr<grpc::ChannelCredentials> credentials, std::string_view authority = "localhost") -> grpc::Status {
    grpc::ChannelArguments arguments;
    arguments.SetSslTargetNameOverride(std::string(authority));
    auto channel =
        grpc::CreateCustomChannel(std::format("127.0.0.1:{}", listener->bound_port()), std::move(credentials), arguments);
    auto                stub = ::centurion::v1::RunService::NewStub(channel);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
    ::centurion::v1::GetRunRequest  request;
    ::centurion::v1::GetRunResponse response;
    return stub->GetRun(&context, request, &response);
  }
};

TEST_CASE("TLS StartRun persists the frozen configured admission snapshots", "[grpc][tls][configuration]") {
  auto [policy, budget] = configured_snapshots();
  live_tls_harness harness("tls-configured-client", {"run.start", "run.observe"}, {}, 128U, 8U * 1024U * 1024U, policy, budget);
  grpc::ChannelArguments arguments;
  arguments.SetSslTargetNameOverride("localhost");
  auto channel = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", harness.listener->bound_port()),
                                           tls_credentials("mapped-client.pem", "mapped-client.key"), arguments);
  auto stub    = ::centurion::v1::RunService::NewStub(channel);
  ::centurion::v1::StartRunRequest request;
  request.set_request_id("01992000-0000-7000-8000-000000000009");
  request.set_workflow_definition_id(std::string(lineage_definition_id));
  request.set_auto_resume(true);
  grpc::ClientContext               context;
  ::centurion::v1::StartRunResponse response;
  const auto                        status = stub->StartRun(&context, request, &response);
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

auto publish_artifact(::centurion::v1::ArtifactService::Stub& artifacts, std::string_view content) -> std::string {
  ::centurion::v1::BeginArtifactUploadRequest begin;
  begin.set_request_id("01992000-0000-7000-8000-000000000040");
  begin.set_console_session_id("01992000-0000-7000-8000-000000000004");
  begin.set_run_id(std::string(lineage_run_id));
  begin.set_kind(::centurion::v1::ARTIFACT_KIND_BINARY);
  begin.set_media_type("application/octet-stream");
  begin.set_size_bytes(content.size());
  begin.mutable_digest()->set_algorithm(::centurion::v1::ARTIFACT_DIGEST_ALGORITHM_SHA256);
  begin.mutable_digest()->set_value(digest_bytes(content));
  ::centurion::v1::BeginArtifactUploadResponse begun;
  grpc::ClientContext                          begin_context;
  const auto                                   begin_status = artifacts.BeginArtifactUpload(&begin_context, begin, &begun);
  INFO(begin_status.error_message());
  REQUIRE(begin_status.ok());

  grpc::ClientContext                     upload_context;
  ::centurion::v1::UploadArtifactResponse uploaded;
  auto                                    upload      = artifacts.UploadArtifact(&upload_context, &uploaded);
  constexpr std::size_t                   chunk_bytes = 256U * 1024U;
  for (std::size_t offset = 0; offset < content.size(); offset += chunk_bytes) {
    ::centurion::v1::UploadArtifactRequest chunk;
    chunk.set_request_id("01992000-0000-7000-8000-000000000041");
    chunk.set_console_session_id(begin.console_session_id());
    chunk.set_upload_id(begun.upload().id());
    chunk.set_generation(begun.upload().generation());
    chunk.set_offset(offset);
    chunk.set_data(content.substr(offset, std::min(chunk_bytes, content.size() - offset)));
    REQUIRE(upload->Write(chunk));
  }
  upload->WritesDone();
  const auto upload_status = upload->Finish();
  INFO(upload_status.error_message());
  REQUIRE(upload_status.ok());
  CHECK(uploaded.upload().committed_offset() == content.size());

  ::centurion::v1::CommitArtifactUploadRequest commit;
  commit.set_request_id("01992000-0000-7000-8000-000000000042");
  commit.set_console_session_id(begin.console_session_id());
  commit.set_upload_id(begun.upload().id());
  commit.set_generation(begun.upload().generation());
  ::centurion::v1::CommitArtifactUploadResponse committed;
  grpc::ClientContext                           commit_context;
  const auto commit_status = artifacts.CommitArtifactUpload(&commit_context, commit, &committed);
  INFO(commit_status.error_message());
  REQUIRE(commit_status.ok());
  return committed.artifact().id();
}

auto wait_for_audit_entry(const std::filesystem::path& database_path, std::string_view method, std::string_view status_code = {})
    -> std::optional<cstore::rpc_audit_entry> {
  using namespace std::chrono_literals;
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  do {
    auto database = cstore::database::open(cstore::options{.path_ = database_path, .create_ = false});
    if (database) {
      cstore::rpc_audit_repository audit(*database);
      auto                         entries = audit.entries();
      if (entries) {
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

auto audit_entry_count(const std::filesystem::path& database_path, std::string_view method) -> std::size_t {
  auto database = cstore::database::open(cstore::options{.path_ = database_path, .create_ = false});
  REQUIRE(database.has_value());
  cstore::rpc_audit_repository audit(*database);
  auto                         entries = audit.entries();
  REQUIRE(entries.has_value());
  return static_cast<std::size_t>(std::ranges::count(*entries, method, &cstore::rpc_audit_entry::method_));
}

auto scalar(const std::filesystem::path& database_path, std::string_view sql) -> std::int64_t {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(database_path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* statement{};
  REQUIRE(sqlite3_prepare_v2(connection, sql.data(), static_cast<int>(sql.size()), &statement, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(statement) == SQLITE_ROW);
  const auto result = sqlite3_column_int64(statement, 0);
  REQUIRE(sqlite3_finalize(statement) == SQLITE_OK);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return result;
}

// ---------------------------------------------------------------------------
// Host-lifecycle drain gate (ADR-0050 / ADR-0051, task 6743).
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
  std::atomic<bool>     _admitting{true};
  std::atomic<bool>     _permitting{true};
  std::atomic<int>      _admission_granted{0};
  std::atomic<int>      _admission_refused{0};
  std::atomic<int>      _quiescence_granted{0};
  std::atomic<int>      _quiescence_refused{0};
  std::atomic<int>      _outstanding{0};
  std::function<void()> _on_release{};

  /**
   * @brief One lease. `observed` leases notify `on_release`; admission leases deliberately do not.
   *
   * Only the quiescence lease is observed, because the enclosure measurement is about *that*
   * lease: the admission lease is released at the durable boundary and would mask a quiescence
   * lease dropped before the dispatch.
   */
  auto lease(bool observed) -> std::shared_ptr<void> {
    _outstanding.fetch_add(1, std::memory_order_acq_rel);
    // Non-owning alias: the deleter runs when the holder drops the lease, which is
    // exactly the observable a drain waits on.
    return {this, [observed](void* self) {
              auto* gate = static_cast<drain_gate*>(self);
              if (observed && gate->_on_release) {
                gate->_on_release();
              }
              gate->_outstanding.fetch_sub(1, std::memory_order_acq_rel);
            }};
  }

public:
  /**
   * @brief Observe each lease *release*, which is how "the lease enclosed the write" is measured.
   *
   * Called from whatever thread drops the lease, so the callback must not use Catch2 assertion
   * macros. A lease that enclosed the durable write sees the committed row from here; one released
   * before the dispatch would not.
   */
  auto on_release(std::function<void()> observer) -> void {
    _on_release = std::move(observer);
  }

  [[nodiscard]] auto admission() -> centurion::service::admission_probe {
    return [this]() -> centurion::service::admission_lease {
      if (!_admitting.load(std::memory_order_acquire)) {
        _admission_refused.fetch_add(1, std::memory_order_acq_rel);
        return nullptr;
      }
      _admission_granted.fetch_add(1, std::memory_order_acq_rel);
      return lease(false);
    };
  }

  [[nodiscard]] auto quiescence() -> centurion::service::quiescence_probe {
    return [this]() -> centurion::service::quiescence_lease {
      if (!_permitting.load(std::memory_order_acquire)) {
        _quiescence_refused.fetch_add(1, std::memory_order_acq_rel);
        return nullptr;
      }
      _quiescence_granted.fetch_add(1, std::memory_order_acq_rel);
      return lease(true);
    };
  }

  [[nodiscard]] auto probes() -> lifecycle_probes {
    return lifecycle_probes{.admission_ = admission(), .quiescence_ = quiescence()};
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

// A row count taken with no Catch2 macro, so it is safe to call from the thread that
// drops a lease. Returns -1 when the read fails rather than asserting off the main
// thread.
auto count_rows_unasserted(const std::filesystem::path& path, std::string_view table) -> std::int64_t {
  sqlite3* raw{};
  if (sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
    sqlite3_close(raw);
    return -1;
  }
  sqlite3_stmt* statement{};
  const auto    sql = std::format("select count(*) from \"{}\"", table);
  std::int64_t  rows{-1};
  if (sqlite3_prepare_v2(raw, sql.c_str(), -1, &statement, nullptr) == SQLITE_OK && sqlite3_step(statement) == SQLITE_ROW) {
    rows = sqlite3_column_int64(statement, 0);
  }
  sqlite3_finalize(statement);
  sqlite3_close(raw);
  return rows;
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
// outcome it classifies -- including a refusal. A transport-edge quiescence
// refusal precedes that boundary and so needs no allowance at all, which is the
// difference the admission-position case below turns into an assertion.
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

} // namespace

TEST_CASE("tls listener performs a live TLS 1.3 mutual-auth handshake and rejects invalid peers", "[grpc][tls][live]") {
  live_tls_harness harness;

  SECTION("a trusted mapped client reaches the authenticated listener") {
    const auto status = harness.call(tls_credentials("mapped-client.pem", "mapped-client.key"));
    INFO(status.error_message());
    CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
  }
  SECTION("an untrusted client root is rejected during mutual-TLS handshake") {
    const auto status = harness.call(tls_credentials("untrusted-client.pem", "untrusted-client.key"));
    INFO(status.error_message());
    CHECK_FALSE(status.ok());
    CHECK(status.error_code() == grpc::StatusCode::UNAVAILABLE);
  }
  SECTION("an expired client certificate is rejected during mutual-TLS handshake") {
    const auto status = harness.call(tls_credentials("expired-client.pem", "expired-client.key"));
    INFO(status.error_message());
    CHECK_FALSE(status.ok());
    CHECK(status.error_code() == grpc::StatusCode::UNAVAILABLE);
  }
  SECTION("a client without a certificate is rejected during mutual-TLS handshake") {
    const auto status = harness.call(tls_credentials());
    INFO(status.error_message());
    CHECK_FALSE(status.ok());
    CHECK(status.error_code() == grpc::StatusCode::UNAVAILABLE);
  }
  SECTION("a hostname mismatch rejects the server certificate") {
    const auto status = harness.call(tls_credentials("mapped-client.pem", "mapped-client.key"), "not-localhost.invalid");
    INFO(status.error_message());
    CHECK_FALSE(status.ok());
    CHECK(status.error_code() == grpc::StatusCode::UNAVAILABLE);
  }
}

TEST_CASE("tls adapter normalizes malformed authorization deadline replay and reconnect outcomes",
          "[grpc][tls][parity][negative][reconnect][replay]") {
  using namespace std::chrono_literals;
  live_tls_harness       harness("tls-run-owner", {"run.start", "run.observe"});
  grpc::ChannelArguments arguments;
  arguments.SetSslTargetNameOverride("localhost");
  const auto make_stub = [&] {
    auto channel = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", harness.listener->bound_port()),
                                             tls_credentials("mapped-client.pem", "mapped-client.key"), arguments);
    return std::pair{channel, ::centurion::v1::RunService::NewStub(channel)};
  };
  auto [channel, runs]   = make_stub();
  const auto runs_before = workflow_run_count(harness.database_path);

  SECTION("malformed authenticated mutation") {
    ::centurion::v1::StartRunRequest  request;
    ::centurion::v1::StartRunResponse response;
    grpc::ClientContext               context;
    const auto                        status = runs->StartRun(&context, request, &response);
    CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);
    CHECK(response.run().id().empty());
    CHECK(workflow_run_count(harness.database_path) == runs_before);
  }

  SECTION("authorization fails before malformed parsing") {
    live_tls_harness       denied_harness("tls-run-owner", {"run.observe"});
    grpc::ChannelArguments denied_arguments;
    denied_arguments.SetSslTargetNameOverride("localhost");
    auto denied_channel = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", denied_harness.listener->bound_port()),
                                                    tls_credentials("mapped-client.pem", "mapped-client.key"), denied_arguments);
    auto denied_runs    = ::centurion::v1::RunService::NewStub(denied_channel);
    ::centurion::v1::StartRunRequest  request;
    ::centurion::v1::StartRunResponse response;
    grpc::ClientContext               context;
    const auto                        status = denied_runs->StartRun(&context, request, &response);
    CHECK(status.error_code() == grpc::StatusCode::PERMISSION_DENIED);
    CHECK(workflow_run_count(denied_harness.database_path) == 1);
  }

  SECTION("expired deadline") {
    ::centurion::v1::GetRunRequest request;
    request.set_run_id(std::string(lineage_run_id));
    ::centurion::v1::GetRunResponse response;
    grpc::ClientContext             context;
    context.set_deadline(std::chrono::system_clock::now() - 1s);
    CHECK(runs->GetRun(&context, request, &response).error_code() == grpc::StatusCode::DEADLINE_EXCEEDED);
  }

  SECTION("mutation replay survives listener reconnect") {
    ::centurion::v1::StartRunRequest request;
    request.set_request_id("01992000-0000-7000-8000-000000000090");
    request.set_workflow_definition_id(std::string(lineage_definition_id));
    request.set_auto_resume(true);
    ::centurion::v1::StartRunResponse first;
    grpc::ClientContext               first_context;
    REQUIRE(runs->StartRun(&first_context, request, &first).ok());

    runs.reset();
    channel.reset();
    harness.listener.reset();
    harness.start_listener();
    auto reconnected = make_stub();
    channel          = std::move(reconnected.first);
    runs             = std::move(reconnected.second);
    ::centurion::v1::StartRunResponse replay;
    grpc::ClientContext               replay_context;
    REQUIRE(runs->StartRun(&replay_context, request, &replay).ok());
    CHECK(replay.run().id() == first.run().id());
    CHECK(replay.run().last_event_sequence() == first.run().last_event_sequence());
    CHECK(workflow_run_count(harness.database_path) == runs_before + 1);
  }

  SECTION("missing client identity fails before mutation") {
    const auto status = harness.call(tls_credentials());
    CHECK(status.error_code() == grpc::StatusCode::UNAVAILABLE);
    CHECK(workflow_run_count(harness.database_path) == runs_before);
  }
}

TEST_CASE("tls listener streams authenticated artifact bytes and run/console/model replays", "[grpc][tls][live][streaming]") {
  // The seeded console and its linked run belong to this certificate principal,
  // so all three service surfaces exercise the same TLS identity authority.
  live_tls_harness       harness("tls-run-owner");
  grpc::ChannelArguments arguments;
  arguments.SetSslTargetNameOverride("localhost");
  auto channel   = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", harness.listener->bound_port()),
                                             tls_credentials("mapped-client.pem", "mapped-client.key"), arguments);
  auto artifacts = ::centurion::v1::ArtifactService::NewStub(channel);
  auto consoles  = ::centurion::v1::ConsoleService::NewStub(channel);
  auto runs      = ::centurion::v1::RunService::NewStub(channel);

  const std::string                           content = "authenticated TLS artifact body";
  ::centurion::v1::BeginArtifactUploadRequest begin;
  begin.set_request_id("01992000-0000-7000-8000-000000000010");
  begin.set_console_session_id("01992000-0000-7000-8000-000000000004");
  begin.set_run_id(std::string(lineage_run_id));
  begin.set_kind(::centurion::v1::ARTIFACT_KIND_BINARY);
  begin.set_media_type("application/octet-stream");
  begin.set_size_bytes(content.size());
  begin.mutable_digest()->set_algorithm(::centurion::v1::ARTIFACT_DIGEST_ALGORITHM_SHA256);
  begin.mutable_digest()->set_value(digest_bytes(content));
  ::centurion::v1::BeginArtifactUploadResponse begun;
  grpc::ClientContext                          begin_context;
  const auto                                   begin_status = artifacts->BeginArtifactUpload(&begin_context, begin, &begun);
  INFO(begin_status.error_message());
  REQUIRE(begin_status.ok());

  grpc::ClientContext                     upload_context;
  ::centurion::v1::UploadArtifactResponse uploaded;
  auto                                    upload = artifacts->UploadArtifact(&upload_context, &uploaded);
  ::centurion::v1::UploadArtifactRequest  chunk;
  chunk.set_request_id("01992000-0000-7000-8000-000000000011");
  chunk.set_console_session_id(begin.console_session_id());
  chunk.set_upload_id(begun.upload().id());
  chunk.set_generation(begun.upload().generation());
  chunk.set_data(content);
  REQUIRE(upload->Write(chunk));
  upload->WritesDone();
  const auto upload_status = upload->Finish();
  INFO(upload_status.error_message());
  REQUIRE(upload_status.ok());
  CHECK(uploaded.upload().committed_offset() == content.size());

  ::centurion::v1::GetArtifactUploadRequest upload_status_request;
  upload_status_request.set_console_session_id(begin.console_session_id());
  upload_status_request.set_upload_id(begun.upload().id());
  ::centurion::v1::GetArtifactUploadResponse upload_status_response;
  grpc::ClientContext                        upload_status_context;
  const auto                                 upload_probe_status =
      artifacts->GetArtifactUpload(&upload_status_context, upload_status_request, &upload_status_response);
  INFO(upload_probe_status.error_message());
  REQUIRE(upload_probe_status.ok());
  CHECK(upload_status_response.upload().committed_offset() == content.size());

  ::centurion::v1::CommitArtifactUploadRequest commit;
  commit.set_request_id("01992000-0000-7000-8000-000000000012");
  commit.set_console_session_id(begin.console_session_id());
  commit.set_upload_id(begun.upload().id());
  commit.set_generation(begun.upload().generation());
  ::centurion::v1::CommitArtifactUploadResponse committed;
  grpc::ClientContext                           commit_context;
  const auto commit_status = artifacts->CommitArtifactUpload(&commit_context, commit, &committed);
  INFO(commit_status.error_message());
  REQUIRE(commit_status.ok());

  ::centurion::v1::DownloadArtifactRequest download;
  download.set_console_session_id(begin.console_session_id());
  download.set_artifact_id(committed.artifact().id());
  grpc::ClientContext                       download_context;
  auto                                      download_reader = artifacts->DownloadArtifact(&download_context, download);
  std::string                               received;
  ::centurion::v1::DownloadArtifactResponse download_frame;
  while (download_reader->Read(&download_frame))
    if (download_frame.has_chunk())
      received += download_frame.chunk().data();
  const auto download_status = download_reader->Finish();
  INFO(download_status.error_message());
  REQUIRE(download_status.ok());
  CHECK(received == content);

  ::centurion::v1::GetArtifactRequest get_artifact;
  get_artifact.set_console_session_id(begin.console_session_id());
  get_artifact.set_artifact_id(committed.artifact().id());
  ::centurion::v1::GetArtifactResponse get_artifact_response;
  grpc::ClientContext                  get_artifact_context;
  const auto get_artifact_status = artifacts->GetArtifact(&get_artifact_context, get_artifact, &get_artifact_response);
  INFO(get_artifact_status.error_message());
  REQUIRE(get_artifact_status.ok());
  CHECK(get_artifact_response.artifact().id() == committed.artifact().id());

  ::centurion::v1::ListArtifactsRequest list_artifacts;
  list_artifacts.set_console_session_id(begin.console_session_id());
  list_artifacts.mutable_page()->set_page_size(10);
  ::centurion::v1::ListArtifactsResponse list_artifacts_response;
  grpc::ClientContext                    list_artifacts_context;
  const auto list_artifacts_status = artifacts->ListArtifacts(&list_artifacts_context, list_artifacts, &list_artifacts_response);
  INFO(list_artifacts_status.error_message());
  REQUIRE(list_artifacts_status.ok());
  REQUIRE(list_artifacts_response.artifacts_size() == 1);
  CHECK(list_artifacts_response.artifacts(0).id() == committed.artifact().id());

  auto abort_begin = begin;
  abort_begin.set_request_id("01992000-0000-7000-8000-000000000015");
  ::centurion::v1::BeginArtifactUploadResponse abort_begun;
  grpc::ClientContext                          abort_begin_context;
  const auto abort_begin_status = artifacts->BeginArtifactUpload(&abort_begin_context, abort_begin, &abort_begun);
  INFO(abort_begin_status.error_message());
  REQUIRE(abort_begin_status.ok());
  ::centurion::v1::AbortArtifactUploadRequest abort;
  abort.set_request_id("01992000-0000-7000-8000-000000000016");
  abort.set_console_session_id(begin.console_session_id());
  abort.set_upload_id(abort_begun.upload().id());
  abort.set_generation(abort_begun.upload().generation());
  ::centurion::v1::AbortArtifactUploadResponse aborted;
  grpc::ClientContext                          abort_context;
  const auto                                   abort_status = artifacts->AbortArtifactUpload(&abort_context, abort, &aborted);
  INFO(abort_status.error_message());
  REQUIRE(abort_status.ok());
  CHECK(aborted.upload().status() == ::centurion::v1::ARTIFACT_UPLOAD_STATUS_ABORTED);

  ::centurion::v1::WatchRunRequest watch_run;
  watch_run.set_run_id(std::string(lineage_run_id));
  watch_run.set_replay_only(true);
  grpc::ClientContext                            run_context;
  auto                                           run_reader = runs->WatchRun(&run_context, watch_run);
  std::vector<::centurion::v1::WatchRunResponse> run_events;
  ::centurion::v1::WatchRunResponse              run_event;
  while (run_reader->Read(&run_event))
    run_events.push_back(run_event);
  const auto run_status = run_reader->Finish();
  INFO(run_status.error_message());
  REQUIRE(run_status.ok());
  REQUIRE_FALSE(run_events.empty());
  CHECK(run_events.front().event().sequence() == 1U);
  CHECK(run_events.front().event().has_started());
  std::uint64_t previous_run_sequence = 0;
  for (const auto& streamed : run_events) {
    CHECK(streamed.event().run_id() == lineage_run_id);
    CHECK_FALSE(streamed.event().id().empty());
    CHECK(streamed.event().sequence() > previous_run_sequence);
    previous_run_sequence = streamed.event().sequence();
  }

  ::centurion::v1::WatchConsoleRequest watch_console;
  watch_console.set_console_session_id(begin.console_session_id());
  watch_console.set_replay_only(true);
  grpc::ClientContext                   console_context;
  auto                                  console_reader = consoles->WatchConsole(&console_context, watch_console);
  ::centurion::v1::WatchConsoleResponse console_event;
  REQUIRE(console_reader->Read(&console_event));
  CHECK(console_event.entry().sequence() == 1U);
  CHECK(console_reader->Finish().ok());

  {
    auto database = cstore::database::open(cstore::options{.path_ = harness.database_path, .create_ = false});
    REQUIRE(database.has_value());
    cstore::model_registry_repository  models(*database);
    const cstore::model_registry_entry registry_entry{
        .id_                       = "01992000-0000-7000-8000-000000000017",
        .provider_                 = "openai",
        .model_                    = "tls-watch-model",
        .registry_generation_      = "tls-watch-generation",
        .entry_version_            = "1",
        .endpoint_adapter_         = "openai-chat-completions-v1",
        .streaming_chat_           = true,
        .tool_calls_               = true,
        .structured_output_        = false,
        .streaming_review_         = cstore::model_capability_review::supported,
        .tool_calls_review_        = cstore::model_capability_review::supported,
        .structured_output_review_ = cstore::model_capability_review::not_reviewed,
        .context_limit_            = 128'000,
        .output_limit_             = 16'384,
        .priority_                 = 10,
        .status_                   = cstore::model_registry_status::active,
        .chat_support_status_      = cstore::model_chat_support::supported,
        .interaction_mode_         = cstore::model_interaction_mode::text_chat,
        .model_family_             = "tls-watch",
        .support_reason_           = "compatibility_contract_passed",
        .seed_digest_              = std::string(64, 'a'),
        .created_at_               = cstore::timestamp(std::chrono::milliseconds(1'750'000'000'199)),
        .retired_at_               = std::nullopt,
    };
    REQUIRE(models.reconcile(std::span{&registry_entry, 1}).has_value());
    REQUIRE(models
                .record_failed_refresh({.id_                = "01992000-0000-7000-8000-000000000013",
                                        .source_            = cstore::model_discovery_source::manual,
                                        .principal_         = "tls-run-owner",
                                        .request_id_        = "01992000-0000-7000-8000-000000000014",
                                        .status_            = cstore::model_discovery_status::failed,
                                        .failure_class_     = "transport_failure",
                                        .catalog_digest_    = std::nullopt,
                                        .discovered_count_  = 0U,
                                        .qualified_count_   = 0U,
                                        .unqualified_count_ = 0U,
                                        .started_at_        = cstore::timestamp(std::chrono::milliseconds(1'750'000'000'200)),
                                        .completed_at_      = cstore::timestamp(std::chrono::milliseconds(1'750'000'000'201))})
                .has_value());
  }
  ::centurion::v1::WatchModelsRequest watch_models;
  watch_models.set_replay_only(true);
  grpc::ClientContext                                      models_context;
  auto                                                     models_reader = consoles->WatchModels(&models_context, watch_models);
  ::centurion::v1::WatchModelsResponse                     model_event;
  std::vector<::centurion::v1::ModelCatalogRevisionSource> model_sources;
  while (models_reader->Read(&model_event)) {
    CHECK(model_event.revision().sequence() >= 1U);
    model_sources.push_back(model_event.revision().source());
  }
  CHECK(models_reader->Finish().ok());
  REQUIRE_FALSE(model_sources.empty());
  CHECK(std::ranges::find(model_sources, ::centurion::v1::MODEL_CATALOG_REVISION_SOURCE_REFRESH_FAILED) != model_sources.end());

  auto audit_database = cstore::database::open(cstore::options{.path_ = harness.database_path, .create_ = false});
  REQUIRE(audit_database.has_value());
  cstore::rpc_audit_repository audit(*audit_database);
  auto                         entries = audit.entries();
  REQUIRE(entries.has_value());
  for (const auto method : {"WatchConsole", "WatchModels"}) {
    const auto entry = std::ranges::find(*entries, method, &cstore::rpc_audit_entry::method_);
    REQUIRE(entry != entries->end());
    CHECK(entry->transport_ == cstore::rpc_audit_transport::tls);
    CHECK(entry->authorization_ == cstore::rpc_audit_authorization::allowed);
    CHECK(entry->status_code_ == "ok");
    REQUIRE(entry->stream_termination_.has_value());
    CHECK(*entry->stream_termination_ == cstore::rpc_audit_stream_termination::completed);
  }
}

TEST_CASE("tls UploadArtifact records one call-scoped terminal audit", "[grpc][tls][live][streaming][artifact][upload][audit]") {
  using namespace std::chrono_literals;
  live_tls_harness       harness("tls-run-owner");
  grpc::ChannelArguments arguments;
  arguments.SetSslTargetNameOverride("localhost");
  auto channel   = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", harness.listener->bound_port()),
                                             tls_credentials("mapped-client.pem", "mapped-client.key"), arguments);
  auto artifacts = ::centurion::v1::ArtifactService::NewStub(channel);

  const auto begin_upload = [&](std::string_view request_id, std::string_view content) {
    ::centurion::v1::BeginArtifactUploadRequest begin;
    begin.set_request_id(request_id);
    begin.set_console_session_id("01992000-0000-7000-8000-000000000004");
    begin.set_run_id(std::string(lineage_run_id));
    begin.set_kind(::centurion::v1::ARTIFACT_KIND_BINARY);
    begin.set_media_type("application/octet-stream");
    begin.set_size_bytes(content.size());
    begin.mutable_digest()->set_algorithm(::centurion::v1::ARTIFACT_DIGEST_ALGORITHM_SHA256);
    begin.mutable_digest()->set_value(digest_bytes(content));
    ::centurion::v1::BeginArtifactUploadResponse begun;
    grpc::ClientContext                          context;
    const auto                                   status = artifacts->BeginArtifactUpload(&context, begin, &begun);
    INFO(status.error_message());
    REQUIRE(status.ok());
    return begun;
  };

  constexpr std::size_t chunk_bytes = 256U * 1024U;

  SECTION("a multi-chunk stream has one successful audit with one stable identity") {
    const std::string                       content = std::string(chunk_bytes, 'm') + "terminal";
    const auto                              begun   = begin_upload("01992000-0000-7000-8000-000000000080", content);
    grpc::ClientContext                     context;
    ::centurion::v1::UploadArtifactResponse response;
    auto                                    stream = artifacts->UploadArtifact(&context, &response);
    for (std::size_t offset = 0; offset < content.size(); offset += chunk_bytes) {
      ::centurion::v1::UploadArtifactRequest chunk;
      chunk.set_request_id("01992000-0000-7000-8000-000000000081");
      chunk.set_console_session_id("01992000-0000-7000-8000-000000000004");
      chunk.set_upload_id(begun.upload().id());
      chunk.set_generation(begun.upload().generation());
      chunk.set_offset(offset);
      chunk.set_data(content.substr(offset, std::min(chunk_bytes, content.size() - offset)));
      REQUIRE(stream->Write(chunk));
    }
    stream->WritesDone();
    const auto status = stream->Finish();
    INFO(status.error_message());
    REQUIRE(status.ok());
    CHECK(response.upload().committed_offset() == content.size());

    auto audited = wait_for_audit_entry(harness.database_path, "UploadArtifact", "ok");
    REQUIRE(audited.has_value());
    CHECK(audited->authorization_ == cstore::rpc_audit_authorization::allowed);
    CHECK(audited->principal_ != "tls-run-owner");
    CHECK(audited->principal_.starts_with("sha256:"));
    REQUIRE(audited->target_kind_.has_value());
    CHECK(*audited->target_kind_ == "artifact_upload");
    REQUIRE(audited->target_id_.has_value());
    CHECK(*audited->target_id_ == begun.upload().id());
    CHECK(audit_entry_count(harness.database_path, "UploadArtifact") == 1U);
  }

  SECTION("an empty stream fails once and records one invalid terminal audit") {
    grpc::ClientContext                     context;
    ::centurion::v1::UploadArtifactResponse response;
    auto                                    stream = artifacts->UploadArtifact(&context, &response);
    stream->WritesDone();
    const auto status = stream->Finish();
    CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);

    auto audited = wait_for_audit_entry(harness.database_path, "UploadArtifact", "invalid_argument");
    REQUIRE(audited.has_value());
    CHECK(audited->authorization_ == cstore::rpc_audit_authorization::allowed);
    CHECK(audited->principal_ != "tls-run-owner");
    CHECK(audited->principal_.starts_with("sha256:"));
    CHECK_FALSE(audited->target_kind_.has_value());
    CHECK_FALSE(audited->target_id_.has_value());
    CHECK(audit_entry_count(harness.database_path, "UploadArtifact") == 1U);
  }

  SECTION("a changed chunk identity fails the call without advancing the changed chunk") {
    const std::string                       content(2U * chunk_bytes, 'i');
    const auto                              begun = begin_upload("01992000-0000-7000-8000-000000000084", content);
    grpc::ClientContext                     context;
    ::centurion::v1::UploadArtifactResponse response;
    auto                                    stream = artifacts->UploadArtifact(&context, &response);
    ::centurion::v1::UploadArtifactRequest  chunk;
    chunk.set_request_id("01992000-0000-7000-8000-000000000085");
    chunk.set_console_session_id("01992000-0000-7000-8000-000000000004");
    chunk.set_upload_id(begun.upload().id());
    chunk.set_generation(begun.upload().generation());
    chunk.set_data(content.substr(0U, chunk_bytes));
    REQUIRE(stream->Write(chunk));
    chunk.set_request_id("01992000-0000-7000-8000-000000000086");
    chunk.set_offset(chunk_bytes);
    chunk.set_data(content.substr(chunk_bytes));
    REQUIRE(stream->Write(chunk));
    stream->WritesDone();
    const auto status = stream->Finish();
    CHECK(status.error_code() == grpc::StatusCode::INVALID_ARGUMENT);

    auto audited = wait_for_audit_entry(harness.database_path, "UploadArtifact", "invalid_argument");
    REQUIRE(audited.has_value());
    CHECK(audited->principal_ != "tls-run-owner");
    CHECK(audited->principal_.starts_with("sha256:"));
    REQUIRE(audited->target_id_.has_value());
    CHECK(*audited->target_id_ == begun.upload().id());
    CHECK(audit_entry_count(harness.database_path, "UploadArtifact") == 1U);

    ::centurion::v1::GetArtifactUploadRequest probe;
    probe.set_console_session_id(chunk.console_session_id());
    probe.set_upload_id(chunk.upload_id());
    ::centurion::v1::GetArtifactUploadResponse progress;
    grpc::ClientContext                        probe_context;
    const auto                                 probe_status = artifacts->GetArtifactUpload(&probe_context, probe, &progress);
    INFO(probe_status.error_message());
    REQUIRE(probe_status.ok());
    CHECK(progress.upload().committed_offset() == chunk_bytes);
  }

  SECTION("a cancelled stream records one cancelled terminal audit after its committed offset") {
    const std::string                       content(2U * chunk_bytes, 'c');
    const auto                              begun = begin_upload("01992000-0000-7000-8000-000000000082", content);
    grpc::ClientContext                     context;
    ::centurion::v1::UploadArtifactResponse response;
    auto                                    stream = artifacts->UploadArtifact(&context, &response);
    ::centurion::v1::UploadArtifactRequest  chunk;
    chunk.set_request_id("01992000-0000-7000-8000-000000000083");
    chunk.set_console_session_id("01992000-0000-7000-8000-000000000004");
    chunk.set_upload_id(begun.upload().id());
    chunk.set_generation(begun.upload().generation());
    chunk.set_data(content.substr(0U, chunk_bytes));
    REQUIRE(stream->Write(chunk));

    ::centurion::v1::GetArtifactUploadRequest probe;
    probe.set_console_session_id(chunk.console_session_id());
    probe.set_upload_id(chunk.upload_id());
    ::centurion::v1::GetArtifactUploadResponse progress;
    const auto                                 deadline = std::chrono::steady_clock::now() + 2s;
    do {
      grpc::ClientContext probe_context;
      const auto          probe_status = artifacts->GetArtifactUpload(&probe_context, probe, &progress);
      INFO(probe_status.error_message());
      REQUIRE(probe_status.ok());
      if (progress.upload().committed_offset() == chunk_bytes)
        break;
      std::this_thread::sleep_for(10ms);
    } while (std::chrono::steady_clock::now() < deadline);
    REQUIRE(progress.upload().committed_offset() == chunk_bytes);

    context.TryCancel();
    const auto status = stream->Finish();
    CHECK(status.error_code() == grpc::StatusCode::CANCELLED);

    auto audited = wait_for_audit_entry(harness.database_path, "UploadArtifact", "cancelled");
    REQUIRE(audited.has_value());
    CHECK(audited->authorization_ == cstore::rpc_audit_authorization::allowed);
    CHECK(audited->principal_ != "tls-run-owner");
    CHECK(audited->principal_.starts_with("sha256:"));
    REQUIRE(audited->target_id_.has_value());
    CHECK(*audited->target_id_ == begun.upload().id());
    CHECK(audit_entry_count(harness.database_path, "UploadArtifact") == 1U);

    grpc::ClientContext                     resume_context;
    ::centurion::v1::UploadArtifactResponse resumed;
    auto                                    resume = artifacts->UploadArtifact(&resume_context, &resumed);
    ::centurion::v1::UploadArtifactRequest  remaining;
    remaining.set_request_id("01992000-0000-7000-8000-000000000087");
    remaining.set_console_session_id(chunk.console_session_id());
    remaining.set_upload_id(chunk.upload_id());
    remaining.set_generation(chunk.generation());
    remaining.set_offset(chunk_bytes);
    remaining.set_data(content.substr(chunk_bytes));
    REQUIRE(resume->Write(remaining));
    resume->WritesDone();
    const auto resume_status = resume->Finish();
    INFO(resume_status.error_message());
    REQUIRE(resume_status.ok());
    CHECK(resumed.upload().committed_offset() == content.size());

    auto resume_audit = wait_for_audit_entry(harness.database_path, "UploadArtifact", "ok");
    REQUIRE(resume_audit.has_value());
    CHECK(resume_audit->principal_ != "tls-run-owner");
    CHECK(resume_audit->principal_.starts_with("sha256:"));
    REQUIRE(resume_audit->target_id_.has_value());
    CHECK(*resume_audit->target_id_ == begun.upload().id());
    CHECK(audit_entry_count(harness.database_path, "UploadArtifact") == 2U);
  }
}

TEST_CASE("tls artifact download slow-consumer overflow resumes from the last safe byte offset",
          "[grpc][tls][live][streaming][artifact][backpressure][resume]") {
  using namespace std::chrono_literals;
  live_tls_harness       harness("tls-run-owner", {"artifact.read", "artifact.write"}, casync::blocking_executor_config{}, 1U);
  grpc::ChannelArguments arguments;
  arguments.SetSslTargetNameOverride("localhost");
  auto channel   = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", harness.listener->bound_port()),
                                             tls_credentials("mapped-client.pem", "mapped-client.key"), arguments);
  auto artifacts = ::centurion::v1::ArtifactService::NewStub(channel);

  const std::string content(4U * 1024U * 1024U, 'q');
  const auto        artifact_id = publish_artifact(*artifacts, content);
  std::string       received;
  std::uint64_t     offset{};
  bool              overflowed{};
  bool              completed{};

  for (std::size_t attempt = 0; attempt < 32U && !completed; ++attempt) {
    ::centurion::v1::DownloadArtifactRequest download;
    download.set_console_session_id("01992000-0000-7000-8000-000000000004");
    download.set_artifact_id(artifact_id);
    download.set_offset(offset);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto                                      reader = artifacts->DownloadArtifact(&context, download);
    ::centurion::v1::DownloadArtifactResponse frame;
    if (attempt == 0U)
      std::this_thread::sleep_for(250ms); // Let the server hit flow control before this slow client drains.
    while (reader->Read(&frame)) {
      if (frame.has_chunk()) {
        CHECK(frame.chunk().offset() == received.size());
        received += frame.chunk().data();
      }
    }
    const auto status = reader->Finish();
    if (status.ok()) {
      completed = true;
      break;
    }
    INFO(status.error_message());
    REQUIRE(status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED);
    overflowed = true;
    ::centurion::v1::ErrorDetail detail;
    REQUIRE(detail.ParseFromString(status.error_details()));
    REQUIRE(detail.details_size() == 1);
    ::centurion::v1::StreamCursorDetail cursor;
    REQUIRE(detail.details(0).UnpackTo(&cursor));
    CHECK(cursor.stream() == "centurion.v1.ArtifactService.DownloadArtifact");
    CHECK(cursor.last_safe_offset() == received.size());
    REQUIRE(cursor.last_safe_offset() > offset);
    offset = cursor.last_safe_offset();
  }

  CHECK(overflowed);
  REQUIRE(completed);
  CHECK(received == content);
}

TEST_CASE("tls artifact download byte-queue overflow resumes from the last safe byte offset",
          "[grpc][tls][live][streaming][artifact][backpressure][bytes][resume]") {
  using namespace std::chrono_literals;
  live_tls_harness       harness("tls-run-owner", {"artifact.read", "artifact.write"}, casync::blocking_executor_config{}, 128U,
                                 1U * 1024U * 1024U);
  grpc::ChannelArguments arguments;
  arguments.SetSslTargetNameOverride("localhost");
  auto channel   = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", harness.listener->bound_port()),
                                             tls_credentials("mapped-client.pem", "mapped-client.key"), arguments);
  auto artifacts = ::centurion::v1::ArtifactService::NewStub(channel);

  const std::string content(8U * 1024U * 1024U, 'b');
  const auto        artifact_id = publish_artifact(*artifacts, content);
  std::string       received;
  std::uint64_t     offset{};
  bool              overflowed{};
  bool              completed{};

  for (std::size_t attempt = 0; attempt < 64U && !completed; ++attempt) {
    ::centurion::v1::DownloadArtifactRequest download;
    download.set_console_session_id("01992000-0000-7000-8000-000000000004");
    download.set_artifact_id(artifact_id);
    download.set_offset(offset);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 10s);
    auto                                      reader = artifacts->DownloadArtifact(&context, download);
    ::centurion::v1::DownloadArtifactResponse frame;
    if (attempt == 0U)
      std::this_thread::sleep_for(250ms); // Fill the byte budget independently of the 128-item ceiling.
    while (reader->Read(&frame)) {
      if (frame.has_chunk()) {
        CHECK(frame.chunk().offset() == received.size());
        received += frame.chunk().data();
      }
    }
    const auto status = reader->Finish();
    if (status.ok()) {
      completed = true;
      break;
    }
    INFO(status.error_message());
    REQUIRE(status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED);
    overflowed = true;
    ::centurion::v1::ErrorDetail detail;
    REQUIRE(detail.ParseFromString(status.error_details()));
    REQUIRE(detail.details_size() == 1);
    ::centurion::v1::StreamCursorDetail cursor;
    REQUIRE(detail.details(0).UnpackTo(&cursor));
    CHECK(cursor.stream() == "centurion.v1.ArtifactService.DownloadArtifact");
    CHECK(cursor.last_safe_offset() == received.size());
    REQUIRE(cursor.last_safe_offset() > offset);
    offset = cursor.last_safe_offset();
  }

  CHECK(overflowed);
  REQUIRE(completed);
  CHECK(received == content);
}

TEST_CASE("tls listener denies an authenticated foreign principal access to a console-linked run",
          "[grpc][tls][live][authorization]") {
  live_tls_harness       harness;
  grpc::ChannelArguments arguments;
  arguments.SetSslTargetNameOverride("localhost");
  auto channel   = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", harness.listener->bound_port()),
                                             tls_credentials("mapped-client.pem", "mapped-client.key"), arguments);
  auto stub      = ::centurion::v1::RunService::NewStub(channel);
  auto artifacts = ::centurion::v1::ArtifactService::NewStub(channel);

  ::centurion::v1::GetRunRequest get;
  get.set_run_id(std::string(lineage_run_id));
  ::centurion::v1::GetRunResponse get_response;
  grpc::ClientContext             get_context;
  get_context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
  const auto denied_get = stub->GetRun(&get_context, get, &get_response);
  INFO(denied_get.error_message());
  CHECK(denied_get.error_code() == grpc::StatusCode::NOT_FOUND);
  CHECK(denied_get.error_message() == "workflow run does not exist");

  ::centurion::v1::GetRunRequest missing;
  missing.set_run_id("01992000-0000-7000-8000-000000009999");
  ::centurion::v1::GetRunResponse missing_response;
  grpc::ClientContext             missing_context;
  missing_context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
  const auto absent_get = stub->GetRun(&missing_context, missing, &missing_response);
  CHECK(absent_get.error_code() == denied_get.error_code());
  CHECK(absent_get.error_message() == denied_get.error_message());

  ::centurion::v1::WatchRunRequest watch;
  watch.set_run_id(std::string(lineage_run_id));
  watch.set_replay_only(true);
  grpc::ClientContext watch_context;
  watch_context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
  auto                              reader = stub->WatchRun(&watch_context, watch);
  ::centurion::v1::WatchRunResponse event;
  CHECK_FALSE(reader->Read(&event));
  const auto denied_watch = reader->Finish();
  INFO(denied_watch.error_message());
  CHECK(denied_watch.error_code() == grpc::StatusCode::NOT_FOUND);
  CHECK(denied_watch.error_message() == denied_get.error_message());

  const auto                                  uploads_before = artifact_upload_count(harness.database_path);
  ::centurion::v1::BeginArtifactUploadRequest begin;
  begin.set_request_id("01992000-0000-7000-8000-000000000020");
  begin.set_console_session_id("01992000-0000-7000-8000-000000000004");
  begin.set_run_id(std::string(lineage_run_id));
  begin.set_kind(::centurion::v1::ARTIFACT_KIND_BINARY);
  begin.set_media_type("application/octet-stream");
  begin.set_size_bytes(1);
  begin.mutable_digest()->set_algorithm(::centurion::v1::ARTIFACT_DIGEST_ALGORITHM_SHA256);
  begin.mutable_digest()->set_value(digest_bytes("x"));
  ::centurion::v1::BeginArtifactUploadResponse begin_response;
  grpc::ClientContext                          begin_context;
  begin_context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
  const auto denied_begin = artifacts->BeginArtifactUpload(&begin_context, begin, &begin_response);
  INFO(denied_begin.error_message());
  CHECK(denied_begin.error_code() == grpc::StatusCode::NOT_FOUND);
  CHECK(denied_begin.error_message() == "artifact does not exist");
  CHECK(begin_response.upload().id().empty());
  CHECK(artifact_upload_count(harness.database_path) == uploads_before);
}

TEST_CASE("tls listener enforces the mapped certificate principal's least-privilege method scopes",
          "[grpc][tls][live][authorization][scope]") {
  live_tls_harness       harness("tls-run-owner", {"run.observe"});
  grpc::ChannelArguments arguments;
  arguments.SetSslTargetNameOverride("localhost");
  auto channel   = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", harness.listener->bound_port()),
                                             tls_credentials("mapped-client.pem", "mapped-client.key"), arguments);
  auto runs      = ::centurion::v1::RunService::NewStub(channel);
  auto artifacts = ::centurion::v1::ArtifactService::NewStub(channel);
  auto consoles  = ::centurion::v1::ConsoleService::NewStub(channel);

  ::centurion::v1::GetRunRequest get;
  get.set_run_id(std::string(lineage_run_id));
  ::centurion::v1::GetRunResponse get_response;
  grpc::ClientContext             get_context;
  const auto                      observed = runs->GetRun(&get_context, get, &get_response);
  INFO(observed.error_message());
  REQUIRE(observed.ok());

  ::centurion::v1::StartRunRequest  start;
  ::centurion::v1::StartRunResponse start_response;
  grpc::ClientContext               start_context;
  const auto                        denied = runs->StartRun(&start_context, start, &start_response);
  INFO(denied.error_message());
  CHECK(denied.error_code() == grpc::StatusCode::PERMISSION_DENIED);
  CHECK(denied.error_message() == "authenticated principal lacks the required operation scope");
  CHECK(start_response.run().id().empty());

  const auto uploads_before = artifact_upload_count(harness.database_path);
  const auto artifacts_root = harness.database_path.parent_path() / "artifacts";
  REQUIRE_FALSE(std::filesystem::exists(artifacts_root));
  ::centurion::v1::BeginArtifactUploadRequest begin;
  begin.set_request_id("01992000-0000-7000-8000-000000000050");
  begin.set_console_session_id("01992000-0000-7000-8000-000000000004");
  begin.set_run_id(std::string(lineage_run_id));
  begin.set_kind(::centurion::v1::ARTIFACT_KIND_BINARY);
  begin.set_media_type("application/octet-stream");
  begin.set_size_bytes(1U);
  begin.mutable_digest()->set_algorithm(::centurion::v1::ARTIFACT_DIGEST_ALGORITHM_SHA256);
  begin.mutable_digest()->set_value(digest_bytes("x"));
  ::centurion::v1::BeginArtifactUploadResponse begin_response;
  grpc::ClientContext                          begin_context;
  const auto denied_begin = artifacts->BeginArtifactUpload(&begin_context, begin, &begin_response);
  INFO(denied_begin.error_message());
  CHECK(denied_begin.error_code() == grpc::StatusCode::PERMISSION_DENIED);
  CHECK(denied_begin.error_message() == denied.error_message());
  CHECK(begin_response.upload().id().empty());
  CHECK(artifact_upload_count(harness.database_path) == uploads_before);
  CHECK_FALSE(std::filesystem::exists(artifacts_root / "staging"));
  CHECK_FALSE(std::filesystem::exists(artifacts_root / "published"));

  grpc::ClientContext                     upload_context;
  ::centurion::v1::UploadArtifactResponse upload_response;
  auto                                    upload = artifacts->UploadArtifact(&upload_context, &upload_response);
  upload->WritesDone();
  const auto denied_upload = upload->Finish();
  INFO(denied_upload.error_message());
  CHECK(denied_upload.error_code() == grpc::StatusCode::PERMISSION_DENIED);
  CHECK(denied_upload.error_message() == denied.error_message());
  CHECK(artifact_upload_count(harness.database_path) == uploads_before);
  CHECK_FALSE(std::filesystem::exists(artifacts_root / "staging"));
  CHECK_FALSE(std::filesystem::exists(artifacts_root / "published"));

  ::centurion::v1::WatchConsoleRequest watch_console;
  watch_console.set_console_session_id(begin.console_session_id());
  watch_console.set_replay_only(true);
  grpc::ClientContext                   console_context;
  auto                                  console_reader = consoles->WatchConsole(&console_context, watch_console);
  ::centurion::v1::WatchConsoleResponse console_event;
  CHECK_FALSE(console_reader->Read(&console_event));
  const auto denied_console = console_reader->Finish();
  INFO(denied_console.error_message());
  CHECK(denied_console.error_code() == grpc::StatusCode::PERMISSION_DENIED);
  CHECK(denied_console.error_message() == denied.error_message());

  ::centurion::v1::WatchModelsRequest watch_models;
  watch_models.set_replay_only(true);
  grpc::ClientContext                  models_context;
  auto                                 models_reader = consoles->WatchModels(&models_context, watch_models);
  ::centurion::v1::WatchModelsResponse model_event;
  CHECK_FALSE(models_reader->Read(&model_event));
  const auto denied_models = models_reader->Finish();
  INFO(denied_models.error_message());
  CHECK(denied_models.error_code() == grpc::StatusCode::PERMISSION_DENIED);
  CHECK(denied_models.error_message() == denied.error_message());

  auto database = cstore::database::open(cstore::options{.path_ = harness.database_path, .create_ = false});
  REQUIRE(database.has_value());
  cstore::rpc_audit_repository audit(*database);
  auto                         entries = audit.entries();
  REQUIRE(entries.has_value());
  REQUIRE(entries->size() == 4U);
  CHECK(entries->at(0).method_ == "GetRun");
  CHECK(entries->at(0).authorization_ == cstore::rpc_audit_authorization::allowed);
  CHECK(entries->at(1).method_ == "StartRun");
  CHECK(entries->at(1).authorization_ == cstore::rpc_audit_authorization::denied);
  CHECK(entries->at(1).status_code_ == "permission_denied");
  CHECK(std::ranges::find(*entries, "BeginArtifactUpload", &cstore::rpc_audit_entry::method_) == entries->end());
  CHECK(std::ranges::find(*entries, "UploadArtifact", &cstore::rpc_audit_entry::method_) == entries->end());
  for (const auto method : {"WatchConsole", "WatchModels"}) {
    const auto entry = std::ranges::find(*entries, method, &cstore::rpc_audit_entry::method_);
    REQUIRE(entry != entries->end());
    CHECK(entry->authorization_ == cstore::rpc_audit_authorization::denied);
    CHECK(entry->status_code_ == "permission_denied");
    CHECK_FALSE(entry->stream_termination_.has_value());
  }
}

TEST_CASE("tls WatchModels follows a post-subscription refresh through the daemon-shared notifier",
          "[grpc][tls][live][streaming][models][notifier]") {
  live_tls_harness harness("tls-run-owner");
  const auto       first = append_failed_catalog_revision(harness.database_path, "01992000-0000-7000-8000-000000000031",
                                                          "01992000-0000-7000-8000-000000000032");

  grpc::ChannelArguments arguments;
  arguments.SetSslTargetNameOverride("localhost");
  auto channel  = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", harness.listener->bound_port()),
                                            tls_credentials("mapped-client.pem", "mapped-client.key"), arguments);
  auto consoles = ::centurion::v1::ConsoleService::NewStub(channel);

  ::centurion::v1::WatchModelsRequest watch;
  watch.set_after_revision(first - 1U);
  watch.set_replay_only(false);
  grpc::ClientContext                  context;
  auto                                 reader = consoles->WatchModels(&context, watch);
  ::centurion::v1::WatchModelsResponse response;
  REQUIRE(reader->Read(&response));
  CHECK(response.revision().sequence() == first);

  const auto publish = [engine = harness.consoles.get()](std::uint64_t sequence) { engine->publish_catalog_revision(sequence); };
  const auto second  = append_failed_catalog_revision(harness.database_path, "01992000-0000-7000-8000-000000000033",
                                                      "01992000-0000-7000-8000-000000000034", publish);
  REQUIRE(second == first + 1U);

  REQUIRE(reader->Read(&response));
  CHECK(response.revision().sequence() == second);
  context.TryCancel();
  const auto third = append_failed_catalog_revision(harness.database_path, "01992000-0000-7000-8000-000000000035",
                                                    "01992000-0000-7000-8000-000000000036", publish);
  REQUIRE(third == second + 1U); // The post-commit hook wakes the cancelled server write and producer.
  const auto status = reader->Finish();
  CHECK(status.error_code() == grpc::StatusCode::CANCELLED);
  auto audited = wait_for_audit_entry(harness.database_path, "WatchModels", "cancelled");
  REQUIRE(audited.has_value());
  CHECK(audited->authorization_ == cstore::rpc_audit_authorization::allowed);
  REQUIRE(audited->stream_termination_.has_value());
  CHECK(*audited->stream_termination_ == cstore::rpc_audit_stream_termination::cancelled);
}

TEST_CASE("tls WatchConsole cancellation records the canonical terminal audit outcome",
          "[grpc][tls][live][streaming][console][cancel][audit]") {
  live_tls_harness       harness("tls-run-owner");
  grpc::ChannelArguments arguments;
  arguments.SetSslTargetNameOverride("localhost");
  auto channel  = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", harness.listener->bound_port()),
                                            tls_credentials("mapped-client.pem", "mapped-client.key"), arguments);
  auto consoles = ::centurion::v1::ConsoleService::NewStub(channel);

  ::centurion::v1::WatchConsoleRequest watch;
  watch.set_console_session_id("01992000-0000-7000-8000-000000000004");
  watch.set_replay_only(false);
  grpc::ClientContext                   context;
  auto                                  reader = consoles->WatchConsole(&context, watch);
  ::centurion::v1::WatchConsoleResponse response;
  REQUIRE(reader->Read(&response));
  CHECK(response.entry().sequence() == 1U); // Replay drained, so the subscription is live before cancellation.

  context.TryCancel();
  centurion::service::console_service        direct(*harness.consoles);
  ::centurion::v1::SubmitConsoleInputRequest submit;
  submit.set_request_id("01992000-0000-7000-8000-000000000060");
  submit.set_console_session_id(watch.console_session_id());
  submit.set_input("/models list");
  auto submitted = direct.submit(submit, "tls-run-owner");
  INFO((submitted.has_value() ? std::string{} : std::string(submitted.error().message())));
  REQUIRE(submitted.has_value()); // Its notifier wake makes the cancelled gRPC write observable to the producer.

  const auto status = reader->Finish();
  CHECK(status.error_code() == grpc::StatusCode::CANCELLED);
  auto audited = wait_for_audit_entry(harness.database_path, "WatchConsole", "cancelled");
  REQUIRE(audited.has_value());
  CHECK(audited->authorization_ == cstore::rpc_audit_authorization::allowed);
  REQUIRE(audited->stream_termination_.has_value());
  CHECK(*audited->stream_termination_ == cstore::rpc_audit_stream_termination::cancelled);
}

TEST_CASE("TLS Run Console and Model watches gate non-mutating keepalives behind explicit opt-in",
          "[grpc][tls][keepalive][compatibility]") {
  using namespace std::chrono_literals;
  live_tls_harness harness("tls-run-owner");
  const auto       model_cursor = append_failed_catalog_revision(harness.database_path, "01992000-0000-7000-8000-000000000072",
                                                                 "01992000-0000-7000-8000-000000000073");
  const auto       run_events_before      = scalar(harness.database_path, "SELECT count(*) FROM workflow_events;");
  const auto       console_entries_before = scalar(harness.database_path, "SELECT count(*) FROM console_entries;");
  const auto       model_revisions_before = scalar(harness.database_path, "SELECT count(*) FROM model_catalog_revisions;");

  grpc::ChannelArguments arguments;
  arguments.SetSslTargetNameOverride("localhost");
  auto channel  = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", harness.listener->bound_port()),
                                            tls_credentials("mapped-client.pem", "mapped-client.key"), arguments);
  auto runs     = ::centurion::v1::RunService::NewStub(channel);
  auto consoles = ::centurion::v1::ConsoleService::NewStub(channel);

  ::centurion::v1::WatchRunRequest run_watch;
  run_watch.set_run_id(std::string(lineage_run_id));
  run_watch.set_after_sequence(1U);
  run_watch.set_include_keepalives(true);
  grpc::ClientContext run_context;
  run_context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto run_reader = runs->WatchRun(&run_context, run_watch);

  ::centurion::v1::WatchConsoleRequest console_watch;
  console_watch.set_console_session_id("01992000-0000-7000-8000-000000000004");
  console_watch.set_after_sequence(1U);
  console_watch.set_include_keepalives(true);
  grpc::ClientContext console_context;
  console_context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto console_reader = consoles->WatchConsole(&console_context, console_watch);

  ::centurion::v1::WatchModelsRequest model_watch;
  model_watch.set_after_revision(model_cursor);
  model_watch.set_include_keepalives(true);
  grpc::ClientContext model_context;
  model_context.set_deadline(std::chrono::system_clock::now() + 20s);
  auto model_reader = consoles->WatchModels(&model_context, model_watch);

  ::centurion::v1::WatchRunResponse run_response;
  REQUIRE(run_reader->Read(&run_response));
  CHECK_FALSE(run_response.has_event());
  REQUIRE(run_response.has_keepalive());
  CHECK(run_response.keepalive().last_sequence() == 1U);
  ::centurion::v1::WatchConsoleResponse console_response;
  REQUIRE(console_reader->Read(&console_response));
  CHECK_FALSE(console_response.has_entry());
  REQUIRE(console_response.has_keepalive());
  CHECK(console_response.keepalive().last_sequence() == 1U);
  ::centurion::v1::WatchModelsResponse model_response;
  REQUIRE(model_reader->Read(&model_response));
  CHECK_FALSE(model_response.has_revision());
  REQUIRE(model_response.has_keepalive());
  CHECK(model_response.keepalive().last_sequence() == model_cursor);

  CHECK(scalar(harness.database_path, "SELECT count(*) FROM workflow_events;") == run_events_before);
  CHECK(scalar(harness.database_path, "SELECT count(*) FROM console_entries;") == console_entries_before);
  CHECK(scalar(harness.database_path, "SELECT count(*) FROM model_catalog_revisions;") == model_revisions_before);
  run_context.TryCancel();
  console_context.TryCancel();
  model_context.TryCancel();
  CHECK(run_reader->Finish().error_code() == grpc::StatusCode::CANCELLED);
  CHECK(console_reader->Finish().error_code() == grpc::StatusCode::CANCELLED);
  CHECK(model_reader->Finish().error_code() == grpc::StatusCode::CANCELLED);

  ::centurion::v1::WatchRunRequest legacy;
  legacy.set_run_id(std::string(lineage_run_id));
  legacy.set_after_sequence(1U);
  grpc::ClientContext legacy_context;
  legacy_context.set_deadline(std::chrono::system_clock::now() + 600ms);
  auto legacy_reader = runs->WatchRun(&legacy_context, legacy);
  run_response.Clear();
  CHECK_FALSE(legacy_reader->Read(&run_response));
  CHECK_FALSE(run_response.has_event());
  CHECK_FALSE(run_response.has_keepalive());
  CHECK(legacy_reader->Finish().error_code() == grpc::StatusCode::DEADLINE_EXCEEDED);
}

TEST_CASE("idle TLS WatchRun and WatchModels observe client cancellation without a notifier wake",
          "[grpc][tls][live][streaming][idle][cancel][audit]") {
  using namespace std::chrono_literals;
  live_tls_harness       harness("tls-run-owner");
  grpc::ChannelArguments arguments;
  arguments.SetSslTargetNameOverride("localhost");
  auto channel  = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", harness.listener->bound_port()),
                                            tls_credentials("mapped-client.pem", "mapped-client.key"), arguments);
  auto runs     = ::centurion::v1::RunService::NewStub(channel);
  auto consoles = ::centurion::v1::ConsoleService::NewStub(channel);

  SECTION("WatchRun") {
    ::centurion::v1::WatchRunRequest watch;
    watch.set_run_id(std::string(lineage_run_id));
    watch.set_replay_only(false);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 2s);
    auto                              reader = runs->WatchRun(&context, watch);
    ::centurion::v1::WatchRunResponse response;
    REQUIRE(reader->Read(&response));
    CHECK(response.event().sequence() == 1U);

    const auto started = std::chrono::steady_clock::now();
    context.TryCancel();
    const auto status = reader->Finish();
    CHECK(std::chrono::steady_clock::now() - started < 2s);
    CHECK(status.error_code() == grpc::StatusCode::CANCELLED);
    auto audited = wait_for_audit_entry(harness.database_path, "WatchRun", "cancelled");
    REQUIRE(audited.has_value());
    CHECK(audited->authorization_ == cstore::rpc_audit_authorization::allowed);
    REQUIRE(audited->stream_termination_.has_value());
    CHECK(*audited->stream_termination_ == cstore::rpc_audit_stream_termination::cancelled);
    CHECK(audit_entry_count(harness.database_path, "WatchRun") == 1U);
  }

  SECTION("WatchModels") {
    const auto revision = append_failed_catalog_revision(harness.database_path, "01992000-0000-7000-8000-000000000070",
                                                         "01992000-0000-7000-8000-000000000071");
    ::centurion::v1::WatchModelsRequest watch;
    watch.set_after_revision(revision - 1U);
    watch.set_replay_only(false);
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 2s);
    auto                                 reader = consoles->WatchModels(&context, watch);
    ::centurion::v1::WatchModelsResponse response;
    REQUIRE(reader->Read(&response));
    CHECK(response.revision().sequence() == revision);

    const auto started = std::chrono::steady_clock::now();
    context.TryCancel();
    const auto status = reader->Finish();
    CHECK(std::chrono::steady_clock::now() - started < 2s);
    CHECK(status.error_code() == grpc::StatusCode::CANCELLED);
    auto audited = wait_for_audit_entry(harness.database_path, "WatchModels", "cancelled");
    REQUIRE(audited.has_value());
    REQUIRE(audited->stream_termination_.has_value());
    CHECK(*audited->stream_termination_ == cstore::rpc_audit_stream_termination::cancelled);
    CHECK(audit_entry_count(harness.database_path, "WatchModels") == 1U);
  }
}

TEST_CASE("TLS adapter shutdown promptly drains idle WatchRun and WatchModels without a notifier wake",
          "[grpc][tls][live][streaming][idle][shutdown][audit]") {
  using namespace std::chrono_literals;
  live_tls_harness       harness("tls-run-owner");
  const auto             revision = append_failed_catalog_revision(harness.database_path, "01992000-0000-7000-8000-000000000072",
                                                                   "01992000-0000-7000-8000-000000000073");
  grpc::ChannelArguments arguments;
  arguments.SetSslTargetNameOverride("localhost");
  auto channel  = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", harness.listener->bound_port()),
                                            tls_credentials("mapped-client.pem", "mapped-client.key"), arguments);
  auto runs     = ::centurion::v1::RunService::NewStub(channel);
  auto consoles = ::centurion::v1::ConsoleService::NewStub(channel);

  ::centurion::v1::WatchRunRequest run_watch;
  run_watch.set_run_id(std::string(lineage_run_id));
  run_watch.set_replay_only(false);
  grpc::ClientContext               run_context;
  auto                              run_reader = runs->WatchRun(&run_context, run_watch);
  ::centurion::v1::WatchRunResponse run_response;
  REQUIRE(run_reader->Read(&run_response));
  CHECK(run_response.event().sequence() == 1U);

  ::centurion::v1::WatchModelsRequest model_watch;
  model_watch.set_after_revision(revision - 1U);
  model_watch.set_replay_only(false);
  grpc::ClientContext                  models_context;
  auto                                 models_reader = consoles->WatchModels(&models_context, model_watch);
  ::centurion::v1::WatchModelsResponse models_response;
  REQUIRE(models_reader->Read(&models_response));
  CHECK(models_response.revision().sequence() == revision);

  const auto started = std::chrono::steady_clock::now();
  harness.listener->shutdown();
  CHECK(std::chrono::steady_clock::now() - started < 2s);
  CHECK_FALSE(run_reader->Finish().ok());
  CHECK_FALSE(models_reader->Finish().ok());

  auto run_audit = wait_for_audit_entry(harness.database_path, "WatchRun", "cancelled");
  REQUIRE(run_audit.has_value());
  CHECK(run_audit->authorization_ == cstore::rpc_audit_authorization::allowed);
  REQUIRE(run_audit->stream_termination_.has_value());
  CHECK(*run_audit->stream_termination_ == cstore::rpc_audit_stream_termination::cancelled);
  auto model_audit = wait_for_audit_entry(harness.database_path, "WatchModels", "cancelled");
  REQUIRE(model_audit.has_value());
  CHECK(model_audit->authorization_ == cstore::rpc_audit_authorization::allowed);
  REQUIRE(model_audit->stream_termination_.has_value());
  CHECK(*model_audit->stream_termination_ == cstore::rpc_audit_stream_termination::cancelled);
  CHECK(audit_entry_count(harness.database_path, "WatchRun") == 1U);
  CHECK(audit_entry_count(harness.database_path, "WatchModels") == 1U);
}

TEST_CASE("tls follow admission refuses saturation without parking the I/O executor",
          "[grpc][tls][live][streaming][saturation][shutdown]") {
  using namespace std::chrono_literals;
  live_tls_harness harness("tls-run-owner", {"run.observe", "session.read"},
                           casync::blocking_executor_config{.worker_count_ = 1U, .queue_capacity_ = 1U});

  std::promise<void> release;
  const auto         released = release.get_future().share();
  std::promise<void> worker_started;
  REQUIRE(harness.blocking.try_post([released, &worker_started] {
    worker_started.set_value();
    released.wait();
  }) == casync::schedule_status::accepted);
  REQUIRE(worker_started.get_future().wait_for(2s) == std::future_status::ready);
  REQUIRE(harness.blocking.try_post([released] { released.wait(); }) == casync::schedule_status::accepted);

  grpc::ChannelArguments arguments;
  arguments.SetSslTargetNameOverride("localhost");
  auto channel  = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", harness.listener->bound_port()),
                                            tls_credentials("mapped-client.pem", "mapped-client.key"), arguments);
  auto consoles = ::centurion::v1::ConsoleService::NewStub(channel);
  auto runs     = ::centurion::v1::RunService::NewStub(channel);

  ::centurion::v1::WatchModelsRequest watch;
  watch.set_replay_only(false);
  grpc::ClientContext watch_context;
  watch_context.set_deadline(std::chrono::system_clock::now() + 2s);
  auto                                 reader = consoles->WatchModels(&watch_context, watch);
  ::centurion::v1::WatchModelsResponse model;
  CHECK_FALSE(reader->Read(&model));
  const auto watch_status = reader->Finish();
  INFO(watch_status.error_message());
  CHECK(watch_status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED);

  ::centurion::v1::GetRunRequest get;
  get.set_run_id(std::string(lineage_run_id));
  ::centurion::v1::GetRunResponse get_response;
  grpc::ClientContext             get_context;
  get_context.set_deadline(std::chrono::system_clock::now() + 2s);
  const auto unary_status = runs->GetRun(&get_context, get, &get_response);
  INFO(unary_status.error_message());
  CHECK(unary_status.error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED);

  const auto shutdown_started = std::chrono::steady_clock::now();
  harness.listener->shutdown();
  CHECK(std::chrono::steady_clock::now() - shutdown_started < 2s);
  release.set_value();
}

TEST_CASE("tls identity authenticates a mapped leaf to its exact principal and scopes", "[grpc][tls][identity][happy]") {
  const std::string leaf_der = "leaf-A-der-bytes";
  const auto        leaf_fp  = der_fingerprint(leaf_der);
  auto              snapshot = enabled_snapshot({principal(leaf_fp, "svc-a", {"centurion.remote.v1"})});

  const auto* mapped = cdaemon::authenticate_leaf(snapshot, to_pem(leaf_der));
  REQUIRE(mapped != nullptr);
  CHECK(mapped->principal_ == "svc-a");
  REQUIRE(mapped->scopes_.size() == 1);
  CHECK(mapped->scopes_.front() == "centurion.remote.v1");

  // The fingerprint is exactly the SHA-256 of the leaf DER bytes.
  CHECK(cdaemon::leaf_der_fingerprint(to_pem(leaf_der)) == leaf_fp);

  SECTION("an unmapped fingerprint is rejected, fail closed") {
    CHECK(cdaemon::authenticate_leaf(snapshot, to_pem("a-different-unmapped-leaf")) == nullptr);
  }
}

TEST_CASE("tls identity rejects subject, issuer, CA, and partial or normalized fingerprints", "[grpc][tls][identity][negative]") {
  const std::string leaf_der = "the-real-presented-leaf-der";
  const std::string ca_der   = "a-trusted-ca-der";
  const auto        leaf_fp  = der_fingerprint(leaf_der);
  const auto        ca_fp    = der_fingerprint(ca_der);

  // Everything about the leaf is mapped EXCEPT its exact leaf fingerprint: the
  // CA's fingerprint (CA membership), the leaf subject text, the leaf issuer
  // text, a 32-char prefix of the leaf fingerprint, and the uppercase form of the
  // leaf fingerprint. None of these selects a principal.
  auto snapshot = enabled_snapshot({
      principal(ca_fp, "ca-membership"),
      principal("CN=leaf-a,O=acme", "subject-name"),
      principal("issuer=acme-intermediate-ca", "issuer-text"),
      principal(leaf_fp.substr(0, 32), "fingerprint-prefix"),
      principal(uppercased(leaf_fp), "uppercase-fingerprint"),
  });

  // Presenting the real leaf matches NONE of the near-miss entries.
  CHECK(cdaemon::authenticate_leaf(snapshot, to_pem(leaf_der)) == nullptr);

  // Adding the EXACT leaf fingerprint — and nothing else — is what authenticates,
  // proving the leaf itself is valid input and only key exactness was the barrier.
  snapshot.remote_.principals_.push_back(principal(leaf_fp, "exact-fingerprint"));
  const auto* mapped = cdaemon::authenticate_leaf(snapshot, to_pem(leaf_der));
  REQUIRE(mapped != nullptr);
  CHECK(mapped->principal_ == "exact-fingerprint");
}

TEST_CASE("tls identity fails closed on an absent or malformed certificate", "[grpc][tls][identity][negative]") {
  auto snapshot = enabled_snapshot({principal(der_fingerprint("anything"), "svc")});

  // Absent certificate: no PEM at all.
  CHECK(cdaemon::authenticate_leaf(snapshot, "") == nullptr);
  CHECK(cdaemon::leaf_der_fingerprint("").empty());

  // Malformed PEM: framing present but the body is not base64.
  const std::string malformed = "-----BEGIN CERTIFICATE-----\n@@@not-base64@@@\n-----END CERTIFICATE-----\n";
  CHECK(cdaemon::authenticate_leaf(snapshot, malformed) == nullptr);
  CHECK(cdaemon::leaf_der_fingerprint(malformed).empty());

  // Truncated framing (no end marker) yields no fingerprint.
  CHECK(cdaemon::leaf_der_fingerprint("-----BEGIN CERTIFICATE-----\nZm9v\n").empty());
}

TEST_CASE("tls listener stays closed by default and performs no TCP bind", "[grpc][tls][default-off]") {
  casync::io_executor       io;
  casync::blocking_executor blocking;

  ccfg::service_plane_snapshot disabled; // remote_.enabled_ defaults false
  CHECK_FALSE(cdaemon::tls_listener::remote_admission_enabled(disabled));

  auto created = cdaemon::tls_listener::create({
      .snapshot_          = &disabled,
      .database_path_     = "/tmp/tls-unused.db",
      .io_executor_       = &io,
      .blocking_executor_ = &blocking,
  });
  REQUIRE_FALSE(created.has_value());
  CHECK(created.error().find("disabled") != std::string::npos);

  SECTION("an enabled-but-incomplete policy also stays off with no bind") {
    ccfg::service_plane_snapshot incomplete;
    incomplete.remote_.enabled_ = true;
    incomplete.remote_.bind_    = "127.0.0.1:0";
    // trust roots, certificate, key, and the fingerprint map are deliberately absent.
    CHECK_FALSE(cdaemon::tls_listener::remote_admission_enabled(incomplete));

    auto attempt = cdaemon::tls_listener::create({
        .snapshot_          = &incomplete,
        .database_path_     = "/tmp/tls-unused.db",
        .io_executor_       = &io,
        .blocking_executor_ = &blocking,
    });
    REQUIRE_FALSE(attempt.has_value());
    CHECK(attempt.error().find("disabled") != std::string::npos);
  }
}

TEST_CASE("tls remote material descriptor retains only redacted version digests", "[grpc][tls][redaction]") {
  temp_dir          files;
  const std::string roots_pem = "-----BEGIN CERTIFICATE-----\nROOT-TRUST-SECRET-BYTES\n-----END CERTIFICATE-----\n";
  const std::string cert_pem  = "-----BEGIN CERTIFICATE-----\nSERVER-LEAF-SECRET-BYTES\n-----END CERTIFICATE-----\n";
  const std::string key_pem   = "-----BEGIN PRIVATE KEY-----\nSERVER-PRIVATE-KEY-SECRET\n-----END PRIVATE KEY-----\n";

  ccfg::service_plane_snapshot snapshot;
  snapshot.remote_.enabled_     = true;
  snapshot.remote_.trust_roots_ = files.write("roots.pem", roots_pem);
  snapshot.remote_.certificate_ = files.write("cert.pem", cert_pem);
  snapshot.remote_.private_key_ = files.write("key.pem", key_pem);

  const auto digest = cdaemon::describe_remote_material(snapshot);

  // Each field is exactly the SHA-256 version digest of the referenced file...
  CHECK(digest.trust_roots_ == ccrypto::sha256_hex(roots_pem));
  CHECK(digest.certificate_ == ccrypto::sha256_hex(cert_pem));
  CHECK(digest.private_key_ == ccrypto::sha256_hex(key_pem));

  // ...and no certificate or key bytes leak into the descriptor: 64 lowercase hex
  // characters, and none of the secret markers appear anywhere.
  for (const auto& field : {digest.trust_roots_, digest.certificate_, digest.private_key_}) {
    CHECK(field.size() == 64);
    CHECK(field.find("SECRET") == std::string::npos);
    CHECK(field.find("BEGIN") == std::string::npos);
    CHECK(field.find("KEY") == std::string::npos);
  }
}

// ---------------------------------------------------------------------------
// ADR-0051's second lease class on the remote plane (task 6743, decision 1096).
//
// Scenarios 2929, 2930, 2932 and 2933 for `tls_listener`, driven over real TLS
// 1.3 mutual-auth connections rather than at the probe seam, so what is asserted
// is the wiring a client actually reaches.
// ---------------------------------------------------------------------------
namespace {

/** @brief An authenticated stub pair over one live TLS listener. */
struct tls_clients {
  std::shared_ptr<grpc::Channel>                          channel;
  std::unique_ptr<::centurion::v1::RunService::Stub>      runs;
  std::unique_ptr<::centurion::v1::ArtifactService::Stub> artifacts;

  explicit tls_clients(const live_tls_harness& harness) {
    grpc::ChannelArguments arguments;
    arguments.SetSslTargetNameOverride("localhost");
    channel   = grpc::CreateCustomChannel(std::format("127.0.0.1:{}", harness.listener->bound_port()),
                                          tls_credentials("mapped-client.pem", "mapped-client.key"), arguments);
    runs      = ::centurion::v1::RunService::NewStub(channel);
    artifacts = ::centurion::v1::ArtifactService::NewStub(channel);
  }
};

/** @brief Start one run over TLS under an explicit request identity. */
auto tls_start_run(::centurion::v1::RunService::Stub& runs, std::string_view request_id) -> grpc::Status {
  ::centurion::v1::StartRunRequest request;
  request.set_request_id(std::string(request_id));
  request.set_workflow_definition_id(std::string(lineage_definition_id));
  request.set_auto_resume(true);
  grpc::ClientContext               context;
  ::centurion::v1::StartRunResponse response;
  return runs.StartRun(&context, request, &response);
}

/** @brief Begin one artifact upload over TLS, returning the status and (on success) the opened upload. */
auto tls_begin_upload(::centurion::v1::ArtifactService::Stub& artifacts, std::string_view request_id,
                      ::centurion::v1::ArtifactUpload& opened, std::string_view content) -> grpc::Status {
  ::centurion::v1::BeginArtifactUploadRequest request;
  request.set_request_id(std::string(request_id));
  request.set_console_session_id("01992000-0000-7000-8000-000000000004");
  request.set_run_id(std::string(lineage_run_id));
  request.set_kind(::centurion::v1::ARTIFACT_KIND_BINARY);
  request.set_media_type("application/octet-stream");
  request.set_size_bytes(content.size());
  request.mutable_digest()->set_algorithm(::centurion::v1::ARTIFACT_DIGEST_ALGORITHM_SHA256);
  request.mutable_digest()->set_value(digest_bytes(content));
  ::centurion::v1::BeginArtifactUploadResponse response;
  grpc::ClientContext                          context;
  const auto                                   status = artifacts.BeginArtifactUpload(&context, request, &response);
  if (status.ok())
    opened = response.upload();
  return status;
}

/** @brief Stream one artifact's bytes over TLS as a single chunk. */
auto tls_upload(::centurion::v1::ArtifactService::Stub& artifacts, const ::centurion::v1::ArtifactUpload& upload,
                std::string_view request_id, std::string_view content) -> grpc::Status {
  grpc::ClientContext                     context;
  ::centurion::v1::UploadArtifactResponse response;
  auto                                    stream = artifacts.UploadArtifact(&context, &response);
  ::centurion::v1::UploadArtifactRequest  chunk;
  chunk.set_request_id(std::string(request_id));
  chunk.set_console_session_id("01992000-0000-7000-8000-000000000004");
  chunk.set_upload_id(upload.id());
  chunk.set_generation(upload.generation());
  chunk.set_offset(0);
  chunk.set_data(std::string(content));
  // A refused stream may close before the write lands; `Finish` carries the status either way.
  static_cast<void>(stream->Write(chunk));
  stream->WritesDone();
  return stream->Finish();
}

/** @brief Commit one opened artifact upload over TLS. */
auto tls_commit(::centurion::v1::ArtifactService::Stub& artifacts, const ::centurion::v1::ArtifactUpload& upload,
                std::string_view request_id) -> grpc::Status {
  ::centurion::v1::CommitArtifactUploadRequest request;
  request.set_request_id(std::string(request_id));
  request.set_console_session_id("01992000-0000-7000-8000-000000000004");
  request.set_upload_id(upload.id());
  request.set_generation(upload.generation());
  ::centurion::v1::CommitArtifactUploadResponse response;
  grpc::ClientContext                           context;
  return artifacts.CommitArtifactUpload(&context, request, &response);
}

/** @brief Abort one opened artifact upload over TLS. */
auto tls_abort(::centurion::v1::ArtifactService::Stub& artifacts, const ::centurion::v1::ArtifactUpload& upload,
               std::string_view request_id) -> grpc::Status {
  ::centurion::v1::AbortArtifactUploadRequest request;
  request.set_request_id(std::string(request_id));
  request.set_console_session_id("01992000-0000-7000-8000-000000000004");
  request.set_upload_id(upload.id());
  request.set_generation(upload.generation());
  ::centurion::v1::AbortArtifactUploadResponse response;
  grpc::ClientContext                          context;
  return artifacts.AbortArtifactUpload(&context, request, &response);
}

constexpr std::string_view remote_scopes_all[] = {"run.start",      "run.observe",     "artifact.read",
                                                  "artifact.write", "transcript.read", "session.read"};

auto remote_scopes() -> std::vector<std::string> {
  return std::vector<std::string>(std::begin(remote_scopes_all), std::end(remote_scopes_all));
}

} // namespace

// Scenarios 2929 and 2930 for the remote plane. Every arm `tls_listener` routes
// that performs a durable write takes exactly one quiescence lease while the host
// accepts, takes none once it drains, and the refusal moves no row in any user
// table of the migrated schema -- not even the redacted audit row the shared
// dispatch boundary writes, because the refusal is positioned ahead of it.
//
// Reverting any one of the five wirings fails this: the arm's lease count stops
// moving on the accepting half, and its draining call answers OK instead of
// UNAVAILABLE while the silence assertion reports the table it moved.
TEST_CASE("every mutating TLS method takes a quiescence lease and is refused durably silently while draining",
          "[grpc][tls][drain][quiescence][SCN-2929][SCN-2930]") {
  // The seeded console and its linked run belong to `tls-run-owner`, so the artifact
  // arms below exercise the leases rather than the identity authority.
  drain_gate        gate;
  live_tls_harness  harness("tls-run-owner", remote_scopes(), {}, 128U, 8U * 1024U * 1024U, {}, {}, gate.probes());
  tls_clients       clients(harness);
  const std::string content = "leased artifact bytes";

  // --- Accepting: every mutating arm takes exactly one quiescence lease. ---
  //
  // Scenario 2929's "the drain does not report quiesced before the write completes" is
  // measured rather than assumed: the row count is read at lease *release*, so a lease
  // that enclosed the durable write sees the committed run and one dropped before the
  // dispatch would not.
  const auto                runs_before = scalar(harness.database_path, "SELECT count(*) FROM workflow_runs;");
  std::atomic<std::int64_t> runs_at_release{-1};
  gate.on_release(
      [&] { runs_at_release.store(count_rows_unasserted(harness.database_path, "workflow_runs"), std::memory_order_release); });
  REQUIRE(tls_start_run(*clients.runs, "01992000-0000-7000-8000-0000000000b1").ok());
  CHECK(gate.quiescence_granted() == 1);
  const auto released_by = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (gate.outstanding() != 0 && std::chrono::steady_clock::now() < released_by) {
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
  }
  CHECK(gate.outstanding() == 0);
  CHECK(runs_at_release.load(std::memory_order_acquire) == runs_before + 1);
  gate.on_release({});
  // The admission lease is a *different* lease in a *different* place: taken inside
  // `run_service`, at the durable boundary. Its counter moving is what proves the
  // probe is forwarded there rather than called at the frame edge.
  CHECK(gate.admission_granted() == 1);

  // A non-mutating arm takes no quiescence lease: the gate covers durable writes,
  // not traffic.
  {
    ::centurion::v1::GetRunRequest  request;
    ::centurion::v1::GetRunResponse response;
    request.set_run_id(std::string(lineage_run_id));
    grpc::ClientContext context;
    REQUIRE(clients.runs->GetRun(&context, request, &response).ok());
    CHECK(gate.quiescence_granted() == 1);
  }

  ::centurion::v1::ArtifactUpload committed_upload;
  REQUIRE(tls_begin_upload(*clients.artifacts, "01992000-0000-7000-8000-0000000000b2", committed_upload, content).ok());
  CHECK(gate.quiescence_granted() == 2);
  REQUIRE(tls_upload(*clients.artifacts, committed_upload, "01992000-0000-7000-8000-0000000000b3", content).ok());
  CHECK(gate.quiescence_granted() == 3);
  REQUIRE(tls_commit(*clients.artifacts, committed_upload, "01992000-0000-7000-8000-0000000000b4").ok());
  CHECK(gate.quiescence_granted() == 4);

  ::centurion::v1::ArtifactUpload aborted_upload;
  REQUIRE(tls_begin_upload(*clients.artifacts, "01992000-0000-7000-8000-0000000000b5", aborted_upload, content).ok());
  CHECK(gate.quiescence_granted() == 5);
  REQUIRE(tls_abort(*clients.artifacts, aborted_upload, "01992000-0000-7000-8000-0000000000b6").ok());
  CHECK(gate.quiescence_granted() == 6);

  // One upload left open, so the draining upload/commit/abort attempts below name a
  // real target and are refused for the drain rather than for a missing upload.
  ::centurion::v1::ArtifactUpload open_upload;
  REQUIRE(tls_begin_upload(*clients.artifacts, "01992000-0000-7000-8000-0000000000b7", open_upload, content).ok());
  CHECK(gate.quiescence_granted() == 7);
  CHECK(gate.quiescence_refused() == 0);

  // --- Draining: every mutating arm is refused, and the store does not move. ---
  gate.drain();
  const auto before = durable_row_counts(harness.database_path);

  const auto                      refused_start = tls_start_run(*clients.runs, "01992000-0000-7000-8000-0000000000c1");
  ::centurion::v1::ArtifactUpload unused;
  const auto refused_begin  = tls_begin_upload(*clients.artifacts, "01992000-0000-7000-8000-0000000000c2", unused, content);
  const auto refused_upload = tls_upload(*clients.artifacts, open_upload, "01992000-0000-7000-8000-0000000000c3", content);
  const auto refused_commit = tls_commit(*clients.artifacts, open_upload, "01992000-0000-7000-8000-0000000000c4");
  const auto refused_abort  = tls_abort(*clients.artifacts, open_upload, "01992000-0000-7000-8000-0000000000c5");
  for (const auto& status : {refused_start, refused_begin, refused_upload, refused_commit, refused_abort}) {
    INFO(status.error_message());
    CHECK_FALSE(status.ok());
    CHECK(status.error_code() == grpc::StatusCode::UNAVAILABLE);
    CHECK(status.error_message() == "host is draining and is not accepting new durable writes");
  }

  // Refused at the transport arm, ahead of the shared dispatch boundary: no lease was
  // issued, and `run_service` -- where the admission decision lives -- was never
  // reached, so its probe was not even consulted.
  CHECK(gate.quiescence_granted() == 7);
  CHECK(gate.quiescence_refused() == 5);
  CHECK(gate.admission_granted() == 1);
  CHECK(gate.admission_refused() == 0);

  // Durable silence over the whole schema, with no allowance at all: a refusal that
  // wrote even the redacted audit row would fail here by name.
  check_durable_silence(before, durable_row_counts(harness.database_path));

  // A read still answers while draining: the gate refuses durable writes, not the
  // transport.
  {
    ::centurion::v1::GetRunRequest  request;
    ::centurion::v1::GetRunResponse response;
    request.set_run_id(std::string(lineage_run_id));
    grpc::ClientContext context;
    CHECK(clients.runs->GetRun(&context, request, &response).ok());
  }
}

// ADR-0051's positional rule, asserted as a difference rather than asserted as a
// comment: with *only* admission closed, a TLS StartRun still takes its frame-edge
// quiescence lease, is then refused inside `run_service` at the durable boundary,
// and -- because that refusal is behind the shared dispatch boundary -- leaves the
// one redacted audit row that boundary writes. The distinct refusal message is
// what names which of the two positions answered.
//
// Dropping `cfg_.admission_` from the StartRun dispatch fails this: the admission
// counter never moves and the run commits.
TEST_CASE("a TLS new submission takes its admission lease at the durable boundary, not at the frame edge",
          "[grpc][tls][drain][admission][SCN-2930]") {
  drain_gate       gate;
  live_tls_harness harness("tls-run-owner", remote_scopes(), {}, 128U, 8U * 1024U * 1024U, {}, {}, gate.probes());
  tls_clients      clients(harness);

  gate.close_admission_only();
  const auto before = durable_row_counts(harness.database_path);
  const auto status = tls_start_run(*clients.runs, "01992000-0000-7000-8000-0000000000d1");
  INFO(status.error_message());
  CHECK_FALSE(status.ok());
  CHECK(status.error_code() == grpc::StatusCode::UNAVAILABLE);
  // The durable boundary's own refusal, not the transport's: the two messages differ
  // precisely so the position is observable from outside.
  CHECK(status.error_message() == "host is draining and is not accepting new runs");
  CHECK(gate.quiescence_granted() == 1);
  CHECK(gate.admission_refused() == 1);
  CHECK(gate.admission_granted() == 0);

  // Exactly one row moves, and it is the redacted observability record the boundary
  // writes for every call whose outcome it classifies. No run, no event, no ledger
  // admission.
  check_durable_silence(before, durable_row_counts(harness.database_path), {{"rpc_audit_entries", 1}});
}

// Scenario 2932 for the remote plane. A half-wired pair is not a degraded mode: an
// empty probe already means "no host lifecycle", so it cannot also be allowed to
// mean "the other one was forgotten".
//
// Deleting the check in `tls_listener::create` fails this.
TEST_CASE("a half-wired probe pair is refused at TLS listener construction", "[grpc][tls][drain][composition][SCN-2932]") {
  drain_gate       gate;
  live_tls_harness harness;

  const auto compose = [&](lifecycle_probes probes) {
    return cdaemon::tls_listener::create({
        .snapshot_          = &harness.snapshot,
        .database_path_     = harness.database_path,
        .io_executor_       = &harness.io,
        .blocking_executor_ = &harness.blocking,
        .writer_executor_   = &harness.writer,
        .console_engine_    = harness.consoles.get(),
        .admission_         = std::move(probes.admission_),
        .quiescence_        = std::move(probes.quiescence_),
    });
  };

  auto admission_only = compose({.admission_ = gate.admission(), .quiescence_ = {}});
  REQUIRE_FALSE(admission_only.has_value());
  CHECK(admission_only.error() == "tls listener requires both host lifecycle probes or neither");

  auto quiescence_only = compose({.admission_ = {}, .quiescence_ = gate.quiescence()});
  REQUIRE_FALSE(quiescence_only.has_value());
  CHECK(quiescence_only.error() == "tls listener requires both host lifecycle probes or neither");

  auto both = compose(gate.probes());
  REQUIRE(both.has_value());
  (*both)->shutdown();
}

// Scenario 2933 for the remote plane: the fields exist, they default to empty, and
// an empty pair permits everything exactly as the shipped listener did before they
// were added. Nothing an unprobed composition does changes because the fields are
// there.
TEST_CASE("a TLS composition that sets no probe admits and permits everything, exactly as before",
          "[grpc][tls][drain][composition][SCN-2933]") {
  const cdaemon::tls_listener::config defaults{};
  CHECK_FALSE(static_cast<bool>(defaults.admission_));
  CHECK_FALSE(static_cast<bool>(defaults.quiescence_));

  live_tls_harness harness("tls-run-owner", remote_scopes());
  tls_clients      clients(harness);
  REQUIRE(tls_start_run(*clients.runs, "01992000-0000-7000-8000-0000000000e1").ok());
  ::centurion::v1::ArtifactUpload upload;
  const auto begun = tls_begin_upload(*clients.artifacts, "01992000-0000-7000-8000-0000000000e2", upload, "unprobed");
  INFO(begun.error_message());
  REQUIRE(begun.ok());
  REQUIRE(tls_upload(*clients.artifacts, upload, "01992000-0000-7000-8000-0000000000e3", "unprobed").ok());
  REQUIRE(tls_commit(*clients.artifacts, upload, "01992000-0000-7000-8000-0000000000e4").ok());
}
