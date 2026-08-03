/**
 * @file
 * @brief Defines the restart-bound Unix and mutual-TLS service-plane policy.
 *
 * This partition models listener identities, certificate principals, resource ceilings, and structured launcher
 * projections consumed by daemon configuration and gRPC listener composition.
 * @see centurion.config
 * @see centurion.daemon.grpc_runtime
 */
export module centurion.config:service_plane;

import :error;

import std;

namespace centurion::config {

/** @brief Exact authority assigned to one authenticated certificate leaf. */
export struct certificate_principal {
  std::string              fingerprint_; /**< Canonical lowercase SHA-256 digest of the leaf DER bytes. */
  std::string              principal_;   /**< Stable authenticated principal identifier. */
  std::vector<std::string> scopes_;      /**< Exact method/target scopes granted to the principal. */
};

/** @brief Owner-only Unix listener policy frozen for one daemon process. */
export struct unix_service_listener {
  bool                     enabled_{true};                /**< Whether the local Unix listener is admitted. */
  std::filesystem::path    socket_;                       /**< Instance-specific socket beneath an owner-only directory. */
  std::string              principal_{"local-owner"};     /**< Explicit principal assigned to the local owner. */
  std::vector<std::string> scopes_{"centurion.local.v1"}; /**< Explicit local authority, interpreted per method. */
};

/** @brief Optional TLS 1.3 mutual-authentication listener policy. */
export struct remote_service_listener {
  bool                               enabled_{false}; /**< Remote admission is disabled unless the complete policy validates. */
  std::string                        bind_;           /**< Explicit TCP bind in `host:port` or `[ipv6]:port` form. */
  std::filesystem::path              trust_roots_;    /**< Real readable client trust-root file. */
  std::filesystem::path              certificate_;    /**< Real readable server leaf-chain file. */
  std::filesystem::path              private_key_;    /**< Real owner-only server private-key file. */
  std::vector<certificate_principal> principals_;     /**< Exact leaf-fingerprint authority map. */
};

/**
 * @brief Complete bounded service-plane resource policy.
 *
 * Defaults are deliberately finite and match the delivered artifact contract:
 * 256 KiB chunks within a 64 MiB object ceiling. Validation applies independent
 * hard ceilings and cross-field relationships before a snapshot is returned.
 */
export struct service_plane_limits {
  std::size_t               unary_request_bytes_{1U * 1024U * 1024U};   /**< Maximum unary request bytes. */
  std::size_t               unary_response_bytes_{4U * 1024U * 1024U};  /**< Maximum unary response bytes. */
  std::size_t               stream_message_bytes_{1U * 1024U * 1024U};  /**< Maximum one stream message. */
  std::size_t               subscriber_items_{128U};                    /**< Per-subscriber queued item ceiling. */
  std::size_t               subscriber_bytes_{8U * 1024U * 1024U};      /**< Per-subscriber queued serialized bytes. */
  std::chrono::milliseconds keepalive_interval_{15'000};                /**< Non-mutating stream keepalive interval. */
  std::chrono::milliseconds default_deadline_{30'000};                  /**< Default RPC deadline. */
  std::chrono::milliseconds maximum_deadline_{300'000};                 /**< Maximum accepted RPC deadline. */
  std::size_t               artifact_chunk_bytes_{256U * 1024U};        /**< Exact artifact chunk ceiling. */
  std::uint64_t             artifact_total_bytes_{64U * 1024U * 1024U}; /**< Maximum published object bytes. */
  std::size_t               staging_uploads_{32U};                      /**< Concurrent durable staging-record ceiling. */
  std::chrono::milliseconds staging_ttl_{86'400'000};                   /**< Staging expiry after 24 hours. */
  std::chrono::milliseconds handshake_timeout_{10'000};                 /**< TLS/local handshake timeout. */
  std::size_t               connections_{128U};                         /**< Concurrent accepted-connection ceiling. */
  std::size_t               concurrent_rpcs_{256U};                     /**< Concurrent active RPC ceiling. */
  std::chrono::milliseconds shutdown_drain_{10'000};                    /**< Controlled-restart drain deadline. */
};

/** @brief Immutable-by-convention restart snapshot assembled before readiness. */
export struct service_plane_snapshot {
  std::uint32_t           schema_version_{1U}; /**< Closed configuration grammar version. */
  unix_service_listener   local_;              /**< Local owner-only Unix listener policy. */
  remote_service_listener remote_;             /**< Optional complete TLS/TCP listener policy. */
  service_plane_limits    limits_;             /**< Frozen transport and resource ceilings. */
};

/** @brief One literal read-only file mount for a launcher implementation. */
export struct launcher_file_mount {
  std::filesystem::path source_;          /**< Host path passed literally to the launcher API. */
  std::filesystem::path target_;          /**< Process/container path passed literally to the launcher API. */
  bool                  read_only_{true}; /**< The projection never grants writes to configuration or TLS material. */
};

/** @brief One literal environment binding; neither field is shell syntax. */
export struct launcher_environment_binding {
  std::string name_;  /**< Fixed environment name. */
  std::string value_; /**< Literal value, including whitespace and option-like text. */
};

/**
 * @brief Structured launcher projection with no command-string representation.
 *
 * Consumers pass the fields directly to an argv/environment/mount API. The
 * type deliberately has no shell-rendering helper, so delimiters, Unicode,
 * whitespace, dollar signs, and option-like values cannot acquire syntax.
 */
export struct service_plane_launcher_projection {
  std::vector<launcher_file_mount>          files_;       /**< Exact read-only configuration and secret-reference mounts. */
  std::vector<launcher_environment_binding> environment_; /**< Exact fixed-name process environment. */
};

/**
 * @brief Load, validate, and freeze one restart-bound service-plane snapshot.
 *
 * An absent file selects safe Unix defaults and creates the default runtime
 * directory owner-only. A present file uses the closed version-1 JSON grammar.
 * Unknown/duplicate keys, inconsistent bounds, unsafe socket directories,
 * incomplete remote policy, symlinked/unreadable references, and noncanonical
 * fingerprint authority fail startup instead of falling back.
 *
 * @param config_file Closed service-plane JSON file; absence selects defaults.
 * @param runtime_directory Owner-only directory containing the default Unix socket.
 * @return Frozen snapshot, or a classified startup configuration error.
 */
export auto load_service_plane_snapshot(const std::filesystem::path& config_file, const std::filesystem::path& runtime_directory)
    -> std::expected<service_plane_snapshot, error>;

/**
 * @brief Resolve an authenticated leaf fingerprint by exact byte-for-byte text.
 * @param snapshot Frozen service-plane snapshot.
 * @param fingerprint Canonical digest emitted by the TLS adapter.
 * @return Matching authority, or `nullptr`; no case-folding, punctuation removal, prefix, subject, or issuer matching occurs.
 */
export [[nodiscard]] auto find_certificate_principal(const service_plane_snapshot& snapshot,
                                                     std::string_view fingerprint) noexcept -> const certificate_principal*;

/**
 * @brief Project validated service policy into literal launcher fields.
 * @param snapshot Frozen service-plane snapshot.
 * @param config_file Exact host and process path of the closed JSON file.
 * @return Structured environment and read-only-file records with no shell evaluation step.
 */
export auto project_service_plane_launcher(const service_plane_snapshot& snapshot, const std::filesystem::path& config_file)
    -> service_plane_launcher_projection;

} // namespace centurion::config
