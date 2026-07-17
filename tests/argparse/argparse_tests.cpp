#include <catch2/catch_test_macros.hpp>
#include <cstdlib>

import centurion.argparse;
import std;

namespace {

namespace argparse = centurion::argparse;

auto tokens(std::initializer_list<std::string_view> values) -> std::vector<std::string_view> {
  return {values};
}

TEST_CASE("options bind strings, numbers, and flags", "[argparse]") {
  argparse::command root("tool", "test tool");
  std::string       name;
  bool              verbose = false;
  unsigned short    port    = 0;
  root.add_option("--name", name, "a name");
  root.add_flag("--verbose", verbose, "verbosity");
  root.add_option("--port", port, "a port");

  const auto arguments = tokens({"--name", "value with spaces", "--verbose", "--port", "47932"});
  REQUIRE(root.parse(arguments).has_value());
  CHECK(name == "value with spaces");
  CHECK(verbose);
  CHECK(port == 47932);
}

TEST_CASE("absent options leave their targets untouched", "[argparse]") {
  argparse::command          root("tool", "test tool");
  std::string                name = "default";
  std::optional<std::string> session;
  root.add_option("--name", name, "a name");
  root.add_option("--session", session, "a session");

  REQUIRE(root.parse({}).has_value());
  CHECK(name == "default");
  CHECK_FALSE(session.has_value());
}

TEST_CASE("out-of-range and non-positive numbers are rejected", "[argparse]") {
  argparse::command root("tool", "test tool");
  unsigned short    port     = 0;
  unsigned long     revision = 0;
  root.add_option("--port", port, "a port");
  root.add_option("--revision", revision, "a revision").positive();

  const auto overflow = root.parse(tokens({"--port", "70000"}));
  REQUIRE_FALSE(overflow.has_value());
  CHECK_FALSE(overflow.error().help_);

  argparse::command fresh("tool", "test tool");
  fresh.add_option("--revision", revision, "a revision").positive();
  const auto zero = fresh.parse(tokens({"--revision", "0"}));
  REQUIRE_FALSE(zero.has_value());
  CHECK_FALSE(zero.error().help_);
}

TEST_CASE("required options are enforced", "[argparse]") {
  argparse::command root("tool", "test tool");
  std::string       path;
  root.add_option("--path", path, "a path").required();

  const auto missing = root.parse({});
  REQUIRE_FALSE(missing.has_value());
  CHECK_FALSE(missing.error().help_);
  CHECK(missing.error().message_.contains("--path"));
}

TEST_CASE("unknown flags are rejected", "[argparse]") {
  argparse::command root("tool", "test tool");
  const auto        outcome = root.parse(tokens({"--nope"}));
  REQUIRE_FALSE(outcome.has_value());
  CHECK_FALSE(outcome.error().help_);
}

TEST_CASE("subcommands select and bind independently", "[argparse]") {
  argparse::command root("tool", "test tool");
  root.require_subcommand();
  auto&       start = root.add_subcommand("start", "start something");
  auto&       show  = root.add_subcommand("show", "show something");
  std::string input;
  std::string identifier;
  start.add_option("--input", input, "json input");
  show.add_option("run-id", identifier, "run to show").required();

  const auto outcome = root.parse(tokens({"start", "--input", "{}"}));
  REQUIRE(outcome.has_value());
  CHECK(start.parsed());
  CHECK_FALSE(show.parsed());
  CHECK(input == "{}");
}

TEST_CASE("required positionals bind and are enforced", "[argparse]") {
  argparse::command root("tool", "test tool");
  auto&             show = root.add_subcommand("show", "show something");
  std::string       identifier;
  show.add_option("run-id", identifier, "run to show").required();

  REQUIRE(root.parse(tokens({"show", "run-1234"})).has_value());
  CHECK(identifier == "run-1234");

  argparse::command fresh("tool", "test tool");
  auto&             fresh_show = fresh.add_subcommand("show", "show something");
  std::string       ignored;
  fresh_show.add_option("run-id", ignored, "run to show").required();
  CHECK_FALSE(fresh.parse(tokens({"show"})).has_value());
}

TEST_CASE("require_subcommand rejects a bare invocation", "[argparse]") {
  argparse::command root("tool", "test tool");
  root.require_subcommand();
  root.add_subcommand("start", "start something");
  CHECK_FALSE(root.parse({}).has_value());
  CHECK_FALSE(root.parse(tokens({"unknown-verb"})).has_value());
}

TEST_CASE("help is a distinct successful outcome", "[argparse]") {
  argparse::command root("tool", "the tool synopsis");
  auto&             start = root.add_subcommand("start", "start something");
  std::string       input;
  start.add_option("--input", input, "json input");

  const auto root_help = root.parse(tokens({"--help"}));
  REQUIRE_FALSE(root_help.has_value());
  CHECK(root_help.error().help_);
  CHECK(root_help.error().message_.contains("the tool synopsis"));
  CHECK(root_help.error().message_.contains("start"));
}

TEST_CASE("environment variables provide fallback values", "[argparse]") {
  ::setenv("CENTURION_ARGPARSE_TEST_URL", "http://localhost:1", 1);
  ::setenv("CENTURION_ARGPARSE_TEST_HOSTS", "a,b,c", 1);

  argparse::command        root("tool", "test tool");
  std::string              url;
  std::vector<std::string> hosts;
  root.add_option("--url", url, "base url").envname("CENTURION_ARGPARSE_TEST_URL");
  root.add_option("--host", hosts, "trusted hosts").envname("CENTURION_ARGPARSE_TEST_HOSTS").delimiter(',');

  REQUIRE(root.parse({}).has_value());
  CHECK(url == "http://localhost:1");
  CHECK(hosts == std::vector<std::string>{"a", "b", "c"});

  argparse::command overridden("tool", "test tool");
  overridden.add_option("--url", url, "base url").envname("CENTURION_ARGPARSE_TEST_URL");
  REQUIRE(overridden.parse(tokens({"--url", "http://flag-wins:2"})).has_value());
  CHECK(url == "http://flag-wins:2");

  ::unsetenv("CENTURION_ARGPARSE_TEST_URL");
  ::unsetenv("CENTURION_ARGPARSE_TEST_HOSTS");
}

TEST_CASE("paths preserve spaces", "[argparse]") {
  argparse::command                    root("tool", "test tool");
  std::filesystem::path                database;
  std::optional<std::filesystem::path> config;
  root.add_option("--database", database, "database path");
  root.add_option("--config-dir", config, "config directory");

  REQUIRE(root.parse(tokens({"--database", "/tmp/name with spaces.db", "--config-dir", "/tmp/dir with spaces"})).has_value());
  CHECK(database == std::filesystem::path("/tmp/name with spaces.db"));
  REQUIRE(config.has_value());
  CHECK(*config == std::filesystem::path("/tmp/dir with spaces"));
}

} // namespace
