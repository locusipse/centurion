// Tests for the fixture vendor executable (plan 1045 task 6595).
//
// The fixture always runs under the real supervisor, `centurion.exec`, because
// that is how the provider adapters will run it: a behaviour that only worked
// when launched some other way would test nothing the adapters rely on.

#include <catch2/catch_test_macros.hpp>
#include <cerrno>
#include <csignal>
#include <sys/types.h>

import centurion.exec;
import etc.json;
import std;

namespace {

using centurion::exec::command_outcome;
using centurion::exec::command_request;
using centurion::exec::disposition;
using centurion::exec::environment_entry;
using centurion::exec::run;
using centurion::exec::termination_confirmation;

/// A temp directory that removes itself.
class scratch_directory {
  std::filesystem::path _root;

public:
  explicit scratch_directory(std::string_view tag)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-fixture-vendor-{}-{}", tag, std::chrono::steady_clock::now().time_since_epoch().count())) {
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
};

auto run_fixture(const scratch_directory& scratch, std::vector<std::string> arguments,
                 std::chrono::milliseconds deadline = std::chrono::seconds{20}, std::size_t output_limit = 1U << 20U,
                 std::vector<environment_entry> environment = {}) -> command_outcome {
  auto outcome = run(command_request{.executable_        = CENTURION_FIXTURE_VENDOR,
                                     .arguments_         = std::move(arguments),
                                     .working_directory_ = scratch.path(),
                                     .environment_       = std::move(environment),
                                     .deadline_          = deadline,
                                     .termination_grace_ = std::chrono::milliseconds{250},
                                     .output_limit_      = output_limit,
                                     .limits_            = {},
                                     .transcript_        = std::nullopt,
                                     .scratch_           = std::nullopt});
  INFO((outcome.has_value() ? std::string{} : outcome.error().message_));
  REQUIRE(outcome.has_value());
  return std::move(*outcome);
}

/// One stream line flattened to `dotted.path -> scalar text`; arrays index by position.
using event = std::map<std::string, std::string>;

auto flatten(const etc::json::value& value, const std::string& prefix, event& into) -> void {
  if (auto object = value.get_object()) {
    for (const auto& member : *object) {
      flatten(member.value_, prefix.empty() ? std::string(member.key_) : std::format("{}.{}", prefix, member.key_), into);
    }
    return;
  }
  if (auto array = value.get_array()) {
    std::size_t index = 0;
    for (const auto& element : *array) {
      flatten(element, std::format("{}.{}", prefix, index++), into);
    }
    return;
  }
  if (auto text = value.get<std::string>()) {
    into[prefix] = *text;
  } else if (auto flag = value.get<bool>()) {
    into[prefix] = *flag ? "true" : "false";
  } else if (auto integer = value.get<std::int64_t>()) {
    into[prefix] = std::format("{}", *integer);
  } else if (auto number = value.get<double>()) {
    into[prefix] = std::format("{}", *number);
  } else {
    into[prefix] = "null";
  }
}

/// Every complete line of a stream, each required to be one JSON object.
auto events_of(std::string_view stream) -> std::vector<event> {
  std::vector<event> events;
  for (auto line : std::views::split(stream, '\n')) {
    const std::string_view text(line.begin(), line.end());
    if (text.empty()) {
      continue;
    }
    auto parsed = etc::json::document::parse(text);
    INFO(text);
    REQUIRE(parsed.has_value());
    event flat;
    flatten(parsed->root(), "", flat);
    events.push_back(std::move(flat));
  }
  return events;
}

auto field(const event& from, const std::string& path) -> std::string {
  const auto found = from.find(path);
  return found == from.end() ? std::string{"<absent>"} : found->second;
}

auto count_type(const std::vector<event>& events, std::string_view type) -> std::size_t {
  return static_cast<std::size_t>(
      std::ranges::count_if(events, [type](const event& each) { return field(each, "type") == type; }));
}

/// Whether the stream carries the object each shape's parser takes as proof of completion.
auto has_terminal(const std::vector<event>& events, std::string_view shape) -> bool {
  return shape == "claude" ? count_type(events, "result") > 0 : count_type(events, "turn.completed") > 0;
}

} // namespace

