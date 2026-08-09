/**
 * @file
 * @brief Verifies shared configuration paths, precedence, endpoints, and tokens.
 *
 * The suite exercises `centurion.config` against malformed files, environment overrides, owner-only credential rules,
 * endpoint profiles, and deterministic defaults used by daemon and CLI startup.
 */
#include <catch2/catch_test_macros.hpp>
#include <cstdlib>

import centurion.config;
import std;

namespace {

class temporary_directory {
  std::filesystem::path _path;

public:
  explicit temporary_directory(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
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

auto write_file(const std::filesystem::path& path, std::string_view contents) -> void {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << contents;
}

} // namespace

TEST_CASE("resolve_paths lays out config and token files under the given ~/.centurion/ directory", "[config][layout]") {
  const temporary_directory home("config-layout");
  const auto                resolved = centurion::config::resolve_paths(home.path());
  REQUIRE(resolved.has_value());
  CHECK(resolved->home_ == home.path());
  CHECK(resolved->config_ == home.path() / "config");
  CHECK(resolved->token_ == home.path() / "token");
  CHECK(resolved->client_ == home.path() / "client.json");
}

TEST_CASE("resolve_paths derives ~/.centurion from $HOME when no override is supplied", "[config][layout]") {
  const temporary_directory        home("config-home-env");
  const char*                      previous       = std::getenv("HOME");
  const std::optional<std::string> previous_value = previous != nullptr ? std::optional<std::string>(previous) : std::nullopt;
  ::setenv("HOME", home.path().string().c_str(), 1);

  const auto resolved = centurion::config::resolve_paths();

  if (previous_value) {
    ::setenv("HOME", previous_value->c_str(), 1);
  } else {
    ::unsetenv("HOME");
  }

  REQUIRE(resolved.has_value());
  CHECK(resolved->home_ == home.path() / ".centurion");
  CHECK(resolved->config_ == home.path() / ".centurion" / "config");
  CHECK(resolved->token_ == home.path() / ".centurion" / "token");
}

TEST_CASE("ensure_directory creates ~/.centurion/ with owner-only permissions and is idempotent", "[config][layout]") {
  const temporary_directory parent("config-ensure-dir");
  const auto                layout = centurion::config::resolve_paths(parent.path() / ".centurion");
  REQUIRE(layout.has_value());
  CHECK_FALSE(std::filesystem::exists(layout->home_));

  const auto first = centurion::config::ensure_directory(*layout);
  REQUIRE(first.has_value());
  REQUIRE(std::filesystem::exists(layout->home_));
  CHECK(std::filesystem::is_directory(layout->home_));

  const auto permissions = std::filesystem::status(layout->home_).permissions();
  CHECK((permissions & std::filesystem::perms::owner_all) == std::filesystem::perms::owner_all);
  CHECK((permissions & std::filesystem::perms::group_all) == std::filesystem::perms::none);
  CHECK((permissions & std::filesystem::perms::others_all) == std::filesystem::perms::none);

  // Idempotent: calling again on an already-existing directory succeeds.
  const auto second = centurion::config::ensure_directory(*layout);
  REQUIRE(second.has_value());
}

TEST_CASE("client endpoint profile defaults to the authenticated loopback compatibility transport",
          "[config][client][empty-null]") {
  const temporary_directory home("client-absent");
  const auto                layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());
  const auto settings = centurion::config::load_client_settings(*layout);
  REQUIRE(settings.has_value());
  CHECK(settings->transport_ == centurion::config::client_transport::loopback);
  CHECK_FALSE(settings->target_.has_value());
  CHECK(settings->deadline_ == std::chrono::seconds(30));
}

TEST_CASE("client Unix endpoint is explicit and bounded without acquiring local execution authority", "[config][client]") {
  const temporary_directory home("client-unix");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());
  write_file(layout->client_, R"json({"schema_version":1,"transport":"unix","deadline_ms":1250})json");
  const auto settings = centurion::config::load_client_settings(*layout);
  REQUIRE(settings.has_value());
  CHECK(settings->transport_ == centurion::config::client_transport::unix_socket);
  CHECK(settings->target_ == std::format("unix:{}", (home.path() / "runtime/centuriond-v1.sock").string()));
  CHECK(settings->deadline_ == std::chrono::milliseconds(1250));
}

