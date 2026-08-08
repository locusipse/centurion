/**
 * @file
 * @brief Verifies the validated startup configuration surface for workspace tooling.
 *
 * The suite exercises the GAP-011 precedence order across the built-in, file, environment, and invocation tiers,
 * fail-closed schema validation against the compiled ceilings, the redacted bounded diagnostic, and the reload gate
 * that enforces each key's startup-only-versus-snapshotted classification.
 */
#include <catch2/catch_test_macros.hpp>

import centurion.daemon.workspace_tool_config;
import centurion.store;
import etc.config;
import std;

namespace {

namespace ecfg   = etc::config;
namespace policy = centurion::daemon::config_policy;

// The workspace-tool entries as the daemon layers them, on their own so the
// suite exercises exactly the surface this task owns.
constexpr ecfg::schema<policy::workspace_tool_entry_count> tool_schema{policy::workspace_tool_entries};
static_assert(tool_schema.is_valid());

// A settled environment lookup, so the environment tier is exercised without
// touching the real process environment.
auto lookup_of(std::map<std::string, std::string> bindings) -> ecfg::environment_lookup {
  return [bindings = std::move(bindings)](const std::string& name) -> std::optional<std::string> {
    const auto found = bindings.find(name);
    return found == bindings.end() ? std::nullopt : std::optional<std::string>{found->second};
  };
}

auto resolved(ecfg::builder<tool_schema>&& assembling) -> policy::workspace_tool_settings {
  return policy::workspace_tool_settings_from(std::move(assembling).freeze());
}

} // namespace

TEST_CASE("built-in workspace-tool defaults are the compiled ceilings and admit nothing", "[daemon][config][workspace]") {
  const auto settings = resolved(ecfg::builder<tool_schema>{});

  // Configuring nothing must leave behavior exactly as it is today: the surface
  // is off, and every ceiling equals the value the store already compiles in.
  CHECK_FALSE(settings.enabled_);
  CHECK_FALSE(settings.write_enabled_);
  CHECK(settings.read_limits_ == centurion::store::workspace_read_tool_limits{});
}

// Decision 926: mutation gets a key of its own rather than riding the read
// surface's. The two assertions that matter are that enabling the surface leaves
// write off -- an upgrade of a deployment that had only ever wanted read tooling
// must not begin advertising write -- and that enabling write is expressible.
TEST_CASE("the mutation opt-in is a separate key that the read surface's does not set", "[daemon][config][workspace][mutation]") {
  CHECK(policy::classify_workspace_tool_key("workspace.tools.write.enabled") == policy::reload_class::startup_only);

  ecfg::builder<tool_schema> surface_only;
  REQUIRE(surface_only.apply_json(R"({"workspace":{"tools":{"enabled":true}}})", "user configuration"));
  const auto without_write = resolved(std::move(surface_only));
  CHECK(without_write.enabled_);
  CHECK_FALSE(without_write.write_enabled_);

  ecfg::builder<tool_schema> both;
  REQUIRE(both.apply_json(R"({"workspace":{"tools":{"enabled":true,"write":{"enabled":true}}}})", "user configuration"));
  const auto with_write = resolved(std::move(both));
  CHECK(with_write.enabled_);
  CHECK(with_write.write_enabled_);

  // The derived environment variable names the same setting, and a non-boolean is
  // refused exactly as the read surface's opt-in is.
  ecfg::builder<tool_schema> environment;
  REQUIRE(environment.apply_environment("CENTURION_", lookup_of({{"CENTURION_WORKSPACE_TOOLS_WRITE_ENABLED", "true"}})));
  CHECK(resolved(std::move(environment)).write_enabled_);

  ecfg::builder<tool_schema> mistyped;
  CHECK_FALSE(mistyped.set("workspace.tools.write.enabled", std::int64_t{1}));
  CHECK_FALSE(resolved(std::move(mistyped)).write_enabled_);
}

