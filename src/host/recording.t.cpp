// Recordings of model turns (ADR-0124): the key a turn is matched by, the recordings file, and the export of an effect log's
// turns. No model is called.
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

import std;
import centurion.host.recording;

namespace {

namespace rec = centurion::host::recording;
namespace fs  = std::filesystem;

constexpr auto input_a =
    R"({"vendor":"claude","model":"sonnet","effort":"low","messages":[{"role":"user","content":[{"type":"text","text":"one"}]}],"max_budget_usd":0.2,"deadline_ms":60000})";
constexpr auto input_b =
    R"({"vendor":"claude","model":"sonnet","effort":"low","messages":[{"role":"user","content":[{"type":"text","text":"two"}]}],"max_budget_usd":0.2,"deadline_ms":60000})";
constexpr auto result_a = R"({"outcome":"completed","content":[{"type":"text","text":"teal"}]})";
constexpr auto result_b = R"({"outcome":"completed","content":[{"type":"text","text":"navy"}]})";

auto digest(std::string_view input) -> std::string {
  auto const made = rec::input_digest(input);
  INFO(input);
  REQUIRE(made.has_value());
  return *made;
}

auto entry(std::string_view input, std::string_view result) -> rec::entry {
  return {.input_sha256_ = digest(input), .input_ = std::string{input}, .result_ = std::string{result}};
}

auto turn(std::string_view activity, std::optional<std::string_view> input, std::optional<std::string_view> output,
          std::string_view capture = "full") -> rec::logged_turn {
  auto made         = rec::logged_turn{};
  made.run_id_      = "run-1";
  made.activity_id_ = std::string{activity};
  made.capture_     = std::string{capture};
  if (input) {
    made.input_ = std::string{*input};
  }
  if (output) {
    made.output_ = std::string{*output};
  }
  return made;
}

} // namespace

TEST_CASE("a turn's key ignores key order and the bounds of the call, and nothing else", "[recording]") {
  auto const base = digest(R"({"vendor":"claude","model":"sonnet","max_budget_usd":0.2,"deadline_ms":60000})");
  CHECK(base.size() == 64);
  // Key order, at the top and below, and whitespace do not change it.
  CHECK(digest(R"({ "deadline_ms":1, "model":"sonnet", "vendor":"claude" })") == base);
  CHECK(digest(R"({"a":{"y":1,"x":[{"d":1,"c":2}]},"vendor":"v"})") ==
        digest(R"({"vendor":"v","a":{"x":[{"c":2,"d":1}],"y":1}})"));
  // The bounds are left out only at the top: below, they are part of the input.
  CHECK(digest(R"({"a":{"deadline_ms":1}})") != digest(R"({"a":{"deadline_ms":2}})"));
  // Everything else shapes the reply.
  CHECK(digest(R"({"vendor":"claude","model":"opus"})") != digest(R"({"vendor":"claude","model":"sonnet"})"));
  CHECK(digest(R"({"a":[1,2]})") != digest(R"({"a":[2,1]})"));
  CHECK_FALSE(rec::input_digest("[1]").has_value());
  CHECK_FALSE(rec::input_digest("not json").has_value());
}

