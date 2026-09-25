// @file limits_tests.cpp
// @brief Per-child resource ceilings established between fork and exec (tasks 5799/6585).
//
// A ceiling is only worth anything if the KERNEL has it, so these cases ask
// the child what limits it is actually running under, and one of them provokes
// a real violation. Asserting that the supervisor stored the numbers we passed
// it would prove nothing about containment.

#include <catch2/catch_test_macros.hpp>
#include <csignal>
#include <fcntl.h>
#include <unistd.h>

import centurion.exec;
import std;

namespace {

using centurion::exec::command_request;
using centurion::exec::default_limits;
using centurion::exec::disposition;
using centurion::exec::resource_limit;
using centurion::exec::resource_limits;
using centurion::exec::run;
using centurion::exec::workload_kind;

/** @brief A temp directory that removes itself. */
class scratch_directory {
  std::filesystem::path _root;

public:
  explicit scratch_directory(std::string_view tag)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-limits-{}-{}", tag, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root);
  }
  ~scratch_directory() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }
  scratch_directory(const scratch_directory&)                    = delete;
  auto operator=(const scratch_directory&) -> scratch_directory& = delete;

  [[nodiscard]] auto path() const -> const std::filesystem::path& {
    return _root;
  }

  [[nodiscard]] auto script(std::string_view name, std::string_view body) const -> std::filesystem::path {
    const auto file = _root / name;
    std::ofstream(file) << "#!/bin/sh\n" << body;
    std::filesystem::permissions(file, std::filesystem::perms::owner_all, std::filesystem::perm_options::add);
    return file;
  }
};

auto request_in(const scratch_directory& scratch, std::filesystem::path executable, std::vector<std::string> arguments)
    -> command_request {
  return command_request{.executable_        = std::move(executable),
                         .arguments_         = std::move(arguments),
                         .working_directory_ = scratch.path(),
                         .environment_       = {},
                         .deadline_          = std::chrono::seconds{30},
                         .termination_grace_ = std::chrono::milliseconds{250},
                         .output_limit_      = 1U << 16U,
                         .limits_            = {},
                         .transcript_        = std::nullopt,
                         .scratch_           = std::nullopt};
}

/** @brief Find what became of one requested ceiling. */
auto outcome_for(const std::vector<centurion::exec::limit_outcome>& limits, resource_limit which) -> std::optional<bool> {
  const auto found = std::ranges::find(limits, which, &centurion::exec::limit_outcome::limit_);
  if (found == limits.end()) {
    return std::nullopt;
  }
  return found->applied_;
}

/** @brief Split captured output into lines. */
auto lines_of(std::string_view text) -> std::vector<std::string> {
  std::vector<std::string> lines;
  for (const auto line : std::views::split(text, '\n')) {
    std::string value(line.begin(), line.end());
    if (!value.empty()) {
      lines.push_back(std::move(value));
    }
  }
  return lines;
}

/**
 * @brief Shell text that prints the process-count ceiling on bash and dash alike.
 *
 * `/bin/sh` is bash on macOS and dash on Debian. bash spells the ceiling
 * `ulimit -u`; dash rejects `-u` and spells it `-p`, which bash in turn uses
 * for the pipe size. Trying `-u` first and falling back reads RLIMIT_NPROC on
 * both, where either spelling alone reads nothing or the wrong limit.
 */
constexpr std::string_view print_process_ceiling = "{ ulimit -u 2>/dev/null || ulimit -p; }";

} // namespace

TEST_CASE("the child runs under the ceilings the request asked for", "[exec][limits][5799]") {
  // The child reports its OWN limits, so this is what the kernel established
  // for it rather than what the supervisor believes it sent.
  const scratch_directory scratch("reported");
  auto request    = request_in(scratch, "/bin/sh", {"-c", std::format("ulimit -t; ulimit -n; {}", print_process_ceiling)});
  request.limits_ = resource_limits{
      .cpu_time_            = std::chrono::seconds{77},
      .address_space_bytes_ = std::nullopt,
      .descriptors_         = 123U,
      .processes_           = 45U,
  };

  auto outcome = run(request);
  INFO((outcome.has_value() ? std::string{} : outcome.error().message_));
  REQUIRE(outcome.has_value());
  INFO(outcome->standard_output_);
  INFO(outcome->standard_error_);
  const auto reported = lines_of(outcome->standard_output_);
  REQUIRE(reported.size() == 3U);
  CHECK(reported[0] == "77");
  CHECK(reported[1] == "123");
  CHECK(reported[2] == "45");

  CHECK(outcome_for(outcome->limits_, resource_limit::cpu_time) == std::optional{true});
  CHECK(outcome_for(outcome->limits_, resource_limit::descriptors) == std::optional{true});
  CHECK(outcome_for(outcome->limits_, resource_limit::processes) == std::optional{true});
}

