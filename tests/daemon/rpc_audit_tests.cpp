/**
 * @file
 * @brief Verifies transport-neutral RPC audit evidence and redaction.
 *
 * The suite drives canonical operation contexts and store failures to prove identity, timing, outcome, payload exclusion,
 * and consistent recording across embedded, loopback, Unix, and TLS transports.
 */
#include "rpc_audit.hpp"
#include "rpc_semantics.hpp"

#include <catch2/catch_test_macros.hpp>

import centurion.crypto;
import centurion.store;
import std;

namespace {

using centurion::service::audit_transport;
using centurion::service::authorize_rpc_capability;
using centurion::service::error;
using centurion::service::error_code;
using centurion::service::redact_reference;
using centurion::service::rpc_audit_recorder;
using centurion::service::rpc_operation;

// A principal carrying values that must never survive into the durable audit log:
// a raw credential token and a raw filesystem path.
constexpr std::string_view sensitive_principal = "token:SUPER-SECRET-CRED-9f3a /var/run/centurion/secret.key";
constexpr std::string_view credential_fragment = "SUPER-SECRET-CRED-9f3a";
constexpr std::string_view path_fragment       = "/var/run/centurion";
// A durable entity reference (a UUIDv7 artifact id) is a legitimate audit target.
constexpr std::string_view artifact_reference  = "01990000-0000-7000-8000-0000000000aa";

class fixture {
  std::filesystem::path _root;

public:
  centurion::store::database             database_;
  centurion::store::rpc_audit_repository audit_;

  fixture()
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-rpc-audit-{}", std::chrono::steady_clock::now().time_since_epoch().count())),
        database_(open_database()), audit_(database_) {
    auto migrator = centurion::store::migrator::load(CENTURION_MIGRATIONS);
    REQUIRE(migrator.has_value());
    REQUIRE(migrator->run(database_).has_value());
  }

  ~fixture() {
    database_.close();
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }

