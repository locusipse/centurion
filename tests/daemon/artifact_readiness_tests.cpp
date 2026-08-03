/**
 * @file
 * @brief Verifies artifact-root startup readiness and containment checks.
 *
 * The suite supplies safe and hostile filesystem layouts to `artifact_readiness`, proving canonical roots, permissions,
 * separation, and failure redaction before artifact capability publication.
 */
#include "artifact_readiness.hpp"

#include <catch2/catch_test_macros.hpp>
#include <sys/stat.h>

import std;

namespace {

using centurion::service::advertise_artifact_capability;
using centurion::service::artifact_capability_probe;
using centurion::service::artifact_download_capability;
using centurion::service::artifact_metadata_capability;
using centurion::service::artifact_upload_capability;
using centurion::service::ensure_artifact_root;
using centurion::service::verify_artifact_roots;

// Scoped process umask override so the fixed-mode creation guarantee can be tested
// under the most permissive umask (0000) that would otherwise mint a 0777 directory.
class scoped_umask {
  ::mode_t _previous;

public:
  explicit scoped_umask(::mode_t mask) : _previous(::umask(mask)) {
  }
  ~scoped_umask() {
    ::umask(_previous);
  }
};

class temp_dir {
  std::filesystem::path _root;

public:
  temp_dir()
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-artifact-readiness-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root);
  }
  ~temp_dir() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }
  [[nodiscard]] auto path() const -> const std::filesystem::path& {
    return _root;
  }
};