TEST_CASE("client endpoint capability configuration fails closed on partial TLS or unknown fields", "[config][client][error]") {
  const temporary_directory home("client-invalid");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());
  write_file(layout->client_, R"json({"schema_version":1,"transport":"tls","target":"daemon.example:443"})json");
  auto settings = centurion::config::load_client_settings(*layout);
  REQUIRE_FALSE(settings.has_value());
  CHECK(settings.error().code() == centurion::config::error_code::invalid_configuration);

  write_file(layout->client_, R"json({"schema_version":1,"transport":"unix","execute_locally":true})json");
  settings = centurion::config::load_client_settings(*layout);
  REQUIRE_FALSE(settings.has_value());
  CHECK(settings.error().message().find("unknown key") != std::string::npos);

  write_file(layout->client_, R"json({"schema_version":1,"transport":"loopback","target":"unix:/hidden-fallback"})json");
  settings = centurion::config::load_client_settings(*layout);
  REQUIRE_FALSE(settings.has_value());
  CHECK(settings.error().message().find("target requires") != std::string::npos);

  write_file(layout->client_, R"json({"schema_version":1,"transport":"unix","target":"127.0.0.1:50051"})json");
  settings = centurion::config::load_client_settings(*layout);
  REQUIRE_FALSE(settings.has_value());
  CHECK(settings.error().message().find("without a network authority") != std::string::npos);

  write_file(layout->client_, R"json({"schema_version":1,"transport":"unix","target":"unix://remote/tmp/daemon.sock"})json");
  settings = centurion::config::load_client_settings(*layout);
  REQUIRE_FALSE(settings.has_value());
  CHECK(settings.error().message().find("without a network authority") != std::string::npos);
}

TEST_CASE("load_file_settings falls back to built-in defaults when ~/.centurion/config is absent",
          "[config][precedence][empty-null]") {
  const temporary_directory home("config-absent");
  const auto                layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());

  const auto settings = centurion::config::load_file_settings(*layout);
  REQUIRE(settings.has_value());
  CHECK_FALSE(settings->port_.has_value());
}

TEST_CASE("load_file_settings parses a valid port override", "[config][precedence]") {
  const temporary_directory home("config-valid-port");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());
  write_file(layout->config_, R"json({"port": 9001})json");

  const auto settings = centurion::config::load_file_settings(*layout);
  REQUIRE(settings.has_value());
  REQUIRE(settings->port_.has_value());
  CHECK(*settings->port_ == 9001);
}

TEST_CASE("load_file_settings reports a clear error for malformed JSON rather than falling back silently",
          "[config][precedence][error]") {
  const temporary_directory home("config-malformed");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());
  write_file(layout->config_, "{ this is not json");

  const auto settings = centurion::config::load_file_settings(*layout);
  REQUIRE_FALSE(settings.has_value());
  CHECK(settings.error().code() == centurion::config::error_code::invalid_configuration);
}

TEST_CASE("load_file_settings rejects an out-of-range port instead of silently ignoring it", "[config][precedence][error]") {
  const temporary_directory home("config-bad-port");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());
  write_file(layout->config_, R"json({"port": 70000})json");

  const auto settings = centurion::config::load_file_settings(*layout);
  REQUIRE_FALSE(settings.has_value());
  CHECK(settings.error().code() == centurion::config::error_code::invalid_configuration);
}

TEST_CASE("load_file_settings rejects a non-object config root", "[config][precedence][error]") {
  const temporary_directory home("config-non-object");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());
  write_file(layout->config_, "[1, 2, 3]");

  const auto settings = centurion::config::load_file_settings(*layout);
  REQUIRE_FALSE(settings.has_value());
  CHECK(settings.error().code() == centurion::config::error_code::invalid_configuration);
}

TEST_CASE("resolve_endpoint_port applies built-in default < config file < environment, each level overriding the last",
          "[config][endpoint-discovery][precedence]") {
  const temporary_directory home("config-port-precedence");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());

  SECTION("no config file, no environment: built-in default") {
    const auto resolved = centurion::config::resolve_endpoint_port(*layout);
    REQUIRE(resolved.has_value());
    CHECK(*resolved == centurion::config::default_endpoint_port);
  }

  SECTION("config file overrides the built-in default") {
    write_file(layout->config_, R"json({"port": 9100})json");
    const auto resolved = centurion::config::resolve_endpoint_port(*layout);
    REQUIRE(resolved.has_value());
    CHECK(*resolved == 9100);
  }

  SECTION("environment overrides both the built-in default and the config file") {
    write_file(layout->config_, R"json({"port": 9100})json");
    const auto resolved = centurion::config::resolve_endpoint_port(*layout, std::string("9200"));
    REQUIRE(resolved.has_value());
    CHECK(*resolved == 9200);
  }

  SECTION("environment overrides the built-in default with no config file present") {
    const auto resolved = centurion::config::resolve_endpoint_port(*layout, std::string("9300"));
    REQUIRE(resolved.has_value());
    CHECK(*resolved == 9300);
  }
}

TEST_CASE("resolve_endpoint_port rejects a malformed environment override rather than silently falling back",
          "[config][endpoint-discovery][error]") {
  const temporary_directory home("config-port-bad-env");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());

  const auto resolved = centurion::config::resolve_endpoint_port(*layout, std::string("not-a-port"));
  REQUIRE_FALSE(resolved.has_value());
  CHECK(resolved.error().code() == centurion::config::error_code::invalid_configuration);
}

TEST_CASE("resolve_endpoint_port rejects an out-of-range environment override", "[config][endpoint-discovery][error]") {
  const temporary_directory home("config-port-oor-env");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());

  const auto resolved = centurion::config::resolve_endpoint_port(*layout, std::string("0"));
  REQUIRE_FALSE(resolved.has_value());
  CHECK(resolved.error().code() == centurion::config::error_code::invalid_configuration);
}

