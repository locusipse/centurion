// Exercises the reading of the system's sandbox denial lines and the placing of denials on calls, with fixed lines and
// hand-made marks. No process is started and no call is run.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.capabilities.sandbox_log;

namespace {

namespace log_ = centurion::capabilities::sandbox_log;

/// A line of `log stream --style ndjson` with the message and time given.
auto ndjson(std::string_view message, std::string_view stamp = "2026-12-22 17:57:33.411038-0500") -> std::string {
  return std::format(R"({{"timezoneName":"","messageType":"Error","eventMessage":"{}","timestamp":"{}","processID":0}})", message,
                     stamp);
}

constexpr auto planted_path = std::string_view{"/Users/PLANTED-owner/secret-4d2e91/file.txt"};
constexpr auto planted_name = std::string_view{"PLANTED-command-a8f3c1"};

/// A denial by a process the host read on receipt.
auto seen(int pid, std::string_view operation, std::int64_t at, log_::who who = {}) -> log_::denial {
  return {.time_us_ = at, .received_us_ = at, .pid_ = pid, .operation_ = std::string{operation}, .count_ = 1, .who_ = who};
}

constexpr auto began = std::int64_t{1'000'000};
constexpr auto until = std::int64_t{9'000'000};

auto marks_of(int group, int anchor, std::vector<log_::life> processes = {}) -> log_::call_marks {
  return {.began_us_ = began, .until_us_ = until, .group_ = group, .anchor_ = anchor, .anchor_unique_ = anchor ? 77U : 0U,
          .processes_ = std::move(processes)};
}

} // namespace

TEST_CASE("parse reads pid operation and time and drops the target", "[host][sandbox_log]") {
  auto const text   = ndjson(std::format("Sandbox: {}(4321) deny(1) file-write-create {}", planted_name, planted_path));
  auto const parsed = log_::parse(text);
  REQUIRE(parsed);
  CHECK(parsed->pid_ == 4321);
  CHECK(parsed->operation_ == "file-write-create");
  CHECK(parsed->count_ == 1);
  // 17:57:33.411038 at UTC-5 is 22:57:33.411038 UTC.
  auto const expected =
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::sys_days{std::chrono::year{2026} / 12 / 22} + 22h + 57min +
                                                            33s + 411038us)
          .time_since_epoch()
          .count();
  CHECK(parsed->time_us_ == expected);
  // The only text the result holds is the operation.
  CHECK_FALSE(parsed->operation_.contains("PLANTED"));
}

TEST_CASE("parse adds the duplicate reports to the count", "[host][sandbox_log]") {
  auto const text   = ndjson(std::format("49 duplicate reports for Sandbox: perl(37409) deny(1) file-write-create {}", planted_path));
  auto const parsed = log_::parse(text);
  REQUIRE(parsed);
  CHECK(parsed->pid_ == 37409);
  CHECK(parsed->count_ == 49);
  CHECK(parsed->operation_ == "file-write-create");
  CHECK_FALSE(log_::parse(ndjson("0 duplicate reports for Sandbox: perl(1234) deny(1) signal")));
}

TEST_CASE("parse names an unexpected operation other", "[host][sandbox_log]") {
  CHECK(log_::parse(ndjson("Sandbox: x(5) deny(1) File_Write$ target"))->operation_ == "other");
  CHECK(log_::parse(ndjson("Sandbox: x(5) deny(1) " + std::string(41, 'a') + " target"))->operation_ == "other");
  CHECK(log_::parse(ndjson("Sandbox: x(5) deny(1) " + std::string(40, 'a') + " target"))->operation_ == std::string(40, 'a'));
  CHECK(log_::parse(ndjson("Sandbox: x(5) deny(1) process-exec* target"))->operation_ == "process-exec*");
  // Lines that are no denial: the stream's header, another message, a mark and a line without a process.
  CHECK_FALSE(log_::parse(R"(Filtering the log data using "sender == "Sandbox" AND composedMessage CONTAINS " deny("")"));
  CHECK_FALSE(log_::parse(ndjson("Sandbox: x(5) allow(1) file-read-data /x")));
  CHECK_FALSE(log_::parse(ndjson("Sandbox: no process deny(1) signal")));
  CHECK_FALSE(log_::parse(ndjson("deny( without a sandbox")));
  CHECK_FALSE(log_::parse("not json deny("));
  // A line without a readable time still parses, with no time.
  CHECK(log_::parse(ndjson("Sandbox: x(5) deny(1) signal", "yesterday"))->time_us_ == 0);
}

