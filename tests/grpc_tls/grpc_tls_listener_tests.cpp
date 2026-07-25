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
// faithfully, without a bespoke test PKI. The one property that needs a live mTLS
// handshake — that the listener's per-call handler wires a resolved principal into
// the shared `dispatch_*` boundary — is the same wiring the Unix listener exercises
// end-to-end in scenario 1967 and is structurally identical here.

#include "tls_identity.hpp"
#include "tls_listener.hpp"

#include <catch2/catch_test_macros.hpp>

import centurion.async;
import centurion.config;
import centurion.crypto;

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace {

namespace casync  = centurion::async;
namespace ccfg    = centurion::config;
namespace ccrypto = centurion::crypto;
namespace cdaemon = centurion::daemon;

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

auto uppercased(std::string_view value) -> std::string {
  std::string result(value);
  std::ranges::transform(result, result.begin(), [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
  return result;
}

auto principal(std::string fingerprint, std::string name) -> ccfg::certificate_principal {
  return ccfg::certificate_principal{
      .fingerprint_ = std::move(fingerprint), .principal_ = std::move(name), .scopes_ = {"centurion.remote.v1"}};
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

} // namespace

TEST_CASE("tls identity authenticates a mapped leaf to its exact principal and scopes", "[grpc][tls][identity][happy]") {
  const std::string leaf_der = "leaf-A-der-bytes";
  const auto        leaf_fp  = der_fingerprint(leaf_der);
  auto              snapshot = enabled_snapshot({principal(leaf_fp, "svc-a")});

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
