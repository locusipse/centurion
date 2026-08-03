/**
 * @file
 * @brief Verifies restart-bound Unix and mutual-TLS service-plane policy.
 *
 * The suite covers closed JSON parsing, paths and permissions, certificate principals, limits, listener consistency,
 * and structured launcher projection in `centurion.config:service_plane`.
 */
#include <catch2/catch_test_macros.hpp>
#include <cstdlib>
#include <unistd.h>

import centurion.config;
import std;

namespace {

// Rooted at a short, fixed directory rather than
// std::filesystem::temp_directory_path(): on macOS that resolves to a long
// per-session /var/folders/... path, and once a runtime socket filename is
// appended it can exceed the 104-byte sockaddr_un.sun_path budget that
// validate_socket() enforces at 100 bytes. "/tmp" is short on every
// supported platform, and mkdtemp() gives atomic, race-free uniqueness
// without needing an encoded timestamp to avoid collisions.
class temporary_directory {
  std::filesystem::path _path;

public:
  explicit temporary_directory(std::string_view name) {
    std::string       tmpl(std::format("/tmp/csp-{}-XXXXXX", name));
    const char* const created = ::mkdtemp(tmpl.data());
    if (created == nullptr) {
      throw std::system_error(errno, std::generic_category(), "mkdtemp failed");
    }
    _path = tmpl;
  }

  ~temporary_directory() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  temporary_directory(const temporary_directory&)                    = delete;
  auto operator=(const temporary_directory&) -> temporary_directory& = delete;

  [[nodiscard]] auto path() const noexcept -> const std::filesystem::path& {
    return _path;
  }
};

auto write_file(const std::filesystem::path& path, std::string_view contents,
                std::filesystem::perms permissions = std::filesystem::perms::owner_read |
                                                     std::filesystem::perms::owner_write) -> void {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << contents;
  stream.close();
  std::filesystem::permissions(path, permissions, std::filesystem::perm_options::replace);
}

auto remote_document(const std::filesystem::path& runtime, const std::filesystem::path& roots,
                     const std::filesystem::path& certificate, const std::filesystem::path& key,
                     std::string_view fingerprint   = std::string_view{},
                     std::string_view remote_scopes = R"json("run.start", "artifact.read")json") -> std::string {
  const std::string effective_fingerprint = fingerprint.empty() ? std::string(64U, 'a') : std::string(fingerprint);
  return std::format(
      R"json({{
  "schema": 1,
  "local": {{
    "enabled": true,
    "socket": "{}",
    "principal": "local-owner",
    "scopes": ["run.start", "run.observe"]
  }},
  "remote": {{
    "enabled": true,
    "bind": "127.0.0.1:7443",
    "trust_roots": "{}",
    "certificate": "{}",
    "private_key": "{}",
    "principals": {{
      "{}": {{
        "principal": "automation@example",
        "scopes": [{}]
      }}
    }}
  }},
  "limits": {{
    "subscriber_items": 16,
    "subscriber_bytes": 2097152,
    "keepalive_interval_ms": 5000,
    "default_deadline_ms": 5000,
    "maximum_deadline_ms": 6000,
    "staging_uploads": 4,
    "handshake_timeout_ms": 4000,
    "connections": 8,
    "concurrent_rpcs": 16,
    "shutdown_drain_ms": 5000
  }}
}})json",
      (runtime / "custom.sock").string(), roots.string(), certificate.string(), key.string(), effective_fingerprint,
      remote_scopes);
}

} // namespace

TEST_CASE("service plane defaults to one owner-only Unix listener with remote TLS disabled",
          "[config][service-plane][security]") {
  const temporary_directory home("defaults");
  const auto                runtime = home.path() / "runtime";
  const auto snapshot = centurion::config::load_service_plane_snapshot(home.path() / "absent.json", runtime);

  REQUIRE(snapshot.has_value());
  CHECK(snapshot->schema_version_ == 1U);
  CHECK(snapshot->local_.enabled_);
  CHECK(snapshot->local_.socket_ == runtime / "centuriond-v1.sock");
  CHECK(snapshot->local_.principal_ == "local-owner");
  CHECK_FALSE(snapshot->local_.scopes_.empty());
  CHECK_FALSE(snapshot->remote_.enabled_);
  CHECK(snapshot->remote_.principals_.empty());

  const auto permissions = std::filesystem::status(runtime).permissions();
  CHECK((permissions & std::filesystem::perms::owner_all) == std::filesystem::perms::owner_all);
  CHECK((permissions & std::filesystem::perms::group_all) == std::filesystem::perms::none);
  CHECK((permissions & std::filesystem::perms::others_all) == std::filesystem::perms::none);
}