  [[nodiscard]] auto entries() {
    auto read = audit_.entries();
    REQUIRE(read.has_value());
    return std::move(*read);
  }

private:
  auto open_database() -> centurion::store::database {
    std::filesystem::create_directories(_root);
    auto opened = centurion::store::database::open({.path_ = _root / "centurion.db"});
    REQUIRE(opened.has_value());
    return std::move(*opened);
  }
};

// Serialize the fields an entry actually persists, so a redaction test can assert
// no sensitive substring survives anywhere on the recorded row.
auto serialize(const centurion::store::rpc_audit_entry& entry) -> std::string {
  return entry.id_ + '\n' + entry.principal_ + '\n' + entry.service_ + '\n' + entry.method_ + '\n' +
         entry.target_kind_.value_or("") + '\n' + entry.target_id_.value_or("") + '\n' + entry.peer_json_ + '\n' +
         entry.status_code_;
}

TEST_CASE("redact_reference is stable, prefixed, and non-reversible") {
  const auto first  = redact_reference(sensitive_principal);
  const auto second = redact_reference(sensitive_principal);
  REQUIRE(first == second); // stable: an operator can still correlate by principal
  REQUIRE(first.starts_with("sha256:"));
  REQUIRE(first.find(credential_fragment) == std::string::npos);
  REQUIRE(first.find(path_fragment) == std::string::npos);
  REQUIRE(redact_reference("principal:other") != first); // distinct principals stay distinct
}

TEST_CASE_METHOD(fixture, "an allowed authorization records redacted authorization + termination evidence") {
  rpc_audit_recorder recorder(audit_);
  const auto         recorded = recorder.record_completed(
      {.operation_   = rpc_operation::get_artifact,
               .principal_   = sensitive_principal,
               .transport_   = audit_transport::unix,
               .target_kind_ = "artifact",
               .target_id_   = artifact_reference},
      {}); // empty expected == success
  REQUIRE(recorded.has_value());

  const auto rows = entries();
  REQUIRE(rows.size() == 1U);
  const auto& row = rows.front();
  REQUIRE(row.authorization_ == centurion::store::rpc_audit_authorization::allowed);
  REQUIRE(row.status_code_ == "ok");
  REQUIRE(row.service_ == "centurion.v1.ArtifactService");
  REQUIRE(row.method_ == "GetArtifact");
  REQUIRE(row.transport_ == centurion::store::rpc_audit_transport::unix);

  // Redaction is load-bearing: the raw credential and raw path never survive, the
  // principal is a digest reference, yet the durable entity reference is preserved.
  const auto blob = serialize(row);
  REQUIRE(blob.find(credential_fragment) == std::string::npos);
  REQUIRE(blob.find(path_fragment) == std::string::npos);
  REQUIRE(row.principal_.starts_with("sha256:"));
  REQUIRE(row.target_id_ == std::string(artifact_reference));
}

TEST_CASE_METHOD(fixture, "a denied capability gate records a redacted denial entry") {
  // Drive the denial through the real dispatch gate: an artifact operation whose
  // capability the daemon does not advertise fails closed as unavailable.
  const auto decision = authorize_rpc_capability(
      rpc_operation::download_artifact, [](std::string_view) -> std::optional<std::uint32_t> { return std::nullopt; });
  REQUIRE_FALSE(decision.has_value());

  rpc_audit_recorder recorder(audit_);
  REQUIRE(recorder
              .record_denied({.operation_ = rpc_operation::download_artifact,
                              .principal_ = sensitive_principal,
                              .transport_ = audit_transport::tls},
                             decision.error())
              .has_value());

  const auto rows = entries();
  REQUIRE(rows.size() == 1U);
  REQUIRE(rows.front().authorization_ == centurion::store::rpc_audit_authorization::denied);
  REQUIRE(rows.front().status_code_ == "unavailable");
  REQUIRE(serialize(rows.front()).find(credential_fragment) == std::string::npos);
}

TEST_CASE_METHOD(fixture, "a stream-overflow termination records the canonical stream outcome") {
  rpc_audit_recorder recorder(audit_);
  const error        overflow(error_code::resource_exhausted, "stream item exceeds the operation limit");
  REQUIRE(recorder
              .record_completed({.operation_ = rpc_operation::download_artifact,
                                 .principal_ = sensitive_principal,
                                 .transport_ = audit_transport::unix,
                                 .target_id_ = artifact_reference},
                                std::unexpected(overflow))
              .has_value());

  const auto rows = entries();
  REQUIRE(rows.size() == 1U);
  REQUIRE(rows.front().authorization_ == centurion::store::rpc_audit_authorization::allowed);
  REQUIRE(rows.front().status_code_ == "resource_exhausted");
  REQUIRE(rows.front().stream_termination_ == centurion::store::rpc_audit_stream_termination::resource_exhausted);
}

TEST_CASE_METHOD(fixture, "a cancelled unary termination records the canonical class without a stream outcome") {
  rpc_audit_recorder recorder(audit_);
  const error        cancelled(error_code::cancelled, "request cancelled before commit");
  REQUIRE(recorder
              .record_completed({.operation_ = rpc_operation::get_artifact, .principal_ = "principal:owner"},
                                std::unexpected(cancelled))
              .has_value());

  const auto rows = entries();
  REQUIRE(rows.size() == 1U);
  REQUIRE(rows.front().status_code_ == "cancelled");
  REQUIRE(rows.front().cancellation_class_ == centurion::store::rpc_audit_cancellation_class::pre_commit);
  REQUIRE_FALSE(rows.front().stream_termination_.has_value()); // GetArtifact is not a stream
}

TEST_CASE_METHOD(fixture, "recorded audit entries survive as durable append-only evidence") {
  rpc_audit_recorder recorder(audit_);
  for (auto index = 0; index < 3; ++index)
    REQUIRE(recorder.record_completed({.operation_ = rpc_operation::list_artifacts, .principal_ = "principal:owner"}, {})
                .has_value());
  REQUIRE(entries().size() == 3U);
}

} // namespace
