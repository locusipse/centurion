#include "artifact_readiness.hpp"

#include <catch2/catch_test_macros.hpp>

import std;

namespace {

using centurion::service::advertise_artifact_capability;
using centurion::service::artifact_capability_probe;
using centurion::service::artifact_download_capability;
using centurion::service::artifact_metadata_capability;
using centurion::service::artifact_upload_capability;
using centurion::service::verify_artifact_roots;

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
  temp_dir      root;
  const auto    staging   = root.path() / "staging";
  const auto    published = root.path() / "published";
  std::filesystem::create_directories(staging);
  std::filesystem::create_directories(published);
  REQUIRE(verify_artifact_roots(staging, published).ok_);
  // An absent root is acceptable: the daemon creates it owner-only on demand.
  REQUIRE(verify_artifact_roots(root.path() / "absent-staging", published).ok_);
}

TEST_CASE("verify_artifact_roots fails closed on a symlinked root") {
  temp_dir   root;
  const auto real      = root.path() / "elsewhere";
  const auto published = root.path() / "published";
  std::filesystem::create_directories(real);
  std::filesystem::create_directories(published);
  const auto staging = root.path() / "staging";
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
  std::filesystem::create_directories(published);
  const auto staging = root.path() / "staging";
  { std::ofstream file(staging); file << "not a directory"; }
  const auto check = verify_artifact_roots(staging, published);
  REQUIRE_FALSE(check.ok_);
  REQUIRE(check.reason_.find("not a directory") != std::string::npos);
}

TEST_CASE("verify_artifact_roots fails closed on a group- or world-writable root") {
  temp_dir   root;
  const auto staging   = root.path() / "staging";
  const auto published = root.path() / "published";
  std::filesystem::create_directories(staging);
  std::filesystem::create_directories(published);
  std::filesystem::permissions(staging, std::filesystem::perms::others_write, std::filesystem::perm_options::add);
  const auto check = verify_artifact_roots(staging, published);
  REQUIRE_FALSE(check.ok_);
  REQUIRE(check.reason_.find("writable") != std::string::npos);
}

TEST_CASE("artifact_capability_probe advertises ready roots and fails an unsafe root closed") {
  temp_dir   root;
  const auto staging   = root.path() / "staging";
  const auto published = root.path() / "published";
  std::filesystem::create_directories(staging);
  std::filesystem::create_directories(published);

  const auto ready_probe = artifact_capability_probe(staging, published);
  REQUIRE(ready_probe(artifact_metadata_capability) == std::optional<std::uint32_t>{1U});
  REQUIRE(ready_probe(artifact_upload_capability) == std::optional<std::uint32_t>{1U});
  REQUIRE(ready_probe("centurion.console") == std::nullopt);

  std::filesystem::permissions(staging, std::filesystem::perms::group_write, std::filesystem::perm_options::add);
  const auto unsafe_probe = artifact_capability_probe(staging, published);
  REQUIRE(unsafe_probe(artifact_metadata_capability) == std::nullopt);
}

} // namespace