TEST_CASE("service plane freezes complete bounded TLS policy and uses exact certificate fingerprints",
          "[config][service-plane][tls][authority]") {
  const temporary_directory home("remote");
  const auto                runtime = home.path() / "runtime";
  const auto                roots   = home.path() / "client-ca.pem";
  const auto                cert    = home.path() / "server.pem";
  const auto                key     = home.path() / "server-key.pem";
  const auto                config  = home.path() / "service-plane.json";
  write_file(roots, "roots");
  write_file(cert, "certificate");
  write_file(key, "private key");
  write_file(config, remote_document(runtime, roots, cert, key));

  const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
  REQUIRE(snapshot.has_value());
  REQUIRE(snapshot->remote_.enabled_);
  CHECK(snapshot->remote_.bind_ == "127.0.0.1:7443");
  CHECK(snapshot->limits_.subscriber_items_ == 16U);
  CHECK(snapshot->limits_.default_deadline_ == std::chrono::seconds(5));
  CHECK(snapshot->limits_.maximum_deadline_ == std::chrono::seconds(6));

  const std::string exact(64U, 'a');
  const auto*       authority = centurion::config::find_certificate_principal(*snapshot, exact);
  REQUIRE(authority != nullptr);
  CHECK(authority->principal_ == "automation@example");
  CHECK(authority->scopes_ == std::vector<std::string>{"run.start", "artifact.read"});
  CHECK(centurion::config::find_certificate_principal(*snapshot, std::string(63U, 'a')) == nullptr);
  CHECK(centurion::config::find_certificate_principal(*snapshot, std::string(64U, 'A')) == nullptr);
  CHECK(centurion::config::find_certificate_principal(*snapshot, "subject=automation@example") == nullptr);
}

TEST_CASE("service plane rejects unknown fields, incomplete remote policy, and inconsistent limits",
          "[config][service-plane][validation][error]") {
  const temporary_directory home("reject");
  const auto                runtime = home.path() / "runtime";
  const auto                config  = home.path() / "service-plane.json";

  SECTION("closed grammar rejects unknown keys") {
    write_file(config, R"json({"schema":1,"remote":{"enabled":false},"surprise":true})json");
    const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
    REQUIRE_FALSE(snapshot.has_value());
    CHECK(snapshot.error().code() == centurion::config::error_code::invalid_configuration);
  }

  SECTION("remote enablement requires all mutual-TLS and authority fields") {
    write_file(config, R"json({"schema":1,"remote":{"enabled":true,"bind":"127.0.0.1:7443"}})json");
    const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
    REQUIRE_FALSE(snapshot.has_value());
    CHECK(snapshot.error().message().find("must be complete") != std::string_view::npos);
  }

  SECTION("cross-field resource relationships fail before readiness") {
    write_file(config,
               R"json({"schema":1,"limits":{"stream_message_bytes":1048576,"subscriber_bytes":1024}})json");
    const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
    REQUIRE_FALSE(snapshot.has_value());
    CHECK(snapshot.error().message().find("subscriber_bytes") != std::string_view::npos);
  }
}

TEST_CASE("service plane rejects noncanonical fingerprints and symlinked secret references",
          "[config][service-plane][tls][security][error]") {
  const temporary_directory home("secret-reject");
  const auto                runtime = home.path() / "runtime";
  const auto                roots   = home.path() / "client-ca.pem";
  const auto                cert    = home.path() / "server.pem";
  const auto                real_key = home.path() / "real-key.pem";
  const auto                key      = home.path() / "key-link.pem";
  const auto                config   = home.path() / "service-plane.json";
  write_file(roots, "roots");
  write_file(cert, "certificate");
  write_file(real_key, "private key");
  std::filesystem::create_symlink(real_key, key);

  SECTION("fingerprints use one exact canonical representation") {
    write_file(config, remote_document(runtime, roots, cert, real_key, std::string(64U, 'A')));
    const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
    REQUIRE_FALSE(snapshot.has_value());
    CHECK(snapshot.error().message().find("lowercase hex") != std::string_view::npos);
  }

  SECTION("secret references never follow symlinks") {
    write_file(config, remote_document(runtime, roots, cert, key));
    const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
    REQUIRE_FALSE(snapshot.has_value());
    CHECK(snapshot.error().message().find("regular file") != std::string_view::npos);
  }
}