TEST_CASE("each tier overrides the one below it", "[daemon][config][workspace]") {
  ecfg::builder<tool_schema> assembling;

  REQUIRE(assembling.apply_json(R"({"workspace":{"tools":{"enabled":true,"read":{"max_read_bytes":4096)"
                                R"(,"deadline_ms":9000}}}})",
                                "user configuration"));
  REQUIRE(assembling.apply_environment("CENTURION_", lookup_of({{"CENTURION_WORKSPACE_TOOLS_READ_MAX_READ_BYTES", "2048"}})));
  REQUIRE(assembling.set("workspace.tools.read.max_read_bytes", std::int64_t{1024}));

  const auto effective = std::move(assembling).freeze();
  const auto settings  = policy::workspace_tool_settings_from(effective);

  // built-in < file < environment < invocation, each level overriding the last.
  CHECK(settings.read_limits_.maximum_read_bytes_ == 1024U);
  CHECK(effective.get<"workspace.tools.read.max_read_bytes">() == 1024);
  CHECK(effective.origin<"workspace.tools.read.max_read_bytes">() == ecfg::source::invocation);

  // A key only the file tier sets keeps the file's value; an unset key keeps
  // its built-in default.
  CHECK(settings.read_limits_.read_deadline_ == std::chrono::milliseconds{9000});
  CHECK(effective.origin<"workspace.tools.read.deadline_ms">() == ecfg::source::file);
  CHECK(settings.enabled_);
  CHECK(effective.origin<"workspace.tools.read.max_path_bytes">() == ecfg::source::built_in);
}

TEST_CASE("a ceiling above the compiled default fails closed at every tier", "[daemon][config][workspace]") {
  // Policy may lower a frozen limit but never raise it. Rejecting the value
  // where it is configured means startup fails rather than the store refusing
  // the definition far from the cause.
  SECTION("file tier") {
    ecfg::builder<tool_schema> assembling;
    CHECK_FALSE(assembling.apply_json(R"({"workspace":{"tools":{"read":{"max_read_bytes":262145}}}})", "user configuration"));
  }
  SECTION("environment tier") {
    ecfg::builder<tool_schema> assembling;
    CHECK_FALSE(
        assembling.apply_environment("CENTURION_", lookup_of({{"CENTURION_WORKSPACE_TOOLS_READ_MAX_READ_BYTES", "262145"}})));
  }
  SECTION("invocation tier") {
    ecfg::builder<tool_schema> assembling;
    CHECK_FALSE(assembling.set("workspace.tools.read.max_read_bytes", std::int64_t{262145}));
  }
}

TEST_CASE("a zero, negative, or wrongly typed ceiling is rejected", "[daemon][config][workspace]") {
  ecfg::builder<tool_schema> assembling;

  CHECK_FALSE(assembling.set("workspace.tools.read.max_read_bytes", std::int64_t{0}));
  CHECK_FALSE(assembling.set("workspace.tools.read.deadline_ms", std::int64_t{-1}));
  CHECK_FALSE(assembling.set("workspace.tools.read.max_path_bytes", std::string{"4096"}));
  CHECK_FALSE(assembling.set("workspace.tools.enabled", std::int64_t{1}));
  CHECK_FALSE(assembling.apply_json(R"({"workspace":{"tools":{"reed":{"max_read_bytes":16}}}})", "user configuration"));

  // Nothing partially applied: every rejection left the defaults intact.
  CHECK(resolved(std::move(assembling)) == policy::workspace_tool_settings{});
}

TEST_CASE("a resolved ceiling is always one the store will accept", "[daemon][config][workspace]") {
  ecfg::builder<tool_schema> assembling;
  REQUIRE(assembling.apply_json(R"({"workspace":{"tools":{"read":{"max_path_bytes":1,"max_read_bytes":1)"
                                R"(,"max_result_bytes":1,"max_sequential_calls_per_turn":1)"
                                R"(,"max_continuations_per_turn":1,"deadline_ms":1)"
                                R"(,"blocking_queue_admission_ms":1}}}})",
                                "user configuration"));

  const auto  limits   = resolved(std::move(assembling)).read_limits_;
  const auto& ceilings = policy::workspace_read_ceilings;

  CHECK(limits.maximum_path_bytes_ == 1U);
  CHECK(limits.maximum_path_bytes_ <= ceilings.maximum_path_bytes_);
  CHECK(limits.maximum_read_bytes_ <= ceilings.maximum_read_bytes_);
  CHECK(limits.maximum_result_bytes_ <= ceilings.maximum_result_bytes_);
  CHECK(limits.maximum_sequential_calls_per_turn_ <= ceilings.maximum_sequential_calls_per_turn_);
  CHECK(limits.maximum_continuations_per_turn_ <= ceilings.maximum_continuations_per_turn_);
  CHECK(limits.read_deadline_ == std::chrono::milliseconds{1});
  CHECK(limits.blocking_queue_admission_ == std::chrono::milliseconds{1});
}