TEST_CASE("succeed ends on the shape's terminal object", "[fixture_vendor][6595]") {
  const scratch_directory scratch("succeed");
  for (const std::string shape : {"claude", "codex"}) {
    INFO(shape);
    const auto outcome = run_fixture(scratch, {"--shape", shape, "--behaviour", "succeed"});
    CHECK(outcome.disposition_ == disposition::exited);
    CHECK(outcome.exit_status_ == 0);
    const auto events = events_of(outcome.standard_output_);
    REQUIRE_FALSE(events.empty());
    // The terminal object is the LAST line: tech spec D4 freezes the parser to
    // taking the last one, so a fixture that wrote anything after it would
    // teach the adapters the wrong rule.
    if (shape == "claude") {
      CHECK(field(events.back(), "type") == "result");
      CHECK(field(events.back(), "is_error") == "false");
      CHECK(field(events.back(), "result") == "fixture reply");
      CHECK(field(events.back(), "session_id") == "fixture-session-0001");
      CHECK(field(events.back(), "usage.input_tokens") == "12");
      CHECK(field(events.front(), "subtype") == "init");
    } else {
      CHECK(field(events.back(), "type") == "turn.completed");
      CHECK(field(events.back(), "usage.output_tokens") == "7");
      CHECK(field(events.front(), "thread_id") == "fixture-thread-0001");
      CHECK(std::ranges::any_of(events, [](const event& each) {
        return field(each, "item.type") == "agent_message" && field(each, "item.text") == "fixture reply";
      }));
    }
  }
}

TEST_CASE("a Claude-shaped success carries the routine allowed rate-limit event", "[fixture_vendor][6595]") {
  // Every real Claude run reports its rate-limit status, and on success that
  // status is `allowed`. Blocked detection keyed on the event's mere presence
  // would call every run blocked; the fixture sends it so that regression fails.
  const scratch_directory scratch("allowed");
  const auto              events = events_of(run_fixture(scratch, {"--shape", "claude"}).standard_output_);
  REQUIRE(count_type(events, "rate_limit_event") == 1U);
  const auto telemetry =
      *std::ranges::find_if(events, [](const event& each) { return field(each, "type") == "rate_limit_event"; });
  CHECK(field(telemetry, "rate_limit_info.status") == "allowed");
}

TEST_CASE("blocked behaviours carry the structured status each vendor reports", "[fixture_vendor][6595]") {
  const scratch_directory scratch("blocked");
  SECTION("Claude: authentication") {
    const auto outcome = run_fixture(scratch, {"--shape", "claude", "--behaviour", "blocked-auth"});
    CHECK(outcome.exit_status_ == 1);
    const auto events = events_of(outcome.standard_output_);
    CHECK(field(events.back(), "type") == "result");
    CHECK(field(events.back(), "is_error") == "true");
    CHECK(field(events.back(), "api_error_status") == "401");
    CHECK(count_type(events, "rate_limit_event") == 0U);
  }
  SECTION("Claude: rate limit") {
    const auto events = events_of(run_fixture(scratch, {"--shape", "claude", "--behaviour", "blocked-rate"}).standard_output_);
    CHECK(field(events.back(), "api_error_status") == "429");
    const auto telemetry =
        std::ranges::find_if(events, [](const event& each) { return field(each, "type") == "rate_limit_event"; });
    REQUIRE(telemetry != events.end());
    CHECK(field(*telemetry, "rate_limit_info.status") == "rejected");
  }
  SECTION("Codex: authentication and rate limit") {
    for (const auto& [behaviour, status] : {std::pair{"blocked-auth", "401"}, std::pair{"blocked-rate", "429"}}) {
      INFO(behaviour);
      const auto outcome = run_fixture(scratch, {"--shape", "codex", "--behaviour", behaviour});
      CHECK(outcome.exit_status_ == 1);
      const auto events = events_of(outcome.standard_output_);
      CHECK(field(events.back(), "type") == "turn.failed");
      // Reconnect attempts arrive as `error` events too (as recorded from
      // codex-cli 0.157.0); the final one, just before turn.failed, is the verdict.
      REQUIRE(count_type(events, "error") >= 1U);
      const auto error =
          *std::ranges::find_if(events | std::views::reverse, [](const event& each) { return field(each, "type") == "error"; });
      CHECK(field(error, "message").contains(status));
      CHECK_FALSE(field(error, "message").starts_with("Reconnecting"));
      CHECK_FALSE(has_terminal(events, "codex"));
    }
  }
}