TEST_CASE("service plane rejects the owner-only local authority on remote certificate principals",
          "[config][service-plane][tls][authority][least-privilege][error]") {
  const temporary_directory home("remote-local-scope");
  const auto                runtime = home.path() / "runtime";
  const auto                roots   = home.path() / "client-ca.pem";
  const auto                cert    = home.path() / "server.pem";
  const auto                key     = home.path() / "server-key.pem";
  const auto                config  = home.path() / "service-plane.json";
  write_file(roots, "roots");
  write_file(cert, "certificate");
  write_file(key, "private key");
  write_file(config,
             remote_document(runtime, roots, cert, key, {}, R"json("run.observe", "centurion.local.v1")json"));

  const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
  REQUIRE_FALSE(snapshot.has_value());
  CHECK(snapshot.error().code() == centurion::config::error_code::invalid_configuration);
  CHECK(snapshot.error().message().find("owner-only centurion.local.v1") != std::string_view::npos);
}

TEST_CASE("service plane accepts a local socket path that already exists as a file",
          "[config][service-plane][socket]") {
  const temporary_directory home("stale-socket");
  const auto                runtime = home.path() / "runtime";
  const auto                config  = home.path() / "service-plane.json";

  std::filesystem::create_directories(runtime);
  std::filesystem::permissions(runtime, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
  const auto socket = runtime / "custom.sock";
  write_file(socket, "stale");

  write_file(config, std::format(
                          R"json({{
  "schema": 1,
  "local": {{
    "enabled": true,
    "socket": "{}",
    "principal": "local-owner",
    "scopes": ["run.start"]
  }}
}})json",
                          socket.string()));

  const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
  REQUIRE(snapshot.has_value());
  CHECK(snapshot->local_.socket_ == socket);
}

TEST_CASE("service plane rejects '*' in principal and scope identifiers",
          "[config][service-plane][identity][error]") {
  const temporary_directory home("wildcard");
  const auto                runtime = home.path() / "runtime";
  const auto                config  = home.path() / "service-plane.json";

  SECTION("wildcard principal is rejected") {
    write_file(config, std::format(
                            R"json({{
  "schema": 1,
  "local": {{
    "enabled": true,
    "socket": "{}",
    "principal": "*",
    "scopes": ["run.start"]
  }}
}})json",
                            (runtime / "wildcard.sock").string()));
    const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
    REQUIRE_FALSE(snapshot.has_value());
    CHECK(snapshot.error().code() == centurion::config::error_code::invalid_configuration);
  }

  SECTION("wildcard scope is rejected") {
    write_file(config, std::format(
                            R"json({{
  "schema": 1,
  "local": {{
    "enabled": true,
    "socket": "{}",
    "principal": "local-owner",
    "scopes": ["*"]
  }}
}})json",
                            (runtime / "wildcard.sock").string()));
    const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
    REQUIRE_FALSE(snapshot.has_value());
    CHECK(snapshot.error().code() == centurion::config::error_code::invalid_configuration);
  }
}

TEST_CASE("launcher projection preserves hostile path text as literal structured values",
          "[config][service-plane][launcher][injection]") {
  const temporary_directory home("launcher");
  const auto                runtime = home.path() / "runtime";
  const auto                roots   = home.path() / "client roots ; $(touch nope).pem";
  const auto                cert    = home.path() / "server cert --flag.pem";
  const auto                key     = home.path() / "server key $HOME.pem";
  const auto                config  = home.path() / "--service plane ; \"quoted\"\nUnicode-雪 $(touch nope).json";
  write_file(roots, "roots");
  write_file(cert, "certificate");
  write_file(key, "private key");
  write_file(config, remote_document(runtime, roots, cert, key));

  const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
  REQUIRE(snapshot.has_value());
  const auto projection = centurion::config::project_service_plane_launcher(*snapshot, config);

  REQUIRE(projection.environment_.size() == 1U);
  CHECK(projection.environment_.front().name_ == "CENTURION_SERVICE_PLANE_CONFIG");
  CHECK(projection.environment_.front().value_ == config.string());
  CHECK(projection.environment_.front().value_.contains("\"quoted\"\nUnicode-雪"));
  CHECK(projection.environment_.front().value_.starts_with(home.path().string()));
  REQUIRE(projection.files_.size() == 4U);
  CHECK(projection.files_[0].source_ == config);
  CHECK(projection.files_[1].source_ == roots);
  CHECK(projection.files_[2].source_ == cert);
  CHECK(projection.files_[3].source_ == key);
  CHECK(std::ranges::all_of(projection.files_, &centurion::config::launcher_file_mount::read_only_));
  CHECK_FALSE(std::filesystem::exists(home.path() / "nope"));
}

