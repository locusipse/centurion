// `centurion turn progress` (ADR-0116 section 10): it lists the progress rows of a root run's streaming anthropic turns from
// Centurion's store, in text and as the `centurion.turn_progress.v2` JSON, and an empty list when no turn is streaming or
// the store does not exist yet.
#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.commands;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store.sqlite;
import centurion.host;
import centurion.store;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace json   = centurion::engine::json;
namespace sqlite = centurion::engine::store::sqlite;
namespace store  = centurion::store;

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

/// Sets or clears an environment variable for one test and restores what was there.
class environment {
  std::string                _name;
  std::optional<std::string> _previous;

public:
  environment(std::string name, std::optional<std::string> value) : _name(std::move(name)) {
    if (auto const* current = std::getenv(_name.c_str())) {
      _previous = current;
    }
    set(value);
  }
  environment(environment const&)                    = delete;
  auto operator=(environment const&) -> environment& = delete;
  ~environment() {
    set(_previous);
  }

private:
  void set(std::optional<std::string> const& value) const {
    if (value) {
      ::setenv(_name.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
};

/// A directory with the command tree over an engine database in it that is never created: `turn progress` must not need it.
class bench {
  fs::path                                     _root;
  environment                                  _no_store{"CENTURION_STORE", std::nullopt};
  engine::async::thread_executor               _executor;
  std::shared_ptr<engine::extension::registry> _registry;
  engine::runtime::runtime_options             _options;

public:
  bench() {
    auto pattern = (fs::temp_directory_path() / "cd-turn-progress-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root     = fs::canonical(pattern);
    auto made = centurion::host::make_extensions(_executor);
    REQUIRE(made.has_value());
    _registry = std::move(*made);
    _options  = centurion::host::runtime_options(_root / "centurion.db", _registry);
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto engine_database() const -> fs::path {
    return _root / "centurion.db";
  }
  [[nodiscard]] auto store_path() const -> fs::path {
    return _root / "centurion-store.db";
  }

  [[nodiscard]] auto cli(std::vector<std::string> words) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", engine_database().string()});
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto application = app::make_application(_options, centurion::engine::commands::daemon_mode::join);
    REQUIRE(application.has_value());
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }
};

auto row(std::string run, std::string activity, std::uint64_t tokens, std::string block, std::int64_t at)
    -> store::turn_progress_row {
  return store::turn_progress_row{.run_id_           = std::move(run),
                                  .caller_run_id_    = "caller-1",
                                  .activity_id_      = std::move(activity),
                                  .attempt_id_       = "1",
                                  .model_            = "claude-opus-5-5",
                                  .output_tokens_    = tokens,
                                  .block_type_       = std::move(block),
                                  .started_at_ms_    = at,
                                  .last_event_at_ms_ = at + 500};
}

auto parse(std::string_view text) -> json::document {
  auto document = json::document::parse(text);
  INFO(text);
  REQUIRE(document.has_value());
  return std::move(*document);
}

auto at(json::document const& document, std::string_view pointer) -> std::string {
  auto const value = document.root().at_pointer(pointer);
  INFO(pointer);
  REQUIRE(value.has_value());
  if (auto text = value->get<std::string_view>()) {
    return std::string{*text};
  }
  auto minified = json::minify(*value);
  REQUIRE(minified.has_value());
  return *minified;
}

} // namespace

TEST_CASE("turn progress lists a root run's streaming turns, and none when nothing streams", "[turn_progress][anthropic]") {
  auto const space = bench{};

  SECTION("no store yet: an empty list, and no store or engine database is created") {
    auto const shown = space.cli({"--json", "turn", "progress", "root-1"});
    INFO(shown.err_);
    REQUIRE(shown.code_ == 0);
    auto const doc = parse(shown.out_);
    CHECK(at(doc, "/format") == "centurion.turn_progress.v2");
    CHECK(at(doc, "/root_run_id") == "root-1");
    CHECK(at(doc, "/turns") == "[]");
    CHECK_FALSE(fs::exists(space.store_path()));
    CHECK_FALSE(fs::exists(space.engine_database()));
  }

  SECTION("the rows of the root, oldest first; another root's are not listed; an ended turn is gone") {
    auto opened = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
    REQUIRE(opened.has_value());
    REQUIRE(store::put_turn_progress(*opened, row("root-1", "act-2", 40, "text", 2'000)));
    REQUIRE(store::put_turn_progress(*opened, row("root-1", "act-1", 12, "thinking", 1'000)));
    REQUIRE(store::put_turn_progress(*opened, row("root-2", "act-9", 7, "", 1'500)));

    auto const shown = space.cli({"--json", "turn", "progress", "root-1"});
    INFO(shown.err_);
    REQUIRE(shown.code_ == 0);
    auto const doc = parse(shown.out_);
    CHECK(doc.root().at_key("turns")->get_array()->size() == 2);
    CHECK(at(doc, "/turns/0") ==
          R"({"caller_run_id":"caller-1","activity_id":"act-1","attempt_id":"1","model":"claude-opus-5-5",)"
          R"("output_tokens":12,"block_type":"thinking","started_at_ms":1000,"last_event_at_ms":1500,"vendor":"anthropic",)"
          R"("text":"","tools":[],"tools_truncated":false,"input_tokens":null,"cache_read_tokens":null,)"
          R"("cache_write_tokens":null})");
    CHECK(at(doc, "/turns/1/activity_id") == "act-2");

    auto const text = space.cli({"turn", "progress", "root-1"});
    REQUIRE(text.code_ == 0);
    CHECK(text.out_.contains("Turns of run root-1 streaming now"));
    CHECK(text.out_.contains("act-1 1 (run caller-1)  anthropic claude-opus-5-5  12 output tokens  thinking"));

    REQUIRE(store::end_turn_progress(
        *opened, store::turn_progress_key{
                     .run_id_ = "root-1", .caller_run_id_ = "caller-1", .activity_id_ = "act-1", .attempt_id_ = "1"}));
    REQUIRE(store::end_turn_progress(
        *opened, store::turn_progress_key{
                     .run_id_ = "root-1", .caller_run_id_ = "caller-1", .activity_id_ = "act-2", .attempt_id_ = "1"}));
    auto const none = space.cli({"turn", "progress", "root-1"});
    REQUIRE(none.code_ == 0);
    CHECK(none.out_ == "No turn of run root-1 is streaming\n");
  }
}

TEST_CASE("turn progress shows a CLI turn's vendor, text, tool uses and usage (ADR-0123)", "[turn_progress]") {
  auto const space  = bench{};
  auto       opened = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
  REQUIRE(opened.has_value());
  auto value               = row("root-1", "act-1", 9, "", 1'000);
  value.vendor_            = "claude";
  value.model_             = "sonnet";
  value.text_              = "Reading the files.\nNow the answer is coming along nicely ";
  value.tools_             = {{.tool_ = "Read", .target_ = "a.txt", .status_ = "ran"},
                              {.tool_ = "Bash", .target_ = "make", .status_ = "asked"}};
  value.input_tokens_      = 30;
  value.cache_read_tokens_ = 7;
  REQUIRE(store::put_turn_progress(*opened, value));

  auto const shown = space.cli({"--json", "turn", "progress", "root-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  auto const doc = parse(shown.out_);
  CHECK(at(doc, "/turns/0/vendor") == "claude");
  CHECK(at(doc, "/turns/0/text") == "Reading the files.\nNow the answer is coming along nicely ");
  CHECK(at(doc, "/turns/0/tools") ==
        R"([{"tool":"Read","target":"a.txt","status":"ran"},{"tool":"Bash","target":"make","status":"asked"}])");
  CHECK(at(doc, "/turns/0/input_tokens") == "30");
  CHECK(at(doc, "/turns/0/cache_read_tokens") == "7");
  CHECK(at(doc, "/turns/0/cache_write_tokens") == "null");

  auto const text = space.cli({"turn", "progress", "root-1"});
  REQUIRE(text.code_ == 0);
  CHECK(text.out_.contains("act-1 1 (run caller-1)  claude sonnet  9 output tokens  between blocks"));
  CHECK(text.out_.contains("    2 tool uses\n"));
  CHECK(text.out_.contains("    Now the answer is coming along nicely\n"));
}
