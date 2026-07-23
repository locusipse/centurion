#include <catch2/catch_test_macros.hpp>
#include <unistd.h> // POSIX: dup, dup2, close — for capturing the real streams

import std;
import etc.log;

namespace {

namespace log = etc::log;

// Capture what the console transport actually writes to fd 1 and fd 2.
//
// The severity split is a property of the real file descriptors, not of
// anything observable through the module's own API, so asserting it means
// redirecting the descriptors and reading the bytes back. Anything less would
// re-assert the routing table rather than the routing.
struct stream_capture {
  std::filesystem::path out_path_;
  std::filesystem::path err_path_;
  int saved_out_{-1};
  int saved_err_{-1};

  stream_capture() {
    auto const unique = std::to_string(::getpid());
    out_path_ = std::filesystem::temp_directory_path() / ("etc-log-out-" + unique);
    err_path_ = std::filesystem::temp_directory_path() / ("etc-log-err-" + unique);

    std::fflush(stdout);
    std::fflush(stderr);
    saved_out_ = ::dup(1);
    saved_err_ = ::dup(2);

    auto redirect = [](std::filesystem::path const& path, int descriptor) {
      std::FILE* file = std::fopen(path.c_str(), "w");
      ::dup2(::fileno(file), descriptor);
      std::fclose(file);
    };
    redirect(out_path_, 1);
    redirect(err_path_, 2);
  }

  ~stream_capture() {
    std::fflush(stdout);
    std::fflush(stderr);
    ::dup2(saved_out_, 1);
    ::dup2(saved_err_, 2);
    ::close(saved_out_);
    ::close(saved_err_);
    std::error_code ignored;
    std::filesystem::remove(out_path_, ignored);
    std::filesystem::remove(err_path_, ignored);
  }

  stream_capture(stream_capture const&) = delete;
  auto operator=(stream_capture const&) -> stream_capture& = delete;

  [[nodiscard]] auto captured(std::filesystem::path const& path) const -> std::string {
    std::fflush(stdout);
    std::fflush(stderr);
    std::ifstream file{path};
    return std::string{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
  }

  [[nodiscard]] auto out() const -> std::string {
    return captured(out_path_);
  }
  [[nodiscard]] auto err() const -> std::string {
    return captured(err_path_);
  }
};

// Captures every record the sink observes and restores a clean logging state
// on scope exit so tests cannot leak configuration into each other.
struct capture {
  std::vector<std::pair<log::level, std::string>> records_;

