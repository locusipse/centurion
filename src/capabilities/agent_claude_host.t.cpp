// The Claude Code companion check: the flags the runner passes are listed by the installed `claude`,
// and a version other than the one that last passed the live check is reported as a warning. No model is called.
#include <catch2/catch_test_macros.hpp>

#include <cstdio>
#include <cstdlib>

import std;
import centurion.capabilities.agent_contract;

namespace {

namespace contract = centurion::capabilities::agent_contract;

auto output(std::string const& command) -> std::string {
  auto* pipe = ::popen(command.c_str(), "r");
  if (pipe == nullptr) {
    return {};
  }
  auto text   = std::string{};
  auto buffer = std::array<char, 4096>{};
  for (auto read = std::size_t{}; (read = std::fread(buffer.data(), 1, buffer.size(), pipe)) > 0;) {
    text.append(buffer.data(), read);
  }
  ::pclose(pipe);
  return text;
}

auto help_with_every_flag() -> std::string {
  auto help = std::string{"Usage: claude [options] [command] [prompt]\n\nOptions:\n"};
  for (auto const flag : contract::claude_runner_flags) {
    help += "  ";
    help += flag;
    help += " <value>   what it does\n";
  }
  return help;
}

} // namespace

TEST_CASE("Every flag a Claude call passes is on the runner's flag list", "[host][agent_contract][claude-host]") {
  constexpr auto limits =
      R"({"repository":"/work/repo","vendors":["claude"],"models":{"claude":["haiku"]},"efforts":{"claude":["low"]},"tools":["Read","Grep","Glob","Edit","Write"],"max_budget_usd":1,"max_deadline_ms":1200000,"commands":{"claude":{"prefixes":[["make","test"]]}}})";
  auto const granted = contract::validate_limits(limits);
  REQUIRE(granted.has_value());
  auto const call = contract::validate_input(
      R"({"contract":2,"vendor":"claude","prompt":"p","model":"haiku","effort":"low","max_budget_usd":0.5,"deadline_ms":5000,"commands":true,"system":"s","schema":{"type":"object"}})",
      *granted);
  REQUIRE(call.has_value());
  auto const args = contract::argv("/opt/bin/claude", *call, {"/calls/c1", {}});
  for (auto const& arg : args) {
    if (arg == "--") {
      break;
    }
    if (!arg.starts_with("--")) {
      continue;
    }
    auto const name = std::string_view{arg}.substr(0, arg.find('='));
    CAPTURE(name);
    CHECK(std::ranges::find(contract::claude_runner_flags, name) != contract::claude_runner_flags.end());
  }
}

TEST_CASE("A help text without a runner flag names it", "[host][agent_contract][claude-host]") {
  auto const full = help_with_every_flag();
  CHECK(contract::missing_claude_flags(full).empty());

  auto       without = full;
  auto const at      = without.find("  --restricted ");
  REQUIRE(at != std::string::npos);
  without.erase(at, without.find('\n', at) - at + 1);
  CHECK(contract::missing_claude_flags(without) == std::vector<std::string_view>{"--restricted"});

  // A longer flag that starts with a runner flag's name does not count as it.
  auto       longer = full;
  auto const tools  = longer.find("  --tools ");
  REQUIRE(tools != std::string::npos);
  longer.replace(tools, std::string_view{"  --tools "}.size(), "  --toolsets ");
  CHECK(contract::missing_claude_flags(longer) == std::vector<std::string_view>{"--tools"});
}

TEST_CASE("Only the live-checked version counts as checked", "[host][agent_contract][claude-host]") {
  auto const checked = std::string{contract::claude_live_checked_version};
  CHECK(contract::claude_version_live_checked(checked + " (Claude Code)\n"));
  CHECK(contract::claude_version_live_checked(checked));
  CHECK_FALSE(contract::claude_version_live_checked("2.1.342 (Claude Code)\n"));
  CHECK_FALSE(contract::claude_version_live_checked(checked + "1 (Claude Code)"));
  CHECK_FALSE(contract::claude_version_live_checked(""));
}

// The companion check itself, where Claude Code is installed: a missing flag fails; a version that has not passed the
// live check warns and names the check to run.
TEST_CASE("the installed claude has the flags the runner passes", "[host][agent][claude-host]") {
  auto claude = std::string{};
  if (auto const* named = std::getenv("CENTURION_CLAUDE"); named != nullptr && *named != '\0') {
    claude = named;
  } else {
    claude = output("command -v claude 2>/dev/null");
    while (!claude.empty() && claude.back() == '\n') {
      claude.pop_back();
    }
  }
  if (claude.empty() || !std::filesystem::exists(claude)) {
    SKIP("claude is not installed on this host");
  }
  auto const quoted = "'" + claude + "'";
  auto const help   = output(quoted + " --help 2>/dev/null");
  REQUIRE_FALSE(help.empty());
  auto const missing = contract::missing_claude_flags(help);
  for (auto const flag : missing) {
    CAPTURE(flag);
    CHECK(flag.empty());
  }
  auto const version = output(quoted + " --version 2>/dev/null");
  if (!contract::claude_version_live_checked(version)) {
    WARN("Claude Code " << version << " has not passed the live check (last checked: " << contract::claude_live_checked_version
                        << "). Run `make live-check-claude OUT=<dir>` when you mean to: it calls the model and costs money.");
  }
}