void create_owner_directory(const std::filesystem::path& path) {
  std::filesystem::create_directories(path);
  std::filesystem::permissions(path, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
}

TEST_CASE("advertise_artifact_capability answers only the three artifact keys") {
  REQUIRE(advertise_artifact_capability(artifact_metadata_capability, true) == std::optional<std::uint32_t>{1U});
  REQUIRE(advertise_artifact_capability(artifact_download_capability, true) == std::optional<std::uint32_t>{1U});
  REQUIRE(advertise_artifact_capability(artifact_upload_capability, true) == std::optional<std::uint32_t>{1U});
  // An unmet precondition fails closed (nullopt) so the dispatch gate refuses the call.
  REQUIRE(advertise_artifact_capability(artifact_metadata_capability, false) == std::nullopt);
  // A non-artifact key is never claimed here.
  REQUIRE(advertise_artifact_capability("centurion.console", true) == std::nullopt);
}

TEST_CASE("verify_artifact_roots accepts real directories and an absent root") {
  temp_dir   root;
  const auto staging   = root.path() / "staging";
  const auto published = root.path() / "published";
  create_owner_directory(staging);
  create_owner_directory(published);
  REQUIRE(verify_artifact_roots(staging, published).ok_);
  // An absent root is acceptable: the daemon creates it owner-only on demand.
  REQUIRE(verify_artifact_roots(root.path() / "absent-staging", published).ok_);
}

TEST_CASE("verify_artifact_roots fails closed on a symlinked root") {
  temp_dir   root;
  const auto real      = root.path() / "elsewhere";
  const auto published = root.path() / "published";
  create_owner_directory(real);
  create_owner_directory(published);
  const auto      staging = root.path() / "staging";
  std::error_code ec;
  std::filesystem::create_directory_symlink(real, staging, ec);
  REQUIRE_FALSE(ec);
  const auto check = verify_artifact_roots(staging, published);
  REQUIRE_FALSE(check.ok_);
  REQUIRE(check.reason_.find("symlink") != std::string::npos);
}

TEST_CASE("verify_artifact_roots fails closed on a non-directory root") {
  temp_dir   root;
  const auto published = root.path() / "published";
  create_owner_directory(published);
  const auto staging = root.path() / "staging";
  {
    std::ofstream file(staging);
    file << "not a directory";
  }
  const auto check = verify_artifact_roots(staging, published);
  REQUIRE_FALSE(check.ok_);
  REQUIRE(check.reason_.find("not a directory") != std::string::npos);
}

TEST_CASE("verify_artifact_roots fails closed on any group or world permission") {
  temp_dir   root;
  const auto staging   = root.path() / "staging";
  const auto published = root.path() / "published";
  create_owner_directory(staging);
  create_owner_directory(published);
  std::filesystem::permissions(staging, std::filesystem::perms::group_read, std::filesystem::perm_options::add);
  const auto check = verify_artifact_roots(staging, published);
  REQUIRE_FALSE(check.ok_);
  REQUIRE(check.reason_.find("owner-only") != std::string::npos);
}

TEST_CASE("verify_artifact_roots requires owner read write and execute access") {
  temp_dir   root;
  const auto staging   = root.path() / "staging";
  const auto published = root.path() / "published";
  create_owner_directory(staging);
  create_owner_directory(published);
  std::filesystem::permissions(staging, std::filesystem::perms::owner_write, std::filesystem::perm_options::remove);
  const auto check = verify_artifact_roots(staging, published);
  REQUIRE_FALSE(check.ok_);
  REQUIRE(check.reason_.find("owner-only") != std::string::npos);
}

TEST_CASE("ensure_artifact_root creates an owner-only root even under a permissive umask") {
  namespace fs = std::filesystem;
  temp_dir     root;
  scoped_umask permissive(0);
  const auto   staging   = root.path() / "nested" / "staging";
  const auto   published = root.path() / "nested" / "published";
  REQUIRE(ensure_artifact_root(staging) == std::nullopt);
  REQUIRE(ensure_artifact_root(published) == std::nullopt);

  // A freshly created root is exactly owner rwx (0700), never the umask-default 0777,
  // so it carries no group or world bits and passes readiness on the very first boot.
  const auto staging_perms = fs::status(staging).permissions();
  CHECK(staging_perms == fs::perms::owner_all);
  CHECK((staging_perms & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
  // The created intermediate ancestor is owner-only too.
  CHECK((fs::status(root.path() / "nested").permissions() & (fs::perms::group_write | fs::perms::others_write)) ==
        fs::perms::none);
  CHECK(verify_artifact_roots(staging, published).ok_);
}

TEST_CASE("ensure_artifact_root leaves a pre-existing unsafe root for verify to fail closed") {
  namespace fs = std::filesystem;
  temp_dir   root;
  const auto staging   = root.path() / "staging";
  const auto published = root.path() / "published";
  create_owner_directory(staging);
  create_owner_directory(published);
  // A pre-existing group/world-writable root must not be silently "fixed" by creation;
  // create-then-verify must still fail closed on the very first boot under any umask.
  fs::permissions(staging, fs::perms::others_write, fs::perm_options::add);
  scoped_umask permissive(0);
  REQUIRE(ensure_artifact_root(staging) == std::nullopt);
  REQUIRE(ensure_artifact_root(published) == std::nullopt);
  // Creation left the unsafe root untouched, so verify catches it.
  CHECK((fs::status(staging).permissions() & fs::perms::others_write) != fs::perms::none);
  const auto check = verify_artifact_roots(staging, published);
  REQUIRE_FALSE(check.ok_);
  CHECK(check.reason_.find("owner-only") != std::string::npos);
}

TEST_CASE("artifact_capability_probe advertises ready roots and fails an unsafe root closed") {
  temp_dir   root;
  const auto staging   = root.path() / "staging";
  const auto published = root.path() / "published";
  create_owner_directory(staging);
  create_owner_directory(published);

  const auto ready_probe = artifact_capability_probe(staging, published);
  REQUIRE(ready_probe(artifact_metadata_capability) == std::optional<std::uint32_t>{1U});
  REQUIRE(ready_probe(artifact_upload_capability) == std::optional<std::uint32_t>{1U});
  REQUIRE(ready_probe("centurion.console") == std::nullopt);

  std::filesystem::permissions(staging, std::filesystem::perms::group_write, std::filesystem::perm_options::add);
  const auto unsafe_probe = artifact_capability_probe(staging, published);
  REQUIRE(unsafe_probe(artifact_metadata_capability) == std::nullopt);
}

} // namespace