TEST_CASE("exit-zero-no-result exits cleanly without a terminal object", "[fixture_vendor][6595]") {
  // Exit status zero is recorded, never sufficient (tech spec D9): this is the
  // case that proves a parser does not treat a clean exit as success.
  const scratch_directory scratch("no-result");
  for (const std::string shape : {"claude", "codex"}) {
    INFO(shape);
    const auto outcome = run_fixture(scratch, {"--shape", shape, "--behaviour", "exit-zero-no-result"});
    CHECK(outcome.disposition_ == disposition::exited);
    CHECK(outcome.exit_status_ == 0);
    const auto events = events_of(outcome.standard_output_);
    CHECK_FALSE(events.empty());
    CHECK_FALSE(has_terminal(events, shape));
  }
}

TEST_CASE("crash dies on a signal after starting its stream", "[fixture_vendor][6595]") {
  const scratch_directory scratch("crash");
  for (const std::string shape : {"claude", "codex"}) {
    INFO(shape);
    const auto outcome = run_fixture(scratch, {"--shape", shape, "--behaviour", "crash"});
    CHECK(outcome.disposition_ == disposition::signalled);
    CHECK(outcome.termination_signal_ == SIGABRT);
    const auto events = events_of(outcome.standard_output_);
    CHECK_FALSE(events.empty());
    CHECK_FALSE(has_terminal(events, shape));
  }
}

TEST_CASE("hang outlives its deadline and takes its helper down with it", "[fixture_vendor][6595]") {
  // The helper shares the fixture's process group, so the deadline's group
  // signal must end it too — the "child and its helper" case the deadline
  // scenario is written around. The fixture records the helper's pid in its
  // working directory so this checks the process itself, not a proxy.
  const scratch_directory scratch("hang");
  for (const std::string shape : {"claude", "codex"}) {
    INFO(shape);
    const auto pid_file = scratch.path() / "fixture-helper.pid";
    std::filesystem::remove(pid_file);
    const auto outcome = run_fixture(scratch, {"--shape", shape, "--behaviour", "hang"}, std::chrono::seconds{1});
    CHECK(outcome.disposition_ == disposition::timed_out);
    CHECK(outcome.termination_ != termination_confirmation::unconfirmed);
    CHECK_FALSE(has_terminal(events_of(outcome.standard_output_), shape));

    REQUIRE(std::filesystem::exists(pid_file));
    pid_t helper = 0;
    std::ifstream(pid_file) >> helper;
    REQUIRE(helper > 0);
    bool gone = false;
    for (int attempt = 0; attempt < 250 && !gone; ++attempt) {
      gone = ::kill(helper, 0) != 0 && errno == ESRCH;
      if (!gone) {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
      }
    }
    CHECK(gone);
  }
}

TEST_CASE("succeed-then-hang has written its terminal object before the deadline", "[fixture_vendor][6595]") {
  // A terminal object parsed before the deadline wins over the timeout (tech
  // spec § Error classes); this is the stream that case is judged on.
  const scratch_directory scratch("succeed-hang");
  for (const std::string shape : {"claude", "codex"}) {
    INFO(shape);
    const auto outcome = run_fixture(scratch, {"--shape", shape, "--behaviour", "succeed-then-hang"}, std::chrono::seconds{1});
    CHECK(outcome.disposition_ == disposition::timed_out);
    CHECK(has_terminal(events_of(outcome.standard_output_), shape));
  }
}

