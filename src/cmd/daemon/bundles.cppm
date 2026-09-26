/**
 * @file
 * @brief Startup installation of workflow bundles from a configured directory (ADR-0055).
 *
 * `store::bundle_repository::install` is a host-process capability and no RPC
 * writes a bundle (ADR-0047). This module is the stock daemon's host step: it
 * reads the directory named by the `bundles_dir` configuration key, validates
 * each bundle's closed manifest, and installs and publishes it before the
 * daemon serves.
 *
 * Every fallible boundary returns `std::expected`; no exception crosses this
 * module. A failure names the bundle directory that caused it, because the
 * caller aborts startup on one and an unnamed diagnostic would leave an
 * operator diffing a catalog against a directory listing.
 */
export module centurion.daemon.bundles;

import std;
import centurion.store;

export namespace centurion::daemon {

/** @brief Why a bundle directory could not be installed. */
enum class bundle_load_failure : std::uint8_t {
  unreadable, /**< The directory, a manifest, or an entry file could not be read. */
  malformed,  /**< A manifest is not JSON, or violates the closed manifest schema. */
  install,    /**< The repository refused the installation, including a redefinition. */
  publish,    /**< The bundle installed but could not be published as its name's selection. */
};

/**
 * @brief One classified failure, naming the bundle it came from.
 *
 * `bundle_` is the manifest directory's name when one bundle caused the
 * failure, and empty when the failure is about the bundle directory itself.
 */
struct bundle_load_error {
  bundle_load_failure kind_{};  /**< Stable classification. */
  std::string         bundle_;  /**< Bundle directory name, or empty for a directory-level failure. */
  std::string         message_; /**< Diagnostic naming what was wrong. */

  /** @brief Render the failure as one line, naming the bundle when there is one. @return Diagnostic text. */
  [[nodiscard]] auto text() const -> std::string;
};

/**
 * @brief One bundle's validated manifest, with both digests computed by the host.
 *
 * A manifest never states a digest (ADR-0055): a stated digest can be the wrong
 * one, and a wrong digest makes two different bundles look identical to the
 * idempotence check.
 */
struct bundle_manifest {
  std::string              name_;                  /**< Bundle name a caller starts. */
  std::uint64_t            version_{};             /**< Monotonic version within the name; greater than zero. */
  std::string              entry_;                 /**< Lua entry file, relative to the bundle directory. */
  std::string              source_;                /**< The entry file's exact bytes. */
  std::string              source_sha256_;         /**< Digest of `source_`, computed here. */
  std::string              lua_version_;           /**< Compatible Lua runtime version. */
  std::string              engine_version_;        /**< Compatible Centurion replay version. */
  std::string              input_contract_json_;   /**< Declared input contract as canonical JSON text. */
  std::string              input_contract_sha256_; /**< Digest of `input_contract_json_`, computed here. */
  std::vector<std::string> authorized_principals_; /**< Exactly the principals allowed to start it; empty is inert. */
  std::vector<std::string> capabilities_;          /**< Capabilities its runs are granted, sorted and unique (ADR-0068). */
};

/** @brief What one installed bundle reports to the startup log and the readiness line. */
struct installed_bundle_report {
  std::string qualified_name_; /**< Canonical `name@version` selector. */
  std::string source_sha256_;  /**< Digest of the installed Lua source. */
  bool        reinstalled_{};  /**< True when an identical bundle was already installed. */
};

/**
 * @brief Validate one bundle manifest against the closed schema.
 *
 * Exposed for test; `install_bundles` calls it per directory. Unknown keys are
 * refused rather than ignored, matching the daemon's own configuration schema.
 * The two digest fields of the result are left empty — the caller fills them
 * once it has read the entry file.
 * @param text Manifest JSON.
 * @return The validated manifest, or the classified failure.
 */
[[nodiscard]] auto parse_bundle_manifest(std::string_view text) -> std::expected<bundle_manifest, bundle_load_error>;

/**
 * @brief Install and publish every bundle under a configured directory.
 *
 * Each immediate subdirectory holding a `bundle.json` is one bundle. An empty
 * `directory` installs nothing and succeeds: a daemon configured with no bundle
 * directory keeps its previous behaviour.
 *
 * Installation is idempotent on the whole frozen tuple (ADR-0047), so a restart
 * over an unchanged directory reinstalls nothing; an edited workflow whose
 * version was not bumped is refused as a redefinition rather than silently
 * serving the previously installed source.
 * @param directory Configured bundle directory; empty installs nothing.
 * @param database_path SQLite database the daemon is about to serve.
 * @param installed_at Installation time recorded for a new bundle.
 * @return One report per installed bundle, ordered by directory name, or the first failure.
 */
[[nodiscard]] auto install_bundles(const std::filesystem::path& directory, const std::filesystem::path& database_path,
                                   store::timestamp installed_at)
    -> std::expected<std::vector<installed_bundle_report>, bundle_load_error>;

} // namespace centurion::daemon