  capture() {
    log::set_level(log::level::trace);
    log::set_sink([this](log::record const& observed) {
      records_.emplace_back(observed.level_, std::string{observed.message_});
    });
  }
  ~capture() {
    log::set_sink({});
    log::set_level(log::level::info);
  }
  capture(capture const&) = delete;
  auto operator=(capture const&) -> capture& = delete;
};

TEST_CASE("an installed sink observes formatted records", "[log]") {
  capture sink;

  log::info("plain");
  log::warn("answer {} of {}", 1, "many");

  REQUIRE(sink.records_.size() == 2);
  CHECK(sink.records_[0] == std::pair{log::level::info, std::string{"plain"}});
  CHECK(sink.records_[1] == std::pair{log::level::warn, std::string{"answer 1 of many"}});
}

TEST_CASE("every severity reaches the sink at its own level", "[log]") {
  capture sink;

  log::trace("t");
  log::debug("d");
  log::info("i");
  log::warn("w");
  log::error("e");
  log::critical("c");

  REQUIRE(sink.records_.size() == 6);
  CHECK(sink.records_[0].first == log::level::trace);
  CHECK(sink.records_[5].first == log::level::critical);
}

TEST_CASE("records below the minimum level are dropped", "[log]") {
  capture sink;
  log::set_level(log::level::warn);

  log::debug("hidden");
  log::info("hidden");
  log::warn("kept");
  log::error("kept too");

  REQUIRE(sink.records_.size() == 2);
  CHECK(sink.records_[0].second == "kept");
  CHECK(sink.records_[1].second == "kept too");
}

TEST_CASE("a sink may log and replace the sink without deadlocking", "[log]") {
  capture sink;

  bool mirrored = false;
  log::set_sink([&](log::record const& observed) {
    if (!mirrored && observed.message_ == "original") {
      mirrored = true;
      log::info("mirrored");            // re-entrant emit must not deadlock
      log::set_sink([](log::record const&) {}); // nor may replacing the sink
    }
  });

  log::info("original");
  CHECK(mirrored);

  // The replacement installed inside the callback is now the active sink.
  log::info("after");
  SUCCEED("no deadlock");
}

TEST_CASE("replacing a sink hands delivery to the replacement only", "[log]") {
  capture first;
  std::vector<std::string> second_seen;
  log::info("to-first");
  log::set_sink([&](log::record const& observed) {
    second_seen.emplace_back(observed.message_);
  });
  log::info("to-second");

  REQUIRE(first.records_.size() == 1);
  CHECK(first.records_[0].second == "to-first");
  REQUIRE(second_seen.size() == 1);
  CHECK(second_seen[0] == "to-second");
}

TEST_CASE("removing the sink stops observation without disabling logging", "[log]") {
  capture sink;

  log::info("seen");
  log::set_sink({});
  log::info("unseen");

  REQUIRE(sink.records_.size() == 1);
  CHECK(sink.records_[0].second == "seen");
}

// ---------------------------------------------------------------------------
// item 13: direct emit() delivers a record with exact level and text
// ---------------------------------------------------------------------------

TEST_CASE("emit delivers a record with exact level and text", "[log]") {
  capture sink;

  log::emit(log::level::error, "direct");

  REQUIRE(sink.records_.size() == 1);
  CHECK(sink.records_[0].first == log::level::error);
  CHECK(sink.records_[0].second == "direct");
}

// ---------------------------------------------------------------------------
// item 14: a throwing sink propagates and delivery still resumes
// ---------------------------------------------------------------------------

TEST_CASE("a throwing sink propagates the exception to the caller", "[log]") {
  log::set_level(log::level::trace);
  log::set_sink([](log::record const&) { throw std::runtime_error("sink kaboom"); });

  // The sink is invoked outside the module's lock; the exception propagates
  // back through emit() to the logging call.
  REQUIRE_THROWS_AS(log::info("boom"), std::runtime_error);

  // After the exception, installing a benign sink and logging again must work.
  std::optional<std::string> captured;
  log::set_sink([&](log::record const& r) { captured = std::string{r.message_}; });
  log::info("after throw");
  REQUIRE(captured.has_value());
  CHECK(*captured == "after throw");

  // Restore clean state.
  log::set_sink({});
  log::set_level(log::level::info);
}


// ---------------------------------------------------------------------------
// Structured logging: fields reach the sink as data and render as one JSON
// line through to_json.
// ---------------------------------------------------------------------------

TEST_CASE("structured fields reach the sink and render as a JSON line", "[log][structured]") {
  log::set_level(log::level::trace);
  std::vector<std::string> lines;
  log::set_sink([&](log::record const& observed) { lines.push_back(log::to_json(observed)); });

  log::warn("user logged in", {{"user", "bob"}, {"port", 8080}, {"ratio", 0.5}, {"ok", true}});
  log::info("plain");

  log::set_sink({});
  log::set_level(log::level::info);

  REQUIRE(lines.size() == 2);
  CHECK(lines[0] ==
        R"({"level":"warn","message":"user logged in","user":"bob","port":8080,"ratio":0.5,"ok":true})");
  CHECK(lines[1] == R"({"level":"info","message":"plain"})");
}

TEST_CASE("to_json escapes strings and keeps non-finite fields textual", "[log][structured]") {
  log::field const fields[] = {{"path", "a\"b"}, {"bad", std::numeric_limits<double>::quiet_NaN()}};
  log::record const observed{.level_ = log::level::error,
                             .message_ = "quote \"inside\"",
                             .fields_ = fields};
  CHECK(log::to_json(observed) ==
        R"({"level":"error","message":"quote \"inside\"","path":"a\"b","bad":"nan"})");
}

TEST_CASE("structured records honor the minimum level", "[log][structured]") {
  log::set_level(log::level::warn);
  std::size_t seen = 0;
  log::set_sink([&](log::record const&) { ++seen; });

  log::debug("hidden", {{"k", 1}});
  log::warn("kept", {{"k", 2}});

  log::set_sink({});
  log::set_level(log::level::info);
  CHECK(seen == 1);
}

// Each level shortcut is a separate one-line forwarder, so a transposed
// `level::` argument in any one of them would ship silently — the whole point
// of asserting them individually rather than trusting one representative.

TEST_CASE("every structured level shortcut emits at its own severity",
          "[log][structured][level]") {
  capture sink;

  log::trace("t", {{"k", 1}});
  log::debug("d", {{"k", 2}});
  log::info("i", {{"k", 3}});
  log::warn("w", {{"k", 4}});
  log::error("e", {{"k", 5}});
  log::critical("c", {{"k", 6}});

  REQUIRE(sink.records_.size() == 6);
  CHECK(sink.records_[0] == std::pair{log::level::trace, std::string{"t"}});
  CHECK(sink.records_[1] == std::pair{log::level::debug, std::string{"d"}});
  CHECK(sink.records_[2] == std::pair{log::level::info, std::string{"i"}});
  CHECK(sink.records_[3] == std::pair{log::level::warn, std::string{"w"}});
  CHECK(sink.records_[4] == std::pair{log::level::error, std::string{"e"}});
  CHECK(sink.records_[5] == std::pair{log::level::critical, std::string{"c"}});
}

TEST_CASE("structured fields reach the sink in emission order", "[log][structured]") {
  std::vector<std::pair<std::string, std::string>> observed;
  log::set_level(log::level::trace);
  log::set_sink([&](log::record const& record) {
    for (auto const& entry : record.fields_) {
      observed.emplace_back(std::string{entry.key_}, log::to_json(record));
    }
  });

  log::info("ordered", {{"first", 1}, {"second", "two"}, {"third", true}});

  log::set_sink({});
  log::set_level(log::level::info);

  REQUIRE(observed.size() == 3);
  CHECK(observed[0].first == "first");
  CHECK(observed[1].first == "second");
  CHECK(observed[2].first == "third");
}

TEST_CASE("is_diagnostic classifies the stderr half of the split", "[log][stream]") {
  static_assert(!log::is_diagnostic(log::level::trace));
  static_assert(!log::is_diagnostic(log::level::debug));
  static_assert(!log::is_diagnostic(log::level::info));
  static_assert(log::is_diagnostic(log::level::warn));
  static_assert(log::is_diagnostic(log::level::error));
  static_assert(log::is_diagnostic(log::level::critical));
  SUCCEED();
}

TEST_CASE("the console transport splits severities across stdout and stderr",
          "[log][stream]") {
  // Asserted against the real file descriptors: a consumer piping stdout must
  // get progress only, and a process test grepping stderr must find the
  // diagnostics without also capturing stdout.
  std::string out;
  std::string err;
  {
    stream_capture streams;
    log::set_level(log::level::trace);
    log::trace("trace-line");
    log::debug("debug-line");
    log::info("info-line");
    log::warn("warn-line");
    log::error("error-line");
    log::critical("critical-line");
    out = streams.out();
    err = streams.err();
  }
  log::set_level(log::level::info);

  for (auto const progress : {"trace-line", "debug-line", "info-line"}) {
    INFO("progress line: " << progress);
    CHECK(out.find(progress) != std::string::npos);
    CHECK(err.find(progress) == std::string::npos);
  }
  for (auto const diagnostic : {"warn-line", "error-line", "critical-line"}) {
    INFO("diagnostic line: " << diagnostic);
    CHECK(err.find(diagnostic) != std::string::npos);
    CHECK(out.find(diagnostic) == std::string::npos);
  }
}

TEST_CASE("structured records honor the stream split too", "[log][stream][structured]") {
  std::string out;
  std::string err;
  {
    stream_capture streams;
    log::set_level(log::level::trace);
    log::info("progress-fields", {{"k", 1}});
    log::error("diagnostic-fields", {{"k", 2}});
    out = streams.out();
    err = streams.err();
  }
  log::set_level(log::level::info);

  CHECK(out.find("progress-fields") != std::string::npos);
  CHECK(out.find("k=1") != std::string::npos);
  CHECK(err.find("diagnostic-fields") != std::string::npos);
  CHECK(err.find("k=2") != std::string::npos);
  CHECK(out.find("diagnostic-fields") == std::string::npos);
}

TEST_CASE("the split changes the stream and nothing about the line", "[log][stream][format]") {
  // Routing to two named loggers would inherit spdlog's `%+` pattern and start
  // prefixing every line with the logger name. The transport line must remain
  // `[timestamp] [level] message`, so it is pinned here rather than left to a
  // default that a dependency bump could move.
  std::string out;
  {
    stream_capture streams;
    log::set_level(log::level::info);
    log::info("shaped");
    out = streams.out();
  }

  // Strip the ANSI color the console sink wraps the level in.
  std::string plain;
  for (std::size_t index = 0; index < out.size(); ++index) {
    if (out[index] == '\x1b') {
      while (index < out.size() && out[index] != 'm') {
        ++index;
      }
      continue;
    }
    plain.push_back(out[index]);
  }

  std::regex const shape{R"(^\[\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3}\] \[info\] shaped\n$)"};
  INFO("captured: " << plain);
  CHECK(std::regex_match(plain, shape));
  CHECK(plain.find("etc.progress") == std::string::npos); // no logger-name field
}

TEST_CASE("an installed sink still observes both halves of the split",
          "[log][stream][sink]") {
  // The split routes the transport; it must never hide a record from a sink.
  capture sink;
  {
    stream_capture streams;
    log::info("to-stdout");
    log::error("to-stderr");
  }
  log::set_level(log::level::info);

  REQUIRE(sink.records_.size() == 2);
  CHECK(sink.records_[0] == std::pair{log::level::info, std::string{"to-stdout"}});
  CHECK(sink.records_[1] == std::pair{log::level::error, std::string{"to-stderr"}});
}

TEST_CASE("level_name maps every severity to its stable spelling", "[log][level]") {
  // The names are the wire spelling `to_json` embeds, so they are API, not
  // cosmetics: each one is asserted rather than spot-checked.
  CHECK(log::level_name(log::level::trace) == "trace");
  CHECK(log::level_name(log::level::debug) == "debug");
  CHECK(log::level_name(log::level::info) == "info");
  CHECK(log::level_name(log::level::warn) == "warn");
  CHECK(log::level_name(log::level::error) == "error");
  CHECK(log::level_name(log::level::critical) == "critical");

  // Constant-evaluable, so a consumer can switch on it at compile time.
  static_assert(log::level_name(log::level::warn) == "warn");
}

} // namespace
