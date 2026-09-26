/**
 * @file
 * @brief The configured bundle directory: what the stock daemon installs at startup, and what it refuses (ADR-0055).
 *
 * Every case here is falsifiable by removing the behaviour it protects. The
 * manifest is closed, so an unknown key must be refused rather than ignored;
 * both digests are computed by the host, so they must equal the digests of the
 * bytes actually installed; installation is idempotent on the frozen tuple, so
 * a second start over an unchanged directory must install nothing and an edited
 * workflow under the same version must be refused rather than silently serving
 * the old source.
 */
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.crypto;
import centurion.daemon.bundles;
import centurion.store;

namespace {

using centurion::daemon::bundle_load_failure;
using centurion::daemon::install_bundles;
using centurion::daemon::parse_bundle_manifest;

constexpr auto fixed_time() -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'793'000'000'000));
}

constexpr std::string_view workflow_source = "return workflow.complete(workflow.input())";

/** @brief A temporary bundle directory plus the migrated database bundles install into. */
class bundle_workspace {
  std::filesystem::path _root;

public:
  explicit bundle_workspace(std::string_view name)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-bundle-loading-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root / "bundles");
    auto connection = centurion::store::database::open(centurion::store::options{.path_ = database_path()});
    INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
    REQUIRE(connection.has_value());
    auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
    INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
    REQUIRE(migrations.has_value());
    auto applied = migrations->run(*connection);
    INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
    REQUIRE(applied.has_value());
  }
  ~bundle_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }
  bundle_workspace(const bundle_workspace&)                    = delete;
  auto operator=(const bundle_workspace&) -> bundle_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _root / "centurion.db";
  }
  [[nodiscard]] auto bundles_dir() const -> std::filesystem::path {
    return _root / "bundles";
  }

  /** @brief Write one bundle directory; `manifest` is written verbatim so a case can make it malformed. */
  auto write_bundle(std::string_view directory, std::string_view manifest, std::string_view source = workflow_source,
                    std::string_view entry_name = "workflow.lua") const -> std::filesystem::path {
    const auto path = bundles_dir() / directory;
    std::filesystem::create_directories(path);
    std::ofstream(path / "bundle.json") << manifest;
    if (!entry_name.empty()) {
      std::ofstream(path / entry_name) << source;
    }
    return path;
  }

  /** @brief Install everything under the bundle directory. */
  [[nodiscard]] auto install() const {
    return install_bundles(bundles_dir(), database_path(), fixed_time());
  }
};

/** @brief A well-formed manifest; callers override one field at a time. */
auto manifest_text(std::uint64_t version = 1, std::string_view name = "planar.supervision", std::string_view extra = {})
    -> std::string {
  return std::format(R"json({{"schema_version":1,"name":"{}","version":{},"entry":"workflow.lua",)json"
                     R"json("lua_version":"5.5","engine_version":"lua-5.5-v4",)json"
                     R"json("input_contract":{{"schema_version":1,"required":{{"task":"string"}}}},)json"
                     R"json("authorized_principals":["planar-execute"]{}}})json",
                     name, version, extra);
}

} // namespace

TEST_CASE("a configured bundle directory installs and publishes its bundles", "[daemon][bundles]") {
  const bundle_workspace workspace("install");
  workspace.write_bundle("supervision", manifest_text());

  auto installed = workspace.install();
  INFO((installed.has_value() ? std::string{} : installed.error().text()));
  REQUIRE(installed.has_value());
  REQUIRE(installed->size() == 1);
  CHECK(installed->front().qualified_name_ == "planar.supervision@1");
  CHECK_FALSE(installed->front().reinstalled_);

  // The digest the host computed is the digest of the bytes it installed, not
  // anything the manifest could have claimed.
  CHECK(installed->front().source_sha256_ == centurion::crypto::sha256_hex(workflow_source));

  auto connection = centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path()});
  REQUIRE(connection.has_value());
  centurion::store::bundle_repository repository(*connection);

  auto found = repository.find("planar.supervision", 1);
  REQUIRE(found.has_value());
  REQUIRE(found->has_value());
  CHECK((*found)->identity_.authorized_principals_ == std::vector<std::string>{"planar-execute"});
  CHECK((*found)->identity_.input_contract_sha256_ == centurion::crypto::sha256_hex((*found)->identity_.input_contract_json_));

  // Published, not merely installed: a start that names no version must select it.
  auto published = repository.published("planar.supervision");
  REQUIRE(published.has_value());
  REQUIRE(published->has_value());
  CHECK((*published)->identity_.version_ == 1);
}

TEST_CASE("installing an unchanged directory twice installs nothing the second time", "[daemon][bundles]") {
  const bundle_workspace workspace("idempotent");
  workspace.write_bundle("supervision", manifest_text());

  auto first = workspace.install();
  REQUIRE(first.has_value());
  REQUIRE_FALSE(first->front().reinstalled_);

  auto second = workspace.install();
  INFO((second.has_value() ? std::string{} : second.error().text()));
  REQUIRE(second.has_value());
  REQUIRE(second->size() == 1);
  CHECK(second->front().reinstalled_);
}