TEST_CASE("a ceiling the request did not set is left alone and not reported", "[exec][limits][5799]") {
  // An unset field means "do not touch", which is different from "unlimited".
  // Reporting it would claim a ceiling nobody established.
  const scratch_directory scratch("untouched");
  auto                    request = request_in(scratch, "/bin/sh", {"-c", "ulimit -n"});
  request.limits_                 = resource_limits{
      .cpu_time_            = std::nullopt,
      .address_space_bytes_ = std::nullopt,
      .descriptors_         = std::nullopt,
      .processes_           = std::nullopt,
  };

  auto outcome = run(request);
  REQUIRE(outcome.has_value());
  CHECK(outcome->limits_.empty());
  // And the child still has whatever the supervisor had, rather than nothing.
  CHECK_FALSE(outcome->standard_output_.empty());
}

TEST_CASE("a CPU ceiling is enforced by the kernel, not merely recorded", "[exec][limits][5799]") {
  // The case that separates "we called setrlimit" from "the child is actually
  // bounded": a spin loop with a one-second CPU ceiling must be killed by
  // SIGXCPU, and long before the 30s deadline that would otherwise end it.
  const scratch_directory scratch("cpu");
  const auto              spinner = scratch.script("spin.sh", "while : ; do : ; done\n");

  auto request    = request_in(scratch, spinner, {});
  request.limits_ = resource_limits{
      .cpu_time_            = std::chrono::seconds{1},
      .address_space_bytes_ = std::nullopt,
      .descriptors_         = std::nullopt,
      .processes_           = std::nullopt,
  };

  const auto started = std::chrono::steady_clock::now();
  auto       outcome = run(request);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  REQUIRE(outcome.has_value());

  // Killed by the kernel, not stopped by us: the deadline never expired.
  CHECK(outcome->disposition_ == disposition::signalled);
  CHECK(outcome->termination_signal_ == SIGXCPU);
  CHECK(elapsed < std::chrono::seconds{20});
}

TEST_CASE("a child that ignores SIGXCPU is bounded differently by each kernel", "[exec][limits][5799]") {
  // SIGXCPU can be caught or ignored, so the soft limit alone bounds nothing
  // against a child that chooses to. What happens next is the kernel's, and the
  // two differ (ADR-0066): Linux kills at the hard limit, which the supervisor
  // sets a grace period above the ceiling; macOS never kills at the hard limit,
  // so there only the supervisor's own deadline ends the child. Both are pinned
  // so a change on either side is noticed rather than assumed.
  const scratch_directory scratch("cpu-ignored");
  const auto              spinner = scratch.script("spin.sh", "trap '' XCPU\nwhile : ; do : ; done\n");

  auto request    = request_in(scratch, spinner, {});
  request.limits_ = resource_limits{
      .cpu_time_            = std::chrono::seconds{1},
      .address_space_bytes_ = std::nullopt,
      .descriptors_         = std::nullopt,
      .processes_           = std::nullopt,
  };
#ifdef __APPLE__
  request.deadline_ = std::chrono::seconds{3};
#endif

  const auto started = std::chrono::steady_clock::now();
  auto       outcome = run(request);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  REQUIRE(outcome.has_value());

#ifdef __APPLE__
  CHECK(outcome->disposition_ == disposition::timed_out);
#else
  CHECK(outcome->disposition_ == disposition::signalled);
  CHECK(outcome->termination_signal_ == SIGKILL);
#endif
  CHECK(elapsed < std::chrono::seconds{20});
}

TEST_CASE("a refused ceiling is recorded as not applied rather than hidden", "[exec][limits][6585]") {
  // macOS refuses RLIMIT_AS outright with EINVAL — there RLIMIT_AS is an alias
  // for RLIMIT_RSS. The command still runs, per the decision that a host which
  // cannot enforce a ceiling records that and proceeds; what it must not do is
  // report containment it does not have.
  const scratch_directory scratch("refused");
  auto                    request = request_in(scratch, "/bin/echo", {"ran"});
  request.limits_                 = resource_limits{
      .cpu_time_            = std::nullopt,
      .address_space_bytes_ = 512U * 1024U * 1024U,
      .descriptors_         = std::nullopt,
      .processes_           = std::nullopt,
  };

  auto outcome = run(request);
  REQUIRE(outcome.has_value());
  CHECK(outcome->standard_output_ == "ran\n");

  // Requested, so it is recorded either way — that is the point of recording.
  const auto applied = outcome_for(outcome->limits_, resource_limit::address_space);
  REQUIRE(applied.has_value());

#ifdef __APPLE__
  // Pinned rather than tolerated: if a future macOS starts honouring
  // RLIMIT_AS, this fails and the platform note above gets revisited instead
  // of quietly going stale.
  CHECK_FALSE(*applied);
#else
  CHECK(*applied);
#endif
}

