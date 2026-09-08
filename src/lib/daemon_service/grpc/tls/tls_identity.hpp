/**
 * @file
 * @brief Declares TLS material digests and authenticated-principal resolution.
 *
 * The TLS listener uses this private seam to prove restart-bound certificates and map peers through the shared
 * service-plane policy before invoking application services.
 * @see tls_listener.hpp
 * @see centurion.config:service_plane
 */
#pragma once

#include <optional>
#include <string>
#include <string_view>

// This header is deliberately free of gRPC, Protocol Buffer, and
// `centurion.config` module types so it can be included from module units,
// plain translation units, and test harnesses alike (gRPC/Protobuf headers
// cannot compile inside a C++ module unit on the pinned toolchain — see
// ../../CMakeLists.txt). It declares the transport-free identity core of the
// remote TLS/TCP `RunService` listener (ADR-0032 "Transport parity, identity,
// and secure configuration", task 5293): the exact leaf-fingerprint → principal
// mapping that decides admission, and the redacted audit descriptor. The
// implementation (tls_identity.cpp) imports `centurion.crypto` and
// `centurion.config` to realize it.
//
// The config types are only forward-declared here (references and pointers to
// incomplete types are legal in declarations); the implementation TU imports the
// module for their definitions. Keeping the seam gRPC-free lets scenario 1968's
// fail-closed identity properties be proven deterministically without a live TLS
// handshake.

namespace centurion::config {
struct service_plane_snapshot;
struct certificate_principal;
} // namespace centurion::config

namespace centurion::daemon {

/**
 * @brief Canonical lowercase SHA-256 of a presented leaf certificate's DER encoding.
 *
 * The peer leaf is delivered by gRPC in PEM form; this strips the
 * `-----BEGIN CERTIFICATE-----`/`-----END CERTIFICATE-----` framing, base64-decodes
 * the body to the raw DER bytes, and hashes those bytes through
 * `centurion::crypto::sha256_hex` (ADR-0024, no new crypto dependency). The result
 * is byte-for-byte comparable with the configured `certificate_principal::fingerprint_`.
 *
 * @param leaf_pem PEM text of the peer's leaf certificate (may be empty/malformed).
 * @return 64 lowercase hex characters, or an empty string when @p leaf_pem is
 *         absent or does not decode — an absent fingerprint never matches, so an
 *         absent or malformed certificate fails closed.
 */
[[nodiscard]] auto leaf_der_fingerprint(std::string_view leaf_pem) -> std::string;

/**
 * @brief Resolve a presented leaf certificate to exactly one configured principal, or fail closed.
 *
 * Computes the leaf DER fingerprint and looks it up by exact byte-for-byte text
 * through `config::find_certificate_principal`. Subject names, issuer text, CA
 * membership, and partial or normalized (case-folded/prefix) fingerprints do not
 * select a principal: only an exact fingerprint entry does. An absent, malformed,
 * or unmapped certificate returns `nullptr` — the authentication rejection that
 * must happen before any domain mutation.
 *
 * @param snapshot Frozen service-plane snapshot carrying the exact fingerprint authority map.
 * @param leaf_pem PEM text of the peer's leaf certificate.
 * @return The single matching authority, or `nullptr` (fail closed).
 */
[[nodiscard]] auto authenticate_leaf(const config::service_plane_snapshot& snapshot, std::string_view leaf_pem)
    -> const config::certificate_principal*;

/**
 * @brief Redacted version digests of the remote TLS material, for audit/effective-config.
 *
 * Certificate and key *bytes* never enter SQLite or logs (ADR-0032); only these
 * per-reference version digests may be retained. Each field is the lowercase
 * SHA-256 of the referenced file's contents, or empty when the reference is
 * absent/unreadable. No raw PEM or key byte is ever carried on this descriptor.
 */
struct remote_material_digest {
  std::string trust_roots_; /**< SHA-256 version digest of the trust-root file, or empty. */
  std::string certificate_; /**< SHA-256 version digest of the server leaf-chain file, or empty. */
  std::string private_key_; /**< SHA-256 version digest of the server private-key file, or empty. */
};

/**
 * @brief Compute the redacted material digests for the snapshot's remote references.
 * @param snapshot Frozen service-plane snapshot.
 * @return Version digests only; never the referenced bytes.
 */
[[nodiscard]] auto describe_remote_material(const config::service_plane_snapshot& snapshot) -> remote_material_digest;

} // namespace centurion::daemon