TEST_CASE("every declared key carries a reload classification", "[daemon][config][workspace]") {
  CHECK(policy::classify_workspace_tool_key("workspace.tools.enabled") == policy::reload_class::startup_only);
  CHECK(policy::classify_workspace_tool_key("workspace.tools.read.max_read_bytes") == policy::reload_class::snapshotted);
  CHECK_FALSE(policy::classify_workspace_tool_key("port").has_value());
  CHECK_FALSE(policy::classify_workspace_tool_key("workspace.tools").has_value());

  for (const auto& declared : policy::workspace_tool_entries) {
    CHECK(policy::classify_workspace_tool_key(declared.key_).has_value());
  }
}

TEST_CASE("a configuration diagnostic discloses neither host path, value, nor unknown key", "[daemon][config][workspace]") {
  constexpr std::array declared{std::string_view{"port"}, std::string_view{"workspace.tools.read.max_read_bytes"},
                                std::string_view{"workspace.tools.enabled"}};

  SECTION("a declared key is named, and nothing around it survives") {
    const ecfg::error failure{ecfg::error_code::invalid_configuration,
                              "/Users/operator/.centurion/config: value for "
                              "\"workspace.tools.read.max_read_bytes\" was rejected by its validator"};
    const auto        diagnostic = policy::redact_configuration_diagnostic(failure, declared);

    CHECK(diagnostic.contains("workspace.tools.read.max_read_bytes"));
    CHECK_FALSE(diagnostic.contains("/Users/operator"));
    CHECK_FALSE(diagnostic.contains(".centurion"));
    CHECK(diagnostic.size() <= policy::maximum_configuration_diagnostic_bytes);
  }

  SECTION("an undeclared key an operator or attacker chose is never echoed") {
    const ecfg::error failure{ecfg::error_code::invalid_configuration,
                              "/home/operator/.centurion/config: unknown configuration key \"api_key_hunter2\""};
    const auto        diagnostic = policy::redact_configuration_diagnostic(failure, declared);

    CHECK_FALSE(diagnostic.contains("api_key_hunter2"));
    CHECK_FALSE(diagnostic.contains("/home/operator"));
    CHECK(diagnostic == "configuration is invalid: a configuration value failed schema validation");
  }

  SECTION("a rejected value is never echoed") {
    const ecfg::error failure{ecfg::error_code::invalid_configuration,
                              "\"port\": cannot parse \"s3cret-looking-text\" as integer"};
    const auto        diagnostic = policy::redact_configuration_diagnostic(failure, declared);

    CHECK(diagnostic.contains("\"port\""));
    CHECK_FALSE(diagnostic.contains("s3cret-looking-text"));
  }

  SECTION("an unreadable source is classified without naming it") {
    const ecfg::error failure{ecfg::error_code::io, "failed to open /Users/operator/.centurion/config"};
    const auto        diagnostic = policy::redact_configuration_diagnostic(failure, declared);

    CHECK(diagnostic == "configuration is invalid: a configuration source could not be read");
  }

  SECTION("the longest matching declared key wins over a prefix of it") {
    constexpr std::array ambiguous{std::string_view{"workspace.tools"}, std::string_view{"workspace.tools.enabled"}};
    const ecfg::error    failure{ecfg::error_code::invalid_configuration,
                                 "\"workspace.tools\" and \"workspace.tools.enabled\" both appear"};

    CHECK(policy::redact_configuration_diagnostic(failure, ambiguous).contains("workspace.tools.enabled"));
  }
}
