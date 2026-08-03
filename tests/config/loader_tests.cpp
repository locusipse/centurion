/**
 * @file
 * @brief Verifies layered typed configuration loading through the `etc` adapter.
 *
 * The suite checks source precedence, provenance, parse failures, and closed-key behavior that daemon configuration
 * composition relies on before constructing runtime policy.
 */
#include <catch2/catch_test_macros.hpp>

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
              std::format("centurion-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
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