TEST_CASE("the child inherits no descriptor the daemon left open", "[exec][limits][supervisor][5799]") {
  // `uv_spawn` used to close these for us, and the fork/exec path must not
  // lose it. A descriptor opened without FD_CLOEXEC — a database file, a
  // socket, a credential — would otherwise be handed to a command that has no
  // business holding it, and relying on every opener in the process to have
  // set FD_CLOEXEC is not a containment boundary.
  const scratch_directory scratch("descriptors");
  const auto              secret_path = scratch.path() / "secret";
  {
    std::ofstream out(secret_path);
    out << "must-not-be-readable-through-an-inherited-fd";
  }

  // Deliberately WITHOUT FD_CLOEXEC, which is the case that matters: a
  // CLOEXEC descriptor would close itself and prove nothing.
  const int leaked = ::open(secret_path.c_str(), O_RDONLY);
  REQUIRE(leaked >= 0);
  const auto flags = ::fcntl(leaked, F_GETFD);
  REQUIRE(flags >= 0);
  REQUIRE(::fcntl(leaked, F_SETFD, flags & ~FD_CLOEXEC) == 0);

  // Ask the child to read that exact descriptor number.
  auto request = request_in(scratch, "/bin/sh", {"-c", std::format("cat <&{} 2>/dev/null || echo NO-SUCH-FD", leaked)});
  auto outcome = run(request);
  ::close(leaked);

  REQUIRE(outcome.has_value());
  INFO(outcome->standard_output_);
  CHECK_FALSE(outcome->standard_output_.contains("must-not-be-readable"));
  CHECK(outcome->standard_output_.contains("NO-SUCH-FD"));
}

TEST_CASE("a provider agent gets more headroom than a plain command", "[exec][limits][6585]") {
  // An agent spawns tools and holds connections; that is its normal behaviour
  // rather than a symptom, so its ceilings are higher. They are still ceilings.
  const auto command = default_limits(workload_kind::command);
  const auto agent   = default_limits(workload_kind::provider_agent);

  REQUIRE(command.processes_.has_value());
  REQUIRE(agent.processes_.has_value());
  CHECK(*agent.processes_ > *command.processes_);

  REQUIRE(command.descriptors_.has_value());
  REQUIRE(agent.descriptors_.has_value());
  CHECK(*agent.descriptors_ > *command.descriptors_);

  // Higher, but still bounded: "more headroom" must not mean "no ceiling".
  CHECK(*agent.processes_ > 0U);
  CHECK(*agent.descriptors_ > 0U);
  REQUIRE(agent.cpu_time_.has_value());
  CHECK(agent.cpu_time_->count() > 0);

  SECTION("neither kind sets an address-space ceiling") {
    // It is measured in mappings rather than memory used, so a runtime that
    // reserves a large arena up front dies under a limit that reads as
    // generous. Opt-in for both.
    CHECK_FALSE(command.address_space_bytes_.has_value());
    CHECK_FALSE(agent.address_space_bytes_.has_value());
  }
}

TEST_CASE("the per-kind defaults are the ceilings the child actually gets", "[exec][limits][6585]") {
  // The defaults are only meaningful if they survive the trip into the child,
  // so this runs one rather than comparing two structs.
  const scratch_directory scratch("defaults");
  auto                    request = request_in(scratch, "/bin/sh", {"-c", std::format("ulimit -n; {}", print_process_ceiling)});
  request.limits_                 = default_limits(workload_kind::provider_agent);

  auto outcome = run(request);
  REQUIRE(outcome.has_value());
  INFO(outcome->standard_output_);
  const auto reported = lines_of(outcome->standard_output_);
  REQUIRE(reported.size() == 2U);

  const auto expected = default_limits(workload_kind::provider_agent);
  REQUIRE(expected.descriptors_.has_value());
  REQUIRE(expected.processes_.has_value());
  CHECK(reported[0] == std::format("{}", *expected.descriptors_));
  CHECK(reported[1] == std::format("{}", *expected.processes_));
}
