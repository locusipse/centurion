#include <catch2/catch_test_macros.hpp>

import std;
import etc.log;

namespace {

namespace log = etc::log;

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