TEST_CASE("partial overruns a byte ceiling with multi-byte characters", "[fixture_vendor][6595]") {
  const scratch_directory scratch("partial");
  constexpr std::size_t   ceiling = 100'001U; // odd, so it lands inside a two-byte character
  for (const std::string shape : {"claude", "codex"}) {
    INFO(shape);
    const auto outcome = run_fixture(scratch, {"--shape", shape, "--behaviour", "partial", "--partial-bytes", "300000"},
                                     std::chrono::seconds{20}, ceiling);
    CHECK(outcome.output_truncated_);
    CHECK(outcome.standard_output_.size() <= ceiling);
    // The retained bytes end on a whole character: no dangling lead byte of é.
    REQUIRE_FALSE(outcome.standard_output_.empty());
    CHECK(static_cast<unsigned char>(outcome.standard_output_.back()) != 0xC3U);
  }
}

TEST_CASE("invalid-utf8 writes raw invalid bytes on the wire", "[fixture_vendor][6595]") {
  const scratch_directory scratch("invalid");
  const auto              outcome = run_fixture(scratch, {"--shape", "claude", "--behaviour", "invalid-utf8"});
  CHECK(outcome.standard_output_.contains('\x80'));
  CHECK(outcome.standard_output_.contains("\xe2\x82 after"));
}

TEST_CASE("echo-env reports exactly the environment the child was given", "[fixture_vendor][6595]") {
  const scratch_directory scratch("echo-env");
  for (const std::string shape : {"claude", "codex"}) {
    INFO(shape);
    const auto outcome = run_fixture(scratch, {"--shape", shape, "--behaviour", "echo-env"}, std::chrono::seconds{20}, 1U << 20U,
                                     {{.name_ = "FIXTURE_CANARY", .value_ = "canary-6595"}});
    const auto events  = events_of(outcome.standard_output_);
    REQUIRE(has_terminal(events, shape));
    const auto message = std::ranges::find_if(events, [](const event& each) {
      return field(each, "type") == "assistant" || field(each, "item.type") == "agent_message";
    });
    REQUIRE(message != events.end());
    const auto reported = shape == "claude" ? field(*message, "message.content.0.text") : field(*message, "item.text");
    auto       parsed   = etc::json::document::parse(reported);
    INFO(reported);
    REQUIRE(parsed.has_value());
    event environment;
    flatten(parsed->root(), "", environment);
    CHECK(field(environment, "FIXTURE_CANARY") == "canary-6595");
    // The supervisor's environment is closed, so nothing the test process has
    // — its own PATH included — may appear unless the request passed it.
    CHECK(field(environment, "PATH") == "<absent>");
  }
}

TEST_CASE("spawn-children starts eight helpers and reports them", "[fixture_vendor][6595]") {
  const scratch_directory scratch("children");
  for (const std::string shape : {"claude", "codex"}) {
    INFO(shape);
    const auto outcome = run_fixture(scratch, {"--shape", shape, "--behaviour", "spawn-children"});
    CHECK(outcome.exit_status_ == 0);
    const auto events = events_of(outcome.standard_output_);
    REQUIRE(has_terminal(events, shape));
    CHECK(outcome.standard_output_.contains("spawned 8 helpers"));
  }
}

TEST_CASE("the fixture takes its shape and behaviour from an adapter's real argv", "[fixture_vendor][6595]") {
  // Adapters build vendor argv and put the brief last; the fixture must be
  // drivable through exactly that, or adapter tests would need a second path.
  const scratch_directory scratch("argv");
  SECTION("Codex argv selects the Codex shape") {
    const auto events =
        events_of(run_fixture(scratch, {"exec", "--model", "m", "--json", "--sandbox", "read-only", "fixture:blocked-rate"})
                      .standard_output_);
    CHECK(field(events.front(), "type") == "thread.started");
    CHECK(field(events.back(), "type") == "turn.failed");
  }
  SECTION("Claude argv selects the Claude shape, and a value is never the brief") {
    // `--model fixture:crash` must be read as the model, not as a behaviour.
    const auto outcome =
        run_fixture(scratch, {"--model", "fixture:crash", "-p", "--output-format", "stream-json", "--verbose",
                              "--permission-mode", "dontAsk", "--allowedTools=Read,Grep", "fixture:exit-zero-no-result"});
    CHECK(outcome.disposition_ == disposition::exited);
    const auto events = events_of(outcome.standard_output_);
    CHECK(field(events.front(), "subtype") == "init");
    CHECK(field(events.front(), "model") == "fixture:crash");
    CHECK_FALSE(has_terminal(events, "claude"));
  }
  SECTION("an ordinary brief means succeed") {
    const auto events = events_of(run_fixture(scratch, {"-p", "summarise the repository"}).standard_output_);
    CHECK(field(events.back(), "result") == "fixture reply");
  }
}