TEST_CASE("an edited workflow under an installed version is refused as a redefinition", "[daemon][bundles]") {
  const bundle_workspace workspace("redefinition");
  workspace.write_bundle("supervision", manifest_text());
  REQUIRE(workspace.install().has_value());

  // The exact mistake this refusal exists for: the Lua changed, the version did not.
  workspace.write_bundle("supervision", manifest_text(), "return workflow.complete({changed = true})");

  auto second = workspace.install();
  REQUIRE_FALSE(second.has_value());
  CHECK(second.error().kind_ == bundle_load_failure::install);
  CHECK(second.error().bundle_ == "supervision");
  CHECK(second.error().text().contains("supervision"));
}

TEST_CASE("a malformed bundle fails the load and names the bundle", "[daemon][bundles]") {
  SECTION("an unknown manifest key is refused rather than ignored") {
    const bundle_workspace workspace("unknown-key");
    workspace.write_bundle("supervision", manifest_text(1, "planar.supervision", R"json(,"principals":["typo"])json"));
    auto installed = workspace.install();
    REQUIRE_FALSE(installed.has_value());
    CHECK(installed.error().kind_ == bundle_load_failure::malformed);
    CHECK(installed.error().bundle_ == "supervision");
    CHECK(installed.error().message_.contains("principals"));
  }

  SECTION("a missing required key names what is missing") {
    const bundle_workspace workspace("missing-key");
    workspace.write_bundle("supervision", R"json({"schema_version":1,"name":"planar.supervision"})json");
    auto installed = workspace.install();
    REQUIRE_FALSE(installed.has_value());
    CHECK(installed.error().kind_ == bundle_load_failure::malformed);
    CHECK(installed.error().message_.contains("version"));
    CHECK(installed.error().message_.contains("entry"));
  }

  SECTION("a manifest that is not JSON is refused") {
    const bundle_workspace workspace("not-json");
    workspace.write_bundle("supervision", "not json at all");
    auto installed = workspace.install();
    REQUIRE_FALSE(installed.has_value());
    CHECK(installed.error().kind_ == bundle_load_failure::malformed);
    CHECK(installed.error().bundle_ == "supervision");
  }

  SECTION("a missing entry file is refused") {
    const bundle_workspace workspace("no-entry");
    workspace.write_bundle("supervision", manifest_text(), workflow_source, "");
    auto installed = workspace.install();
    REQUIRE_FALSE(installed.has_value());
    CHECK(installed.error().kind_ == bundle_load_failure::unreadable);
    CHECK(installed.error().bundle_ == "supervision");
  }

  SECTION("an entry resolving outside the bundle directory is refused") {
    const bundle_workspace workspace("escape");
    workspace.write_bundle("supervision",
                           R"json({"schema_version":1,"name":"planar.supervision","version":1,)json"
                           R"json("entry":"../../escape.lua","lua_version":"5.5","engine_version":"lua-5.5-v4",)json"
                           R"json("input_contract":{},"authorized_principals":["planar-execute"]})json");
    auto installed = workspace.install();
    REQUIRE_FALSE(installed.has_value());
    CHECK(installed.error().kind_ == bundle_load_failure::malformed);
    CHECK(installed.error().message_.contains("outside"));
  }
}

TEST_CASE("a bundle with no authorized principals installs inert rather than open", "[daemon][bundles]") {
  // ADR-0047: an empty authorization set is not a wildcard. Installing is
  // correct; what must not happen is the set widening on the way through.
  const bundle_workspace workspace("inert");
  workspace.write_bundle("supervision", R"json({"schema_version":1,"name":"planar.supervision","version":1,)json"
                                        R"json("entry":"workflow.lua","lua_version":"5.5","engine_version":"lua-5.5-v4",)json"
                                        R"json("input_contract":{},"authorized_principals":[]})json");

  auto installed = workspace.install();
  INFO((installed.has_value() ? std::string{} : installed.error().text()));
  REQUIRE(installed.has_value());

  auto connection = centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path()});
  REQUIRE(connection.has_value());
  centurion::store::bundle_repository repository(*connection);
  auto                                found = repository.find("planar.supervision", 1);
  REQUIRE(found.has_value());
  REQUIRE(found->has_value());
  CHECK((*found)->identity_.authorized_principals_.empty());
}

TEST_CASE("bundles install in a directory order that does not depend on the filesystem", "[daemon][bundles]") {
  const bundle_workspace workspace("ordering");
  workspace.write_bundle("beta", manifest_text(1, "planar.beta"));
  workspace.write_bundle("alpha", manifest_text(1, "planar.alpha"));

  auto installed = workspace.install();
  INFO((installed.has_value() ? std::string{} : installed.error().text()));
  REQUIRE(installed.has_value());
  REQUIRE(installed->size() == 2);
  CHECK(installed->at(0).qualified_name_ == "planar.alpha@1");
  CHECK(installed->at(1).qualified_name_ == "planar.beta@1");
}

