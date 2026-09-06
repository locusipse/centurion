/**
 * @file
 * @brief Implements mutual-TLS certificate identity and material verification.
 *
 * Peer certificates and configured key material are reduced to exact fingerprints and mapped to closed principal and
 * scope records before remote RPC dispatch is authorized.
 * @see tls_identity.hpp
 * @see centurion.config:service_plane
 */
#include "tls_identity.hpp"

#include <fstream>
#include <ios>
#include <iterator>
#include <string>
#include <string_view>

import centurion.config;
import centurion.crypto;

// Plain (non-module) translation unit. It owns the transport-free identity core
// of the remote TLS/TCP listener and is gRPC-/Protobuf-free on purpose, so it
// imports `centurion.config` (for the frozen snapshot and the exact
// fingerprint→principal lookup) and `centurion.crypto` (for base64 PEM decoding
// and the SHA-256 leaf DER fingerprint). It owns no workflow transition,
// request-ledger decision, or persistence projection — it only decides identity.

namespace centurion::daemon {

namespace {

namespace ccfg    = centurion::config;
namespace ccrypto = centurion::crypto;

constexpr std::string_view pem_begin = "-----BEGIN CERTIFICATE-----";
constexpr std::string_view pem_end   = "-----END CERTIFICATE-----";

/** @brief Extract the base64 body of the first PEM certificate block, or empty when absent/malformed. */
auto pem_certificate_body(std::string_view leaf_pem) -> std::string_view {
  const auto begin = leaf_pem.find(pem_begin);
  if (begin == std::string_view::npos) {
    return {};
  }
  const auto body_start = begin + pem_begin.size();
  const auto end        = leaf_pem.find(pem_end, body_start);
  if (end == std::string_view::npos) {
    return {};
  }
  return leaf_pem.substr(body_start, end - body_start);
}

/** @brief Read a file's contents, or `std::nullopt` when absent/unreadable. No bytes are logged. */
auto read_reference(const std::filesystem::path& path) -> std::optional<std::string> {
  if (path.empty()) {
    return std::nullopt;
  }
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    return std::nullopt;
  }
  return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

} // namespace

auto leaf_der_fingerprint(std::string_view leaf_pem) -> std::string {
  const auto body = pem_certificate_body(leaf_pem);
  if (body.empty()) {
    return {}; // absent or malformed PEM: fail closed
  }
  const auto der = ccrypto::base64_decode(body);
  if (der.empty()) {
    return {}; // undecodable body: fail closed
  }
  return ccrypto::sha256_hex(der);
}

auto authenticate_leaf(const ccfg::service_plane_snapshot& snapshot, std::string_view leaf_pem)
    -> const ccfg::certificate_principal* {
  const auto fingerprint = leaf_der_fingerprint(leaf_pem);
  if (fingerprint.empty()) {
    return nullptr; // no fingerprint: absent/malformed certificate fails closed
  }
  // Exact byte-for-byte lookup only. Subject, issuer, CA membership, and
  // partial/normalized fingerprints never reach a principal.
  return ccfg::find_certificate_principal(snapshot, fingerprint);
}

auto describe_remote_material(const ccfg::service_plane_snapshot& snapshot) -> remote_material_digest {
  const auto digest = [](const std::filesystem::path& path) -> std::string {
    const auto contents = read_reference(path);
    return contents ? ccrypto::sha256_hex(*contents) : std::string{};
  };
  return remote_material_digest{
      .trust_roots_ = digest(snapshot.remote_.trust_roots_),
      .certificate_ = digest(snapshot.remote_.certificate_),
      .private_key_ = digest(snapshot.remote_.private_key_),
  };
}

} // namespace centurion::daemon