TEST_CASE("parse reads the host's own mark", "[host][sandbox_log]") {
  auto const mark = std::format(R"({{"subsystem":"{}","eventMessage":"mark 12","timestamp":"2026-12-22 17:57:33.411038-0500"}})",
                                log_::mark_subsystem);
  CHECK(log_::parse_mark(mark) == std::optional<std::uint64_t>{12});
  CHECK_FALSE(log_::parse(mark));
  CHECK_FALSE(log_::parse_mark(R"({"subsystem":"com.example.other","eventMessage":"mark 12"})"));
  CHECK_FALSE(log_::parse_mark(ndjson("Sandbox: x(5) deny(1) signal")));
}

TEST_CASE("operation classes are a closed set", "[host][sandbox_log]") {
  CHECK(log_::classes[log_::operation_class("file-read-data")] == "file_read");
  CHECK(log_::classes[log_::operation_class("file-read-metadata")] == "file_read");
  CHECK(log_::classes[log_::operation_class("file-write-create")] == "file_write");
  CHECK(log_::classes[log_::operation_class("file-write*")] == "file_write");
  CHECK(log_::classes[log_::operation_class("process-exec*")] == "process_exec");
  CHECK(log_::classes[log_::operation_class("mach-lookup")] == "mach_lookup");
  CHECK(log_::classes[log_::operation_class("network-outbound")] == "network");
  CHECK(log_::classes[log_::operation_class("job-creation")] == "job_creation");
  CHECK(log_::classes[log_::operation_class("signal")] == "signal");
  CHECK(log_::classes[log_::operation_class("iokit-open")] == "other");
  CHECK(log_::classes[log_::operation_class(std::string_view{planted_name})] == "other");
  CHECK(log_::classes.size() == 8);
  for (auto const* each : {"file-read-data", "x", "", "mach-", "other"}) {
    CHECK(log_::operation_class(each) < log_::classes.size());
  }
}

TEST_CASE("match places a denial by the anchor read on receipt", "[host][sandbox_log]") {
  auto const call    = std::array{marks_of(0, 500)};
  auto const refused = std::array{seen(900, "file-write-create", 2'000'000, {.unique_ = 1, .start_us_ = 1'500'000, .responsible_ = 500, .responsible_unique_ = 77}),
                                  // The same pid number, but the unique id of the responsible process is another's.
                                  seen(901, "file-write-create", 2'000'000, {.unique_ = 2, .start_us_ = 1'500'000, .responsible_ = 500, .responsible_unique_ = 78}),
                                  // Another process is responsible.
                                  seen(902, "signal", 2'000'000, {.unique_ = 3, .start_us_ = 1'500'000, .responsible_ = 1234, .responsible_unique_ = 5})};
  auto const placed  = log_::place(call, 0, refused);
  CHECK(placed.matched_ == 1);
  CHECK(placed.matched_by_class_[1] == 1);
  CHECK(placed.operations_ == std::vector<std::string>{"file-write-create"});
  CHECK(placed.unmatched_ == 2);
  CHECK(placed.ambiguous_ == 0);
}