TEST_CASE("an absent or empty bundle directory installs nothing and is not an error", "[daemon][bundles]") {
  const bundle_workspace workspace("empty");

  SECTION("an unset key installs nothing") {
    auto installed = install_bundles({}, workspace.database_path(), fixed_time());
    REQUIRE(installed.has_value());
    CHECK(installed->empty());
  }

  SECTION("a configured but empty directory installs nothing") {
    auto installed = workspace.install();
    REQUIRE(installed.has_value());
    CHECK(installed->empty());
  }

  SECTION("a configured directory that does not exist is an error, not silence") {
    const auto absent    = workspace.bundles_dir() / "absent";
    auto       installed = install_bundles(absent, workspace.database_path(), fixed_time());
    REQUIRE_FALSE(installed.has_value());
    CHECK(installed.error().kind_ == bundle_load_failure::unreadable);
    // The diagnostic names the configured path and says what was wrong with
    // it. Without the explicit directory check the iterator still fails, but
    // with a message about reading a directory that is not one.
    CHECK(installed.error().message_.contains(absent.string()));
    CHECK(installed.error().message_.contains("is not a directory"));
  }

  SECTION("a bundles_dir that is a file is refused as not a directory") {
    const auto file = workspace.bundles_dir() / "not-a-directory";
    std::ofstream(file) << "{}";
    auto installed = install_bundles(file, workspace.database_path(), fixed_time());
    REQUIRE_FALSE(installed.has_value());
    CHECK(installed.error().kind_ == bundle_load_failure::unreadable);
    CHECK(installed.error().message_.contains("is not a directory"));
  }
}

TEST_CASE("the manifest parser canonicalizes the input contract", "[daemon][bundles]") {
  // Whitespace in the manifest must not change the frozen contract text, or two
  // hosts declaring the same contract would install two different bundles.
  auto spaced  = parse_bundle_manifest(manifest_text());
  auto tighter = parse_bundle_manifest(
      std::format(R"json({{"schema_version":1,   "name":"planar.supervision","version":1,"entry":"workflow.lua",)json"
                  R"json("lua_version":"5.5","engine_version":"lua-5.5-v4","input_contract":{{ "schema_version":1,)json"
                  R"json("required":{{ "task":"string" }} }},"authorized_principals":["planar-execute"]}})json"));
  REQUIRE(spaced.has_value());
  REQUIRE(tighter.has_value());
  CHECK(spaced->input_contract_json_ == tighter->input_contract_json_);
}

// ADR-0068 (task 6935): a manifest's capabilities become its definition's grants.

TEST_CASE("a manifest's capabilities are installed as its definition's grants", "[daemon][bundles][grants][6935]") {
  const bundle_workspace workspace("grants");
  // Listed out of order: stored sorted, so one set has one stored form.
  workspace.write_bundle("supervision", manifest_text(1, "planar.supervision",
                                                      R"json(,"capabilities":["process.provider.agent","git.local.read"])json"));
  auto installed = workspace.install();
  INFO((installed.has_value() ? std::string{} : installed.error().text()));
  REQUIRE(installed.has_value());

  auto connection = centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path()});
  REQUIRE(connection.has_value());
  centurion::store::bundle_repository   repository(*connection);
  centurion::store::workflow_repository workflows(*connection);
  auto                                  found = repository.find("planar.supervision", 1);
  REQUIRE(found.has_value());
  REQUIRE(found->has_value());
  auto definition = workflows.definition((*found)->definition_id_);
  REQUIRE(definition.has_value());
  REQUIRE(definition->has_value());
  CHECK((*definition)->capability_grants_ == std::vector<std::string>{"git.local.read", "process.provider.agent"});
}

TEST_CASE("a manifest without capabilities is granted nothing", "[daemon][bundles][grants][6935]") {
  auto manifest = parse_bundle_manifest(manifest_text());
  REQUIRE(manifest.has_value());
  CHECK(manifest->capabilities_.empty());
}

TEST_CASE("a manifest's capabilities must be registered, unique strings", "[daemon][bundles][grants][6935]") {
  for (const auto& [capabilities, named] :
       {std::pair{R"json(,"capabilities":["process.provider.agent","shell"])json", "'shell' is not in the gap register"},
        std::pair{R"json(,"capabilities":["git.local.read","git.local.read"])json", "listed twice"},
        std::pair{R"json(,"capabilities":"process.provider.agent")json", "must be an array"},
        std::pair{R"json(,"capabilities":[7])json", "must hold strings"}}) {
    INFO(capabilities);
    auto refused = parse_bundle_manifest(manifest_text(1, "planar.supervision", capabilities));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().text().contains(named));
  }
}
