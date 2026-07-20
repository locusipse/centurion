#include <catch2/catch_test_macros.hpp>
#include <unistd.h>  // POSIX: geteuid, setenv, unsetenv

import etc.config;
import std;

namespace cfg = etc::config;

namespace {

constexpr auto test_schema = cfg::schema{
    cfg::entry{.key_         = "daemon.port",
               .default_     = cfg::value{std::int64_t{47932}},
               .description_ = "Loopback TCP port.",
               .validator_   = [](const cfg::value& candidate) -> bool {
                 const auto port = std::get<std::int64_t>(candidate);
                 return port > 0 && port <= 65535;
               }},
    cfg::entry{.key_ = "daemon.log_level", .default_ = cfg::value{std::string_view{"info"}}},
    cfg::entry{.key_ = "daemon.replay", .default_ = cfg::value{true}},
    cfg::entry{.key_ = "model.temperature", .default_ = cfg::value{0.7}},
};

using test_builder = cfg::builder<test_schema>;
using test_view    = cfg::view<test_schema>;

// get<> resolves keys at compile time and returns the entry's concrete type.
static_assert(std::is_same_v<decltype(std::declval<const test_view&>().get<"daemon.port">()), std::int64_t>);
static_assert(std::is_same_v<decltype(std::declval<const test_view&>().get<"daemon.log_level">()), std::string_view>);
static_assert(std::is_same_v<decltype(std::declval<const test_view&>().get<"daemon.replay">()), bool>);
static_assert(std::is_same_v<decltype(std::declval<const test_view&>().get<"model.temperature">()), double>);

// A temporary directory removed on destruction, for file-based cases.
class temporary_directory {
  std::filesystem::path _path;

public:
  explicit temporary_directory(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("etc-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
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

// An environment fake backed by a map, recording every name the builder asks for.
struct fake_environment {
  std::map<std::string, std::string, std::less<>> variables_;
  mutable std::set<std::string>                   requested_;

  [[nodiscard]] auto lookup() const -> cfg::environment_lookup {
    return [this](const std::string& name) -> std::optional<std::string> {
      requested_.insert(name);
      const auto found = variables_.find(name);
      if (found == variables_.end()) {
        return std::nullopt;
      }
      return found->second;
    };
  }
};

} // namespace

TEST_CASE("freeze with no overrides yields the schema defaults with built_in origins", "[config][loader]") {
  const auto frozen = test_builder{}.freeze();

  CHECK(frozen.get<"daemon.port">() == 47932);
  CHECK(frozen.get<"daemon.log_level">() == "info");
  CHECK(frozen.get<"daemon.replay">() == true);
  CHECK(frozen.get<"model.temperature">() == 0.7);

  CHECK(frozen.origin<"daemon.port">() == cfg::source::built_in);
  CHECK(frozen.origin<"daemon.log_level">() == cfg::source::built_in);
}

TEST_CASE("set applies a typed override and records invocation provenance", "[config][loader]") {
  test_builder assembling;
  REQUIRE(assembling.set("daemon.port", std::int64_t{48100}));
  REQUIRE(assembling.set("daemon.log_level", "debug"));

  const auto frozen = std::move(assembling).freeze();
  CHECK(frozen.get<"daemon.port">() == 48100);
  CHECK(frozen.get<"daemon.log_level">() == "debug");
  CHECK(frozen.origin<"daemon.port">() == cfg::source::invocation);
  CHECK(frozen.origin<"daemon.replay">() == cfg::source::built_in);
}

TEST_CASE("set rejects unknown keys, kind mismatches, and validator failures", "[config][loader]") {
  test_builder assembling;

  const auto unknown = assembling.set("daemon.absent", true);
  REQUIRE_FALSE(unknown);
  CHECK(unknown.error().code() == cfg::error_code::invalid_configuration);
  CHECK(unknown.error().message().find("daemon.absent") != std::string_view::npos);

  const auto mismatched = assembling.set("daemon.port", "not a number");
  REQUIRE_FALSE(mismatched);
  CHECK(mismatched.error().message().find("integer") != std::string_view::npos);

  const auto rejected = assembling.set("daemon.port", std::int64_t{70000});
  REQUIRE_FALSE(rejected);
  CHECK(rejected.error().message().find("validator") != std::string_view::npos);
}

TEST_CASE("set widens an integer override for a floating-point entry", "[config][loader]") {
  test_builder assembling;
  REQUIRE(assembling.set("model.temperature", std::int64_t{1}));
  const auto frozen = std::move(assembling).freeze();
  CHECK(frozen.get<"model.temperature">() == 1.0);
}

TEST_CASE("set_text parses per the entry's kind and rejects unparsable text", "[config][loader]") {
  test_builder assembling;
  REQUIRE(assembling.set_text("daemon.port", "48100"));
  REQUIRE(assembling.set_text("daemon.replay", "false"));
  REQUIRE(assembling.set_text("model.temperature", "0.25"));
  REQUIRE(assembling.set_text("daemon.log_level", "warn"));

  CHECK_FALSE(assembling.set_text("daemon.replay", "yes"));
  CHECK_FALSE(assembling.set_text("daemon.port", "48100x"));
  CHECK_FALSE(assembling.set_text("model.temperature", ""));

  const auto frozen = std::move(assembling).freeze();
  CHECK(frozen.get<"daemon.port">() == 48100);
  CHECK(frozen.get<"daemon.replay">() == false);
  CHECK(frozen.get<"model.temperature">() == 0.25);
  CHECK(frozen.get<"daemon.log_level">() == "warn");
}

TEST_CASE("apply_json flattens nested objects onto dotted keys with file provenance", "[config][loader]") {
  test_builder assembling;
  const auto   applied = assembling.apply_json(R"({
    "daemon": { "port": 48100, "log_level": "debug" },
    "model": { "temperature": 1 }
  })");
  REQUIRE(applied);

  const auto frozen = std::move(assembling).freeze();
  CHECK(frozen.get<"daemon.port">() == 48100);
  CHECK(frozen.get<"daemon.log_level">() == "debug");
  CHECK(frozen.get<"model.temperature">() == 1.0);
  CHECK(frozen.get<"daemon.replay">() == true);
  CHECK(frozen.origin<"daemon.port">() == cfg::source::file);
  CHECK(frozen.origin<"daemon.replay">() == cfg::source::built_in);
}

TEST_CASE("apply_json rejects unknown keys, bad documents, and unsupported values", "[config][loader]") {
  test_builder assembling;

  const auto unknown = assembling.apply_json(R"({"daemon": {"absent": 1}})");
  REQUIRE_FALSE(unknown);
  CHECK(unknown.error().message().find("daemon.absent") != std::string_view::npos);

  CHECK_FALSE(assembling.apply_json("{not json"));
  CHECK_FALSE(assembling.apply_json("[1, 2]"));
  CHECK_FALSE(assembling.apply_json(R"({"daemon": {"port": [1]}})"));
  CHECK_FALSE(assembling.apply_json(R"({"daemon": {"port": null}})"));
}

TEST_CASE("apply_json_file applies a present file and treats an absent one as defaults", "[config][loader]") {
  const temporary_directory directory("loader-json");
  const auto                config_path = directory.path() / "config.json";

  test_builder before_file;
  REQUIRE(before_file.apply_json_file(config_path));
  CHECK(std::move(before_file).freeze().get<"daemon.port">() == 47932);

  write_file(config_path, R"({"daemon": {"port": 48200}})");
  test_builder with_file;
  REQUIRE(with_file.apply_json_file(config_path));
  const auto frozen = std::move(with_file).freeze();
  CHECK(frozen.get<"daemon.port">() == 48200);
  CHECK(frozen.origin<"daemon.port">() == cfg::source::file);

  write_file(config_path, "{broken");
  test_builder with_broken_file;
  const auto   malformed = with_broken_file.apply_json_file(config_path);
  REQUIRE_FALSE(malformed);
  CHECK(malformed.error().message().find(config_path.string()) != std::string_view::npos);
}

TEST_CASE("apply_environment derives prefixed variable names and applies set values", "[config][loader]") {
  fake_environment environment;
  environment.variables_["TEST_DAEMON_PORT"]   = "48300";
  environment.variables_["TEST_DAEMON_REPLAY"] = "false";

  test_builder assembling;
  REQUIRE(assembling.apply_environment("TEST_", environment.lookup()));

  CHECK(environment.requested_.contains("TEST_DAEMON_PORT"));
  CHECK(environment.requested_.contains("TEST_DAEMON_LOG_LEVEL"));
  CHECK(environment.requested_.contains("TEST_DAEMON_REPLAY"));
  CHECK(environment.requested_.contains("TEST_MODEL_TEMPERATURE"));

  const auto frozen = std::move(assembling).freeze();
  CHECK(frozen.get<"daemon.port">() == 48300);
  CHECK(frozen.get<"daemon.replay">() == false);
  CHECK(frozen.get<"daemon.log_level">() == "info");
  CHECK(frozen.origin<"daemon.port">() == cfg::source::environment);
  CHECK(frozen.origin<"daemon.log_level">() == cfg::source::built_in);
}

TEST_CASE("apply_environment reports an invalid value under the offending variable name", "[config][loader]") {
  fake_environment environment;
  environment.variables_["TEST_DAEMON_PORT"] = "not-a-port";

  test_builder assembling;
  const auto   applied = assembling.apply_environment("TEST_", environment.lookup());
  REQUIRE_FALSE(applied);
  CHECK(applied.error().code() == cfg::error_code::invalid_configuration);
  CHECK(applied.error().message().find("TEST_DAEMON_PORT") != std::string_view::npos);
}

TEST_CASE("later sources win: file, then environment, then invocation", "[config][loader]") {
  fake_environment environment;
  environment.variables_["TEST_DAEMON_PORT"]      = "48400";
  environment.variables_["TEST_DAEMON_LOG_LEVEL"] = "warn";

  test_builder assembling;
  REQUIRE(assembling.apply_json(R"({"daemon": {"port": 48100, "log_level": "debug", "replay": false}})"));
  REQUIRE(assembling.apply_environment("TEST_", environment.lookup()));
  REQUIRE(assembling.set("daemon.port", std::int64_t{48500}));

  const auto frozen = std::move(assembling).freeze();
  CHECK(frozen.get<"daemon.port">() == 48500);
  CHECK(frozen.origin<"daemon.port">() == cfg::source::invocation);
  CHECK(frozen.get<"daemon.log_level">() == "warn");
  CHECK(frozen.origin<"daemon.log_level">() == cfg::source::environment);
  CHECK(frozen.get<"daemon.replay">() == false);
  CHECK(frozen.origin<"daemon.replay">() == cfg::source::file);
}

TEST_CASE("floating text overrides must be finite", "[config][loader]") {
  cfg::builder<test_schema> assembling;
  CHECK_FALSE(assembling.set_text("model.temperature", "inf"));
  CHECK_FALSE(assembling.set_text("model.temperature", "infinity"));
  CHECK_FALSE(assembling.set_text("model.temperature", "nan"));
  CHECK(assembling.set_text("model.temperature", "0.25"));
}

TEST_CASE("to_json_overrides round-trips the applied overrides", "[config][loader][json]") {
  cfg::builder<test_schema> assembling;
  REQUIRE(assembling.apply_json(R"({"daemon": {"port": 48100, "replay": false}})"));
  REQUIRE(assembling.set("model.temperature", 0.25));
  const auto frozen = std::move(assembling).freeze();

  const auto overrides = cfg::to_json_overrides(frozen);
  REQUIRE(overrides.has_value());
  CHECK(*overrides == R"({"daemon":{"port":48100,"replay":false},"model":{"temperature":0.25}})");

  // The emitted document is itself a valid override file.
  cfg::builder<test_schema> reloaded_builder;
  REQUIRE(reloaded_builder.apply_json(*overrides));
  const auto reloaded = std::move(reloaded_builder).freeze();
  CHECK(reloaded.get<"daemon.port">() == 48100);
  CHECK(reloaded.get<"daemon.replay">() == false);
  CHECK(reloaded.get<"model.temperature">() == 0.25);
  CHECK(reloaded.get<"daemon.log_level">() == "info");

  // include_defaults emits every entry; a pristine view emits no overrides.
  const auto full = cfg::to_json_overrides(frozen, true);
  REQUIRE(full.has_value());
  CHECK(full->find("log_level") != std::string::npos);
  cfg::builder<test_schema> pristine;
  CHECK(cfg::to_json_overrides(std::move(pristine).freeze()) == "{}");
}

// ---------------------------------------------------------------------------
// item 16: apply_json with a real float literal and a beyond-range integer
// ---------------------------------------------------------------------------

TEST_CASE("apply_json with a real float literal succeeds and a big integer is rejected",
          "[config][loader]") {
  // A JSON floating-point literal (not an integer) must land as double.
  {
    test_builder assembling;
    const auto   applied = assembling.apply_json(R"({"model": {"temperature": 0.25}})");
    REQUIRE(applied);
    const auto frozen = std::move(assembling).freeze();
    CHECK(frozen.get<"model.temperature">() == 0.25);
    CHECK(frozen.origin<"model.temperature">() == cfg::source::file);
  }

  // A number that parses successfully as unsigned_integer (beyond int64 but within
  // uint64) must be rejected with a diagnostic about the signed 64-bit range.
  // NOTE: numbers fully beyond uint64 (e.g. 10^20) cause simdjson to return
  // INVALID_NUMBER/BIGINT_ERROR which maps to parse_failed in the facade, so
  // they produce a parse error rather than the "outside the signed 64-bit integer
  // range" message. 2^63 = 9223372036854775808 fits in uint64 and is classified
  // as unsigned_integer, which triggers the correct diagnostic in walk_json_object.
  {
    test_builder assembling;
    const auto   applied =
        assembling.apply_json(R"({"daemon": {"port": 9223372036854775808}})");
    REQUIRE_FALSE(applied);
    CHECK(applied.error().code() == cfg::error_code::invalid_configuration);
    CHECK(applied.error().message().find("outside the signed 64-bit integer range") !=
          std::string_view::npos);
  }
}

// ---------------------------------------------------------------------------
// item 17: apply_json_file on an unreadable file yields io error with path
// ---------------------------------------------------------------------------

TEST_CASE("apply_json_file on an unreadable file yields io error with path in the message",
          "[config][loader]") {
  if (::geteuid() == 0) {
    SKIP("running as root; permission bits do not restrict access");
  }

  const temporary_directory directory("loader-unreadable");
  const auto                path = directory.path() / "secret.json";
  write_file(path, R"({"daemon": {"port": 48100}})");

  // Remove all permissions so the file exists but cannot be opened.
  std::filesystem::permissions(path, std::filesystem::perms::none);

  test_builder assembling;
  const auto   result = assembling.apply_json_file(path);

  // Restore permissions so the directory cleanup can remove the file.
  std::filesystem::permissions(path, std::filesystem::perms::owner_read |
                                         std::filesystem::perms::owner_write);

  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code() == cfg::error_code::io);
  CHECK(result.error().message().find(path.string()) != std::string_view::npos);
}

// ---------------------------------------------------------------------------
// item 18: apply_environment with the real process environment via getenv
// ---------------------------------------------------------------------------

TEST_CASE("apply_environment uses the real process environment when no lookup is given",
          "[config][loader]") {
  // Inject a known value directly into the process environment.
  ::setenv("ETCTEST_DAEMON_PORT", "48200", 1);

  test_builder assembling;
  const auto   applied = assembling.apply_environment("ETCTEST_");

  ::unsetenv("ETCTEST_DAEMON_PORT");  // clean up before any CHECK

  REQUIRE(applied);
  const auto frozen = std::move(assembling).freeze();
  CHECK(frozen.get<"daemon.port">() == 48200);
  CHECK(frozen.origin<"daemon.port">() == cfg::source::environment);
}

// ---------------------------------------------------------------------------
// item 19: empty JSON object {} and {"daemon":{}} → success, zero overrides
// ---------------------------------------------------------------------------

TEST_CASE("empty json objects succeed with zero overrides and all origins built_in",
          "[config][loader]") {
  // Completely empty document: no keys present.
  {
    test_builder assembling;
    REQUIRE(assembling.apply_json("{}"));
    const auto frozen = std::move(assembling).freeze();
    CHECK(frozen.origin<"daemon.port">() == cfg::source::built_in);
    CHECK(frozen.origin<"daemon.log_level">() == cfg::source::built_in);
    CHECK(frozen.origin<"daemon.replay">() == cfg::source::built_in);
    CHECK(frozen.origin<"model.temperature">() == cfg::source::built_in);
    CHECK(frozen.get<"daemon.port">() == 47932);  // schema default unchanged
  }

  // Non-empty top-level object but empty nested object: still no overrides.
  {
    test_builder assembling;
    REQUIRE(assembling.apply_json(R"({"daemon": {}})"));
    const auto frozen = std::move(assembling).freeze();
    CHECK(frozen.origin<"daemon.port">() == cfg::source::built_in);
    CHECK(frozen.origin<"daemon.replay">() == cfg::source::built_in);
    CHECK(frozen.get<"daemon.port">() == 47932);
  }
}

// ---------------------------------------------------------------------------
// item 20: empty env var string — accepted by string entries, rejected by integer
// ---------------------------------------------------------------------------

TEST_CASE("empty env var string is accepted by string entries and rejected by integer entries",
          "[config][loader]") {
  // String kind: the empty string is a valid string value.
  {
    fake_environment env;
    env.variables_["TEST_DAEMON_LOG_LEVEL"] = "";
    test_builder assembling;
    REQUIRE(assembling.apply_environment("TEST_", env.lookup()));
    const auto frozen = std::move(assembling).freeze();
    CHECK(frozen.get<"daemon.log_level">() == "");
    CHECK(frozen.origin<"daemon.log_level">() == cfg::source::environment);
  }

  // Integer kind: empty string cannot be parsed as int64 → invalid_configuration.
  {
    fake_environment env;
    env.variables_["TEST_DAEMON_PORT"] = "";
    test_builder assembling;
    const auto   applied = assembling.apply_environment("TEST_", env.lookup());
    REQUIRE_FALSE(applied);
    CHECK(applied.error().code() == cfg::error_code::invalid_configuration);
    CHECK(applied.error().message().find("TEST_DAEMON_PORT") != std::string_view::npos);
  }
}

// ---------------------------------------------------------------------------
// item 21: set_text strictness for whitespace and plus sign
// ---------------------------------------------------------------------------

TEST_CASE("set_text rejects leading whitespace trailing whitespace and plus sign for integers",
          "[config][loader]") {
  // Leading space: from_chars starts at the space character, which is not a
  // digit, so parsing fails immediately.
  {
    test_builder assembling;
    const auto   result = assembling.set_text("daemon.port", " 48100");
    REQUIRE_FALSE(result);
    CHECK(result.error().code() == cfg::error_code::invalid_configuration);
  }

  // Trailing space: from_chars parses "48100" then stops; ptr != end → rejected.
  {
    test_builder assembling;
    const auto   result = assembling.set_text("daemon.port", "48100 ");
    REQUIRE_FALSE(result);
    CHECK(result.error().code() == cfg::error_code::invalid_configuration);
  }

  // Plus sign: from_chars does not accept a '+' prefix for integers → rejected.
  {
    test_builder assembling;
    const auto   result = assembling.set_text("daemon.port", "+5");
    REQUIRE_FALSE(result);
    CHECK(result.error().code() == cfg::error_code::invalid_configuration);
  }
}

// ---------------------------------------------------------------------------
// item 22: context prefix "inline configuration" in validator and kind errors
// ---------------------------------------------------------------------------

TEST_CASE("apply_json errors carry the inline-configuration context prefix", "[config][loader]") {
  // Validator rejection: port 70000 is out of the 1–65535 range.
  {
    test_builder assembling;
    const auto   result = assembling.apply_json(R"({"daemon": {"port": 70000}})");
    REQUIRE_FALSE(result);
    CHECK(result.error().code() == cfg::error_code::invalid_configuration);
    // The default context is "inline configuration".
    CHECK(result.error().message().find("inline configuration") != std::string_view::npos);
  }

  // Kind mismatch: port given as a string instead of integer.
  {
    test_builder assembling;
    const auto   result = assembling.apply_json(R"({"daemon": {"port": "x"}})");
    REQUIRE_FALSE(result);
    CHECK(result.error().code() == cfg::error_code::invalid_configuration);
    CHECK(result.error().message().find("inline configuration") != std::string_view::npos);
  }
}