TEST_CASE("hostile endpoint text is rejected before listener or launcher mutation",
          "[config][service-plane][launcher][endpoint][injection]") {
  const temporary_directory home("endpoint");
  const auto                runtime = home.path() / "runtime";
  const auto                config  = home.path() / "service-plane.json";

  write_file(config, R"json({
    "schema": 1,
    "remote": {
      "enabled": true,
      "bind": "127.0.0.1:7443\n--extra-argument;$(touch endpoint-pwned)"
    }
  })json");

  const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
  REQUIRE_FALSE(snapshot.has_value());
  CHECK(snapshot.error().code() == centurion::config::error_code::invalid_configuration);
  // Loading establishes the owner-only runtime root before parsing a present
  // snapshot. Rejection must still occur before a socket/listener or launcher
  // projection exists, and hostile text must never be evaluated.
  REQUIRE(std::filesystem::exists(runtime));
  CHECK(std::filesystem::is_empty(runtime));
  CHECK_FALSE(std::filesystem::exists(runtime / "centuriond-v1.sock"));
  CHECK_FALSE(std::filesystem::exists(home.path() / "endpoint-pwned"));
}

TEST_CASE("overlong endpoint and certificate values fail before listener mutation",
          "[config][service-plane][launcher][endpoint][certificate][limits]") {
  const temporary_directory home("overlong-values");
  const auto                runtime = home.path() / "runtime";
  const auto                config  = home.path() / "service-plane.json";

  SECTION("endpoint") {
    write_file(config, std::format(R"json({{"schema":1,"remote":{{"enabled":true,"bind":"{}"}}}})json",
                                   std::string(4096U, 'x')));
  }

  SECTION("certificate reference") {
    const auto roots = home.path() / "roots.pem";
    const auto key   = home.path() / "key.pem";
    write_file(roots, "roots");
    write_file(key, "key");
    write_file(config, remote_document(runtime, roots, home.path() / std::string(4096U, 'c'), key));
  }

  const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
  REQUIRE_FALSE(snapshot.has_value());
  CHECK_FALSE(std::filesystem::exists(runtime / "centuriond-v1.sock"));
}

TEST_CASE("service plane rejects a local socket path exceeding the 100-byte sockaddr_un budget",
          "[config][service-plane][socket][error]") {
  const temporary_directory home("socket-len");
  const auto                runtime = home.path() / "runtime";
  const auto                config  = home.path() / "service-plane.json";

  // A deliberately long filename under the (otherwise owner-only, valid)
  // runtime directory: the parent directory and path shape are fine, so only
  // the raw byte length can be responsible for the rejection.
  const std::string long_name(120U, 'a');
  const auto        socket = runtime / (long_name + ".sock");
  REQUIRE(socket.native().size() > 100U);

  write_file(config, std::format(
                         R"json({{
  "schema": 1,
  "local": {{
    "enabled": true,
    "socket": "{}",
    "principal": "local-owner",
    "scopes": ["run.start"]
  }}
}})json",
                         socket.string()));

  const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
  REQUIRE_FALSE(snapshot.has_value());
  CHECK(snapshot.error().message().find("100 bytes") != std::string_view::npos);
}

TEST_CASE("service plane rejects a schema version other than 1", "[config][service-plane][validation][error]") {
  const temporary_directory home("schema-version");
  const auto                runtime = home.path() / "runtime";
  const auto                config  = home.path() / "service-plane.json";

  write_file(config, R"json({"schema":2})json");
  const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
  REQUIRE_FALSE(snapshot.has_value());
  CHECK(snapshot.error().message().find("must be exactly 1") != std::string_view::npos);
}

