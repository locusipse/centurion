// The vendor version probe (plan 1045 task 6594).

#include <catch2/catch_test_macros.hpp>

import centurion.config;
import centurion.provider;
import std;

namespace {

using centurion::provider::extract_version;
using centurion::provider::probe_vendor;

/// A temp directory that removes itself.
class scratch_directory {
  std::filesystem::path _root;

public:
  explicit scratch_directory(std::string_view tag)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-readiness-{}-{}", tag, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root);
  }
  ~scratch_directory() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }
  scratch_directory(const scratch_directory&)                    = delete;
  auto operator=(const scratch_directory&) -> scratch_directory& = delete;

  [[nodiscard]] auto script(std::string_view name, std::string_view body) const -> std::filesystem::path {
    const auto file = _root / name;
    std::ofstream(file) << "#!/bin/sh\n" << body;
    std::filesystem::permissions(file, std::filesystem::perms::owner_all, std::filesystem::perm_options::add);
    return file;
  }
  [[nodiscard]] auto path() const -> const std::filesystem::path& {
    return _root;
  }
};

auto settings_for(std::filesystem::path command, std::string_view at_least, std::string_view below)
    -> centurion::config::provider_settings {
  return centurion::config::provider_settings{
      .vendor_           = "fixture",
      .command_          = std::move(command),
      .credential_       = {},
      .state_dir_        = "/opt/vendor/state",
      .path_             = {"/usr/bin", "/bin"},
      .version_range_    = {.at_least_ = std::string(at_least), .below_ = std::string(below)},
      .default_model_    = std::nullopt,
      .default_deadline_ = std::nullopt,
      .usage_trusted_    = std::nullopt,
  };
}

} // namespace

TEST_CASE("the version is found in each real CLI's own format", "[provider][readiness][6594]") {
  // As recorded 2026-09-25 (tests/provider/captures/README.md).
  CHECK(extract_version("2.1.282 (Claude Code)\n") == std::optional<std::string>{"2.1.282"});
  CHECK(extract_version("codex-cli 0.157.0\n") == std::optional<std::string>{"0.157.0"});
  CHECK(extract_version("fixture-vendor 1.4.2\n") == std::optional<std::string>{"1.4.2"});
  CHECK(extract_version("tool v2.1.0") == std::optional<std::string>{"2.1.0"});
  // A build number with no dot is not a version; the first dotted one is.
  CHECK(extract_version("build 20260714 version 1.2.3.") == std::optional<std::string>{"1.2.3"});
  CHECK_FALSE(extract_version("claude 3").has_value());
  CHECK_FALSE(extract_version("abc2.0").has_value());
  CHECK_FALSE(extract_version("").has_value());
}

TEST_CASE("a vendor inside its range is available with its version", "[provider][readiness][6594]") {
  const auto ready = probe_vendor(settings_for(CENTURION_FIXTURE_VENDOR, "1.4.0", "2.0.0"));
  INFO(ready.diagnostic_);
  CHECK(ready.available_);
  CHECK(ready.version_ == std::optional<std::string>{"1.4.2"});
  CHECK(ready.diagnostic_.empty());
}

TEST_CASE("a vendor outside its range is unavailable, and says why", "[provider][readiness][6594]") {
  for (const auto& [low, high] : {std::pair{"1.5.0", "2.0.0"}, std::pair{"1.0.0", "1.4.2"}}) {
    INFO(low << " " << high);
    const auto ready = probe_vendor(settings_for(CENTURION_FIXTURE_VENDOR, low, high));
    CHECK_FALSE(ready.available_);
    CHECK(ready.version_ == std::optional<std::string>{"1.4.2"});
    CHECK(ready.diagnostic_.contains("1.4.2"));
    CHECK(ready.diagnostic_.contains("outside"));
    CHECK(ready.diagnostic_.contains(CENTURION_FIXTURE_VENDOR));
  }
}

TEST_CASE("a missing or silent CLI is unavailable, never a configuration error", "[provider][readiness][6594]") {
  const scratch_directory scratch("missing");
  const auto              missing = probe_vendor(settings_for(scratch.path() / "no-such-cli", "1.0.0", "2.0.0"));
  CHECK_FALSE(missing.available_);
  CHECK(missing.diagnostic_.contains("could not be started"));

  const auto silent = probe_vendor(settings_for(scratch.script("silent.sh", "echo hello\n"), "1.0.0", "2.0.0"));
  CHECK_FALSE(silent.available_);
  CHECK(silent.diagnostic_.contains("reported no version"));

  const auto failing = probe_vendor(settings_for(scratch.script("fails.sh", "echo 1.5.0\nexit 3\n"), "1.0.0", "2.0.0"));
  CHECK_FALSE(failing.available_);
  CHECK(failing.diagnostic_.contains("did not exit cleanly"));
}

TEST_CASE("the probe runs without the credential", "[provider][readiness][6594]") {
  // A version probe needs no secret, so it must not hold one: this script
  // reports an in-range version only when the token is ABSENT.
  const scratch_directory scratch("credential");
  const auto              cli =
      scratch.script("cli.sh", "if [ -z \"$FIXTURE_VENDOR_TOKEN\" ]; then echo tool 1.4.5; else echo tool 1.9.9; fi\n");
  ::setenv("CENTURION_6594_TOKEN", "secret-6594", 1);
  auto settings        = settings_for(cli, "1.4.0", "1.5.0");
  settings.credential_ = {
      .source_ = centurion::config::credential_source::environment, .variable_ = "CENTURION_6594_TOKEN", .file_ = {}};
  const auto ready = probe_vendor(settings);
  ::unsetenv("CENTURION_6594_TOKEN");
  INFO(ready.diagnostic_);
  CHECK(ready.available_);
  CHECK(ready.version_ == std::optional<std::string>{"1.4.5"});
}