TEST_CASE("match places a denial by group and session inside the window", "[host][sandbox_log]") {
  auto const call    = std::array{marks_of(700, 0)};
  auto const refused = std::array{
      seen(901, "file-read-data", 2'000'000, {.unique_ = 1, .start_us_ = 1'500'000, .group_ = 700, .session_ = 1}),
      seen(902, "file-read-data", 2'000'000, {.unique_ = 2, .start_us_ = 1'500'000, .group_ = 5, .session_ = 700}),
      // In the group, but began before the call: the group number was another's.
      seen(903, "file-read-data", 2'000'000, {.unique_ = 3, .start_us_ = 500'000, .group_ = 700, .session_ = 700}),
      // In the group, but the denial is logged after the call's mark.
      seen(904, "file-read-data", 9'500'000, {.unique_ = 4, .start_us_ = 1'500'000, .group_ = 700, .session_ = 700}),
      // In another group.
      seen(905, "file-read-data", 2'000'000, {.unique_ = 5, .start_us_ = 1'500'000, .group_ = 701, .session_ = 701})};
  auto const placed = log_::place(call, 0, refused);
  CHECK(placed.matched_ == 2);
  CHECK(placed.unmatched_ == 2);
}

TEST_CASE("match places a denial by a recorded identity inside its life", "[host][sandbox_log]") {
  auto const call = std::array{marks_of(0, 0, {{.pid_ = 610, .unique_ = 9, .start_us_ = 1'200'000, .until_us_ = 3'000'000}})};
  auto const refused = std::array{
      seen(610, "mach-lookup", 2'000'000, {.unique_ = 9, .start_us_ = 1'200'000}),
      // Its time lies after the process was seen gone.
      seen(610, "mach-lookup", 4'000'000, {.unique_ = 9, .start_us_ = 1'200'000})};
  auto const placed = log_::place(call, 0, refused);
  CHECK(placed.matched_ == 1);
  CHECK(placed.matched_by_class_[3] == 1);
  CHECK(placed.unmatched_ == 1);
}

TEST_CASE("match does not place a reused pid outside the recorded life", "[host][sandbox_log]") {
  auto const call    = std::array{marks_of(0, 0, {{.pid_ = 610, .unique_ = 9, .start_us_ = 1'200'000, .until_us_ = 3'000'000}})};
  auto const refused = std::array{
      // The pid number is the same, the process is another: a different unique id and start.
      seen(610, "file-write-create", 2'000'000, {.unique_ = 10, .start_us_ = 1'900'000}),
      // A process whose unique id is not known is told apart by its start alone.
      seen(611, "file-write-create", 2'000'000, {.unique_ = 11, .start_us_ = 1'900'000})};
  auto const unknown = std::array{marks_of(0, 0, {{.pid_ = 611, .unique_ = 0, .start_us_ = 1'800'000, .until_us_ = 0}})};
  CHECK(log_::place(call, 0, refused).matched_ == 0);
  CHECK(log_::place(unknown, 0, refused).matched_ == 0);
}

TEST_CASE("a denial two calls claim is ambiguous on both and counted on neither", "[host][sandbox_log]") {
  // One call names it by its group, the other by its anchor.
  auto const calls   = std::array{marks_of(700, 0), marks_of(0, 500)};
  auto const refused = std::array{seen(900, "file-write-create", 2'000'000,
                                       {.unique_ = 1, .start_us_ = 1'500'000, .responsible_ = 500, .responsible_unique_ = 77, .group_ = 700}),
                                  seen(901, "signal", 2'000'000, {.unique_ = 2, .start_us_ = 1'500'000, .group_ = 700})};
  for (auto const mine : {std::size_t{0}, std::size_t{1}}) {
    auto const placed = log_::place(calls, mine, refused);
    CAPTURE(mine);
    CHECK(placed.ambiguous_ == (mine == 0 || mine == 1 ? 1 : 0));
    CHECK(placed.unmatched_ == 0);
  }
  auto const first  = log_::place(calls, 0, refused);
  auto const second = log_::place(calls, 1, refused);
  CHECK(first.matched_ == 1);
  CHECK(first.operations_ == std::vector<std::string>{"signal"});
  CHECK(second.matched_ == 0);
  CHECK(first.ambiguous_ + first.matched_ == 2);
}

TEST_CASE("a gone process is unmatched and never added to the count", "[host][sandbox_log]") {
  auto const call = std::array{marks_of(700, 500)};
  auto       gone = log_::denial{.time_us_ = 2'000'000, .received_us_ = 2'000'000, .pid_ = 900, .operation_ = "job-creation", .count_ = 3};
  auto const placed = log_::place(call, 0, std::array{gone});
  CHECK(placed.matched_ == 0);
  CHECK(placed.unmatched_ == 3);
  CHECK(placed.unmatched_by_class_[5] == 3);
  // A denial outside the call's window is not the call's to report either.
  gone.time_us_ = 20'000'000;
  CHECK(log_::place(call, 0, std::array{gone}).unmatched_ == 0);
}

TEST_CASE("nine operations record eight and one omitted", "[host][sandbox_log]") {
  auto const call   = std::array{marks_of(700, 0)};
  auto       refused = std::vector<log_::denial>{};
  for (auto index = 0; index < 9; ++index) {
    refused.push_back(seen(800 + index, std::format("file-write-{}", static_cast<char>('a' + index)), 2'000'000,
                           {.unique_ = static_cast<std::uint64_t>(index + 1), .start_us_ = 1'500'000, .group_ = 700}));
  }
  auto const record = log_::summarize(log_::state::streamed, log_::place(call, 0, refused), 1);
  CHECK(record.denials_ == 9);
  CHECK(record.operations_.size() == 8);
  CHECK(record.operations_.front() == "file-write-a");
  CHECK(record.operations_.back() == "file-write-h");
  CHECK(record.operations_omitted_ == 1);
  // A stream that could not run, or a system that logs nothing, carries no count at all.
  for (auto const how : {log_::state::unavailable, log_::state::unsupported}) {
    auto const none = log_::summarize(how, log_::place(call, 0, refused), 1);
    CHECK(none.denials_ == 0);
    CHECK(none.operations_.empty());
    CHECK(none.unmatched_ == 0);
  }
  CHECK(log_::name(log_::state::streamed) == "streamed");
  CHECK(log_::name(log_::state::partial) == "partial");
  CHECK(log_::name(log_::state::unavailable) == "unavailable");
  CHECK(log_::name(log_::state::unsupported) == "unsupported");
}