TEST_CASE("resolve_endpoint_port surfaces a malformed config file as an error even though the port isn't queried directly",
          "[config][endpoint-discovery][error]") {
  const temporary_directory home("config-port-bad-file");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());
  write_file(layout->config_, "not json at all");

  const auto resolved = centurion::config::resolve_endpoint_port(*layout);
  REQUIRE_FALSE(resolved.has_value());
  CHECK(resolved.error().code() == centurion::config::error_code::invalid_configuration);
}

TEST_CASE("ensure_bearer_token generates a token once and is stable across repeated reads", "[config][bearer-token]") {
  const temporary_directory home("config-token-generate");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());
  CHECK_FALSE(std::filesystem::exists(layout->token_));

  const auto first = centurion::config::ensure_bearer_token(*layout);
  REQUIRE(first.has_value());
  CHECK_FALSE(first->empty());
  REQUIRE(std::filesystem::exists(layout->token_));

  const auto permissions = std::filesystem::status(layout->token_).permissions();
  CHECK((permissions & std::filesystem::perms::owner_read) == std::filesystem::perms::owner_read);
  CHECK((permissions & std::filesystem::perms::owner_write) == std::filesystem::perms::owner_write);
  CHECK((permissions & std::filesystem::perms::group_all) == std::filesystem::perms::none);
  CHECK((permissions & std::filesystem::perms::others_all) == std::filesystem::perms::none);

  const auto second = centurion::config::ensure_bearer_token(*layout);
  REQUIRE(second.has_value());
  CHECK(*first == *second);
}

TEST_CASE("ensure_bearer_token reads back an existing daemon-written token verbatim", "[config][bearer-token]") {
  const temporary_directory home("config-token-existing");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());
  const std::string preexisting(64, 'a');
  write_file(layout->token_, preexisting + "\n");
  std::error_code permission_error;
  std::filesystem::permissions(layout->token_, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::replace, permission_error);
  REQUIRE_FALSE(permission_error);

  const auto token = centurion::config::ensure_bearer_token(*layout);
  REQUIRE(token.has_value());
  CHECK(*token == preexisting);
}

TEST_CASE("ensure_bearer_token rejects an existing token that is not a 64-character lowercase hex string",
          "[config][bearer-token][error]") {
  const temporary_directory home("config-token-bad-format");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());
  write_file(layout->token_, "preexisting-token-value\n");
  std::error_code permission_error;
  std::filesystem::permissions(layout->token_, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::replace, permission_error);
  REQUIRE_FALSE(permission_error);

  const auto token = centurion::config::ensure_bearer_token(*layout);
  REQUIRE_FALSE(token.has_value());
  CHECK(token.error().code() == centurion::config::error_code::invalid_configuration);
}

TEST_CASE("ensure_bearer_token rejects an existing token with the wrong length even if all hex characters",
          "[config][bearer-token][error]") {
  const temporary_directory home("config-token-short-hex");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());
  write_file(layout->token_, std::string(32, 'f'));
  std::error_code permission_error;
  std::filesystem::permissions(layout->token_, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::replace, permission_error);
  REQUIRE_FALSE(permission_error);

  const auto token = centurion::config::ensure_bearer_token(*layout);
  REQUIRE_FALSE(token.has_value());
  CHECK(token.error().code() == centurion::config::error_code::invalid_configuration);
}

TEST_CASE("ensure_bearer_token repairs a group/other-readable existing token instead of leaving it exposed",
          "[config][bearer-token][security]") {
  const temporary_directory home("config-token-loose-perms");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());
  const std::string preexisting(64, 'b');
  write_file(layout->token_, preexisting);
  std::error_code permission_error;
  std::filesystem::permissions(layout->token_,
                               std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                                   std::filesystem::perms::group_read | std::filesystem::perms::others_read,
                               std::filesystem::perm_options::replace, permission_error);
  REQUIRE_FALSE(permission_error);

  const auto token = centurion::config::ensure_bearer_token(*layout);
  REQUIRE(token.has_value());
  CHECK(*token == preexisting);

  const auto permissions = std::filesystem::status(layout->token_).permissions();
  CHECK((permissions & std::filesystem::perms::owner_read) == std::filesystem::perms::owner_read);
  CHECK((permissions & std::filesystem::perms::owner_write) == std::filesystem::perms::owner_write);
  CHECK((permissions & std::filesystem::perms::group_all) == std::filesystem::perms::none);
  CHECK((permissions & std::filesystem::perms::others_all) == std::filesystem::perms::none);
}

TEST_CASE("ensure_bearer_token rejects an empty existing token file instead of silently regenerating it",
          "[config][bearer-token][error]") {
  const temporary_directory home("config-token-empty");
  std::filesystem::create_directories(home.path());
  const auto layout = centurion::config::resolve_paths(home.path());
  REQUIRE(layout.has_value());
  write_file(layout->token_, "");

  const auto token = centurion::config::ensure_bearer_token(*layout);
  REQUIRE_FALSE(token.has_value());
  CHECK(token.error().code() == centurion::config::error_code::invalid_configuration);
}