TEST_CASE("a recordings file is sorted, unique, and reads back as it was written", "[recording]") {
  auto const made = rec::make({entry(input_b, result_b), entry(input_a, result_a)});
  REQUIRE(made.has_value());
  REQUIRE(made->entries_.size() == 2);
  CHECK(made->entries_[0].input_sha256_ < made->entries_[1].input_sha256_);
  auto const text = rec::render(*made);
  CHECK(std::ranges::count(text, '\n') == 2);
  CHECK(text.starts_with(R"({"schema":"centurion.recording.v1","input_sha256":")"));
  auto const again = rec::parse(text);
  REQUIRE(again.has_value());
  CHECK(rec::render(*again) == text);
  CHECK(again->find(digest(input_a)) != nullptr);
  CHECK(again->find(digest(input_a))->result_ == result_a);
  CHECK(again->find(std::string(64, '0')) == nullptr);
  // The same text with its lines swapped and blank lines between reads as the same file.
  auto const first   = text.substr(0, text.find('\n') + 1);
  auto const second  = text.substr(first.size());
  auto const swapped = rec::parse(second + "\n  \n" + first);
  REQUIRE(swapped.has_value());
  CHECK(rec::render(*swapped) == text);
  CHECK(rec::render(rec::file{}).empty());
  CHECK(rec::parse("")->entries_.empty());
}

TEST_CASE("a recordings file that is wrong is refused, naming the line or the key", "[recording]") {
  auto const good = rec::render(*rec::make({entry(input_a, result_a)}));
  auto const line = [&](std::string_view from, std::string_view to) {
    auto text = good;
    text.replace(text.find(from), from.size(), to);
    return rec::parse(text);
  };
  auto const wrong_schema = line("centurion.recording.v1", "centurion.recording.v2");
  REQUIRE_FALSE(wrong_schema.has_value());
  CHECK(wrong_schema.error().starts_with("line 1:"));
  CHECK(rec::parse("{}\n").error().starts_with("line 1:"));
  CHECK(rec::parse(good + "not json\n").error().starts_with("line 2:"));
  CHECK(rec::parse(good + R"({"schema":"centurion.recording.v1","input_sha256":"x","input":{},"result":{},"more":1})" + "\n")
            .error()
            .starts_with("line 2:"));
  // A key that is not the digest of its input is a hand-edited file.
  auto const tampered = line(R"("text":"one")", R"("text":"uno")");
  REQUIRE_FALSE(tampered.has_value());
  CHECK(tampered.error().contains("is not the digest of its input"));
  // The same key twice.
  auto const twice = rec::parse(good + good);
  REQUIRE_FALSE(twice.has_value());
  CHECK(twice.error().contains("recorded twice"));
}

TEST_CASE("a recordings file is saved whole and loaded back", "[recording]") {
  auto const directory = fs::temp_directory_path() / std::format("centurion-recording-{}", ::getpid());
  fs::create_directories(directory);
  auto const path = directory / "recordings.jsonl";
  auto const made = rec::make({entry(input_a, result_a), entry(input_b, result_b)});
  REQUIRE(made.has_value());
  REQUIRE(rec::save(path, *made).has_value());
  CHECK_FALSE(fs::exists(directory / "recordings.jsonl.tmp"));
  auto const loaded = rec::load(path);
  REQUIRE(loaded.has_value());
  CHECK(rec::render(*loaded) == rec::render(*made));
  auto const missing = rec::load(directory / "none.jsonl");
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().contains("none.jsonl"));
  CHECK_FALSE(rec::save(directory / "no-such-directory" / "x.jsonl", *made).has_value());
  fs::remove_all(directory);
}

TEST_CASE("the finished turns of an effect log export as recordings", "[recording][export]") {
  auto const turns = std::vector{turn("a1", input_b, result_b), turn("a2", input_a, result_a)};
  auto const done  = rec::export_turns(turns);
  REQUIRE(done.has_value());
  CHECK(done->turns_ == 2);
  CHECK(done->repeated_ == 0);
  REQUIRE(done->recordings_.entries_.size() == 2);
  CHECK(done->recordings_.find(digest(input_a))->result_ == result_a);
  // What the effect log holds is what the file holds.
  CHECK(done->recordings_.find(digest(input_a))->input_ == input_a);
  // A run that made no turn exports an empty file.
  CHECK(rec::export_turns({})->recordings_.entries_.empty());
}

TEST_CASE("a turn recorded without its payloads is refused by name", "[recording][export]") {
  for (auto const* capture : {"metadata", "ceiling", "pruned"}) {
    CAPTURE(capture);
    auto const turns = std::vector{turn("a1", input_a, result_a), turn("a2", std::nullopt, std::nullopt, capture)};
    auto const done  = rec::export_turns(turns);
    REQUIRE_FALSE(done.has_value());
    CHECK(done.error().contains("activity a2"));
    CHECK(done.error().contains("run run-1"));
    CHECK(done.error().contains(capture));
  }
  // A call whose capture says full but whose output is gone is refused too.
  CHECK_FALSE(rec::export_turns(std::vector{turn("a3", input_a, std::nullopt)}).has_value());
  // Two refusals: the first is named and the rest counted.
  auto const two = rec::export_turns(
      std::vector{turn("a4", std::nullopt, std::nullopt, "metadata"), turn("a5", std::nullopt, std::nullopt, "pruned")});
  REQUIRE_FALSE(two.has_value());
  CHECK(two.error().contains("activity a4"));
  CHECK(two.error().contains("1 more"));
}

TEST_CASE("a repeated input keeps the first turn and counts the rest", "[recording][export]") {
  // The same turn asked twice (budget and deadline differ, which the key leaves out), once with another result.
  constexpr auto again =
      R"({"vendor":"claude","model":"sonnet","effort":"low","messages":[{"role":"user","content":[{"type":"text","text":"one"}]}],"max_budget_usd":0.4,"deadline_ms":1000})";
  auto const done =
      rec::export_turns(std::vector{turn("a1", input_a, result_a), turn("a2", again, result_a), turn("a3", again, result_b)});
  REQUIRE(done.has_value());
  CHECK(done->turns_ == 3);
  CHECK(done->repeated_ == 2);
  CHECK(done->contradicting_ == 1);
  REQUIRE(done->recordings_.entries_.size() == 1);
  CHECK(done->recordings_.entries_[0].result_ == result_a);
}