TEST_CASE("the readiness probe gets the fixture version", "[fixture_vendor][6595]") {
  const scratch_directory scratch("version");
  const auto              outcome = run_fixture(scratch, {"--version"});
  CHECK(outcome.exit_status_ == 0);
  CHECK(outcome.standard_output_ == "fixture-vendor 1.4.2\n");
}

TEST_CASE("an unknown behaviour is refused rather than silently succeeding", "[fixture_vendor][6595]") {
  // A typo in a test's behaviour name must not quietly run `succeed`.
  const scratch_directory scratch("unknown");
  const auto              outcome = run_fixture(scratch, {"--behaviour", "succed"});
  CHECK(outcome.exit_status_ == 64);
  CHECK(outcome.standard_output_.empty());
}

namespace {

/// An event's kind: its type, plus its subtype where Claude uses one.
auto kind_of(const event& each) -> std::string {
  const auto subtype = field(each, "subtype");
  return subtype == "<absent>" ? field(each, "type") : std::format("{}:{}", field(each, "type"), subtype);
}

auto capture(std::string_view name) -> std::string {
  std::ifstream input(std::filesystem::path(CENTURION_PROVIDER_CAPTURES) / std::format("{}.jsonl", name), std::ios::binary);
  INFO(name);
  REQUIRE(input);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

} // namespace

TEST_CASE("the fixture's streams conform to recorded vendor captures", "[fixture_vendor][6595][captures]") {
  // What a parser relies on must match a real CLI: the first and last event
  // kinds, no event kind the real CLI never sends, and the decisive fields of
  // the terminal object. Transport noise (Codex's WebSocket fallback item) may
  // differ; everything the adapters read may not.
  struct pairing {
    std::string_view shape;
    std::string_view behaviour;
    std::string_view recorded;
  };
  const scratch_directory scratch("conformance");
  for (const auto& [shape, behaviour, recorded] :
       {pairing{"claude", "succeed", "claude-2.1.282-succeed"}, pairing{"claude", "blocked-auth", "claude-2.1.282-blocked-auth"},
        pairing{"codex", "succeed", "codex-0.157.0-succeed"}, pairing{"codex", "blocked-auth", "codex-0.157.0-blocked-auth"}}) {
    INFO(recorded);
    const auto real = events_of(capture(recorded));
    const auto fixture =
        events_of(run_fixture(scratch, {"--shape", std::string(shape), "--behaviour", std::string(behaviour)}).standard_output_);
    REQUIRE_FALSE(real.empty());
    REQUIRE_FALSE(fixture.empty());
    CHECK(kind_of(fixture.front()) == kind_of(real.front()));
    CHECK(kind_of(fixture.back()) == kind_of(real.back()));
    std::set<std::string> real_kinds;
    for (const auto& each : real) {
      real_kinds.insert(kind_of(each));
    }
    for (const auto& each : fixture) {
      INFO(kind_of(each));
      CHECK(real_kinds.contains(kind_of(each)));
    }
    for (const std::string key : {"is_error", "api_error_status", "subtype"}) {
      INFO(key);
      CHECK(field(fixture.back(), key) == field(real.back(), key));
    }
    // A retried authentication failure is announced mid-stream with its HTTP
    // status, which is what lets blocked detection act before the retries end.
    if (behaviour == "blocked-auth" && shape == "claude") {
      const auto retry = std::ranges::find_if(fixture, [](const event& each) { return kind_of(each) == "system:api_retry"; });
      REQUIRE(retry != fixture.end());
      CHECK(field(*retry, "error_status") == "401");
    }
  }
}