TEST_CASE("service plane rejects a duplicate top-level JSON key", "[config][service-plane][validation][error]") {
  const temporary_directory home("dup-key");
  const auto                runtime = home.path() / "runtime";
  const auto                config  = home.path() / "service-plane.json";

  write_file(config, R"json({"schema":1,"schema":1})json");
  const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
  REQUIRE_FALSE(snapshot.has_value());
  CHECK(snapshot.error().message().find("duplicate key") != std::string_view::npos);
}

TEST_CASE("service plane rejects a duplicate certificate fingerprint across two principal entries",
          "[config][service-plane][tls][authority][error]") {
  const temporary_directory home("dup-fingerprint");
  const auto                runtime = home.path() / "runtime";
  const auto                config  = home.path() / "service-plane.json";
  const std::string         fingerprint(64U, 'a');

  write_file(config, std::format(
                         R"json({{
  "schema": 1,
  "remote": {{
    "enabled": true,
    "principals": {{
      "{0}": {{"principal": "one@example", "scopes": ["run.start"]}},
      "{0}": {{"principal": "two@example", "scopes": ["run.observe"]}}
    }}
  }}
}})json",
                         fingerprint));

  const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
  REQUIRE_FALSE(snapshot.has_value());
  CHECK(snapshot.error().message().find("duplicate fingerprint") != std::string_view::npos);
}

TEST_CASE("service plane rejects a remote private-key file whose mode is not exactly 0600",
          "[config][service-plane][tls][security][error]") {
  const temporary_directory home("key-mode");
  const auto                runtime = home.path() / "runtime";
  const auto                roots   = home.path() / "client-ca.pem";
  const auto                cert    = home.path() / "server.pem";
  const auto                key     = home.path() / "server-key.pem";
  const auto                config  = home.path() / "service-plane.json";
  write_file(roots, "roots");
  write_file(cert, "certificate");
  write_file(key, "private key",
             std::filesystem::perms::owner_read | std::filesystem::perms::owner_write | std::filesystem::perms::group_read);
  write_file(config, remote_document(runtime, roots, cert, key));

  const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
  REQUIRE_FALSE(snapshot.has_value());
  CHECK(snapshot.error().message().find("unsafe permissions") != std::string_view::npos);
}

TEST_CASE("service plane rejects a limits value that overflows its closed hard ceiling",
          "[config][service-plane][limits][error]") {
  const temporary_directory home("limits-ceiling");
  const auto                runtime = home.path() / "runtime";
  const auto                config  = home.path() / "service-plane.json";

  write_file(config, R"json({"schema":1,"limits":{"subscriber_items":5000}})json");
  const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
  REQUIRE_FALSE(snapshot.has_value());
  CHECK(snapshot.error().message().find("hard ceilings") != std::string_view::npos);
}

TEST_CASE("service plane rejects a local socket parent directory that is not owner-only",
          "[config][service-plane][socket][security][error]") {
  const temporary_directory home("socket-perm");
  const auto                runtime = home.path() / "runtime";
  const auto                shared  = home.path() / "shared";
  const auto                config  = home.path() / "service-plane.json";

  std::filesystem::create_directories(shared);
  std::filesystem::permissions(
      shared, std::filesystem::perms::owner_all | std::filesystem::perms::group_read | std::filesystem::perms::group_exec,
      std::filesystem::perm_options::replace);

  write_file(config, std::format(
                         R"json({{
  "schema": 1,
  "local": {{
    "enabled": true,
    "socket": "{}",
    "principal": "local-owner",
    "scopes": ["run.start"]
  }}
}})json",
                         (shared / "custom.sock").string()));

  const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
  REQUIRE_FALSE(snapshot.has_value());
  CHECK(snapshot.error().message().find("owner-owned directory with mode 0700") != std::string_view::npos);
}

TEST_CASE("service plane rejects a configuration file larger than the 256 KiB cap",
          "[config][service-plane][validation][error]") {
  const temporary_directory home("config-size");
  const auto                runtime = home.path() / "runtime";
  const auto                config  = home.path() / "service-plane.json";

  // The size cap is enforced before parsing, so the payload need not be valid
  // JSON; only its byte length matters here.
  const std::string oversized(260U * 1024U, 'a');
  write_file(config, oversized);

  const auto snapshot = centurion::config::load_service_plane_snapshot(config, runtime);
  REQUIRE_FALSE(snapshot.has_value());
  CHECK(snapshot.error().message().find("exceeds") != std::string_view::npos);
}
