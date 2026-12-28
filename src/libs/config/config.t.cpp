// The home directory and the `config.toml` reader.
#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <unistd.h>

import std;
import centurion.config;

namespace {

namespace cfg = centurion::config;

// Sets an environment variable for one scope and restores it.
class scoped_environment {
  std::string                _name;
  std::optional<std::string> _before;

public:
  scoped_environment(std::string name, std::optional<std::string> value) : _name(std::move(name)) {
    if (auto const* before = std::getenv(_name.c_str())) {
      _before = before;
    }
    set(value);
  }
  scoped_environment(scoped_environment const&)                    = delete;
  auto operator=(scoped_environment const&) -> scoped_environment& = delete;
  ~scoped_environment() {
    set(_before);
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

auto parse_ok(std::string_view text) -> cfg::document {
  auto       parsed  = cfg::parse(text, "config.toml");
  auto const message = parsed ? std::string{} : parsed.error();
  INFO(message);
  REQUIRE(parsed.has_value());
  return std::move(*parsed);
}

auto parse_error(std::string_view text) -> std::string {
  auto parsed = cfg::parse(text, "config.toml");
  REQUIRE_FALSE(parsed.has_value());
  return parsed.error();
}

} // namespace

TEST_CASE("the file an install writes is read", "[config]") {
  auto const document = parse_ok(R"([daemon]
idle_exit = "5m"                 # on-demand centuriond cooldown
database = "data/centurion.db"   # relative to the home directory

[explorer]
port = 4317
)");
  REQUIRE(document.find("daemon", "idle_exit") != nullptr);
  CHECK(document.find("daemon", "idle_exit")->string_ == "5m");
  CHECK(document.find("daemon", "idle_exit")->line_ == 2);
  CHECK(document.find("daemon", "database")->string_ == "data/centurion.db");
  REQUIRE(document.find("explorer", "port") != nullptr);
  CHECK(document.find("explorer", "port")->kind_ == cfg::value_kind::integer);
  CHECK(document.find("explorer", "port")->integer_ == 4317);
  CHECK(document.find("explorer", "port")->line_ == 6);
  CHECK(document.find("daemon", "port") == nullptr);
  CHECK(document.find("missing", "port") == nullptr);
}

TEST_CASE("an empty text, comments and blank lines hold nothing", "[config]") {
  auto const document = parse_ok("\n# only a comment\n   \n\t# indented\r\n");
  CHECK(document.find("daemon", "database") == nullptr);
}

TEST_CASE("values are strings, integers and booleans", "[config]") {
  auto const document = parse_ok("top = true\n[t]\na = false\nb = -12\nc = +7\nd = \"x\"\r\ne=1#glued comment\n");
  CHECK(document.find("", "top")->kind_ == cfg::value_kind::boolean);
  CHECK(document.find("", "top")->boolean_);
  CHECK_FALSE(document.find("t", "a")->boolean_);
  CHECK(document.find("t", "b")->integer_ == -12);
  CHECK(document.find("t", "c")->integer_ == 7);
  CHECK(document.find("t", "d")->string_ == "x");
  CHECK(document.find("t", "e")->integer_ == 1);
}

TEST_CASE("a decimal number is read, with its sign", "[config]") {
  auto const document = parse_ok("a = 0.075\nb = -1.5\nc = +2.25 # per million\nd = 3\n");
  CHECK(document.find("", "a")->kind_ == cfg::value_kind::decimal);
  CHECK(document.find("", "a")->decimal_ == 0.075);
  CHECK(document.find("", "b")->decimal_ == -1.5);
  CHECK(document.find("", "c")->decimal_ == 2.25);
  CHECK(document.find("", "d")->kind_ == cfg::value_kind::integer);
}

TEST_CASE("a table named by a quoted string holds a model's name with its dots", "[config]") {
  auto const document = parse_ok("[codex_price.\"gpt-6.1-sol\"]\ninput = 2.5\nas_of = \"2026-12-21\" # day\n"
                                 "[codex_price.\"odd ] name\"]\ninput = 1\n[codex]\nbilling = \"api\"\n");
  CHECK(document.names_under("codex_price") == std::vector<std::string>{"gpt-6.1-sol", "odd ] name"});
  CHECK(document.find_under("codex_price", "gpt-6.1-sol", "input")->decimal_ == 2.5);
  CHECK(document.find_under("codex_price", "gpt-6.1-sol", "as_of")->string_ == "2026-12-21");
  CHECK(document.find_under("codex_price", "odd ] name", "input")->integer_ == 1);
  CHECK(document.find_under("codex_price", "absent", "input") == nullptr);
  CHECK(document.find("codex", "billing")->string_ == "api");
  CHECK(document.names_under("codex").empty());
}

TEST_CASE("basic strings take the usual escapes", "[config]") {
  auto const document = parse_ok(R"(s = "a\tb\n\"q\" \\ \u00e9 \U0001F600 # not a comment" # a comment)");
  CHECK(document.find("", "s")->string_ == "a\tb\n\"q\" \\ \xC3\xA9 \xF0\x9F\x98\x80 # not a comment");
}

TEST_CASE("unknown tables and keys are read and may be ignored", "[config]") {
  auto const document = parse_ok("[future]\nflag = true\n[daemon]\nsomething_new = 3\ndatabase = \"d.db\"\n");
  CHECK(document.find("daemon", "database")->string_ == "d.db");
}

TEST_CASE("the keys of a table are listed, and an absent table has none", "[config]") {
  auto const document = parse_ok("[pools]\nheavy = 1\ngpu = 2\n");
  CHECK(document.keys("pools") == std::vector<std::string>{"gpu", "heavy"});
  CHECK(document.keys("absent").empty());
}

TEST_CASE("a construct the reader does not support fails with its line", "[config]") {
  struct unsupported {
    std::string_view text_;
    std::string_view line_;
    std::string_view names_;
  };
  for (auto const& each : {unsupported{"[daemon]\nx = [1, 2]\n", "2", "arrays"},
                           unsupported{"\n[daemon]\nx = { a = 1 }\n", "3", "inline tables"},
                           unsupported{"x = 'literal'\n", "1", "literal strings"},
                           unsupported{"x = \"\"\"multi\nline\"\"\"\n", "1", "multi-line"},
                           unsupported{"x = 1.\n", "1", "both sides"},
                           unsupported{"x = .5\n", "1", "both sides"},
                           unsupported{"x = 1e3\n", "1", "not supported"},
                           unsupported{"[a.\"\"]\n", "1", "is empty"},
                           unsupported{"[a.\"b\n", "1", "not closed"},
                           unsupported{"[a.\"b\"c]\n", "1", "name"},
                           unsupported{"[a.\"b\".c]\n", "1", "name"},
                           unsupported{"x = 1979-05-27\n", "1", "not supported"},
                           unsupported{"x = 0x10\n", "1", "not supported"},
                           unsupported{"[a.b]\n", "1", "dotted table"},
                           unsupported{"[[a]]\n", "1", "arrays of tables"},
                           unsupported{"a.b = 1\n", "1", "dotted keys"},
                           unsupported{"\"a\" = 1\n", "1", "quoted keys"},
                           unsupported{"[a]\n[a]\n", "2", "written twice"},
                           unsupported{"[a]\nx = 1\nx = 2\n", "3", "written twice"},
                           unsupported{"[a\n", "1", "not closed"},
                           unsupported{"[a] x\n", "1", "comment"},
                           unsupported{"x = \"open\n", "1", "not closed"},
                           unsupported{"x = \"a\" y\n", "1", "comment"},
                           unsupported{"x = \"\\q\"\n", "1", "escape"},
                           unsupported{"x = \"\\ud800\"\n", "1", "unicode scalar"},
                           unsupported{"x =\n", "1", "no value"},
                           unsupported{"just words\n", "1", "key = value"},
                           unsupported{"x = 99999999999999999999\n", "1", "out of range"}}) {
    INFO(each.text_);
    auto const message = parse_error(std::string{each.text_});
    CHECK(message.starts_with(std::format("config.toml:{}: ", each.line_)));
    CHECK(message.contains(each.names_));
  }
}

TEST_CASE("a missing file is empty and an unreadable one names its path", "[config]") {
  auto const directory = std::filesystem::temp_directory_path() / std::format("centurion-config-{}", ::getpid());
  std::filesystem::create_directories(directory);
  auto const missing = cfg::read(directory / "config.toml");
  REQUIRE(missing.has_value());
  CHECK(missing->find("daemon", "database") == nullptr);

  auto const bad = directory / "bad.toml";
  {
    auto out = std::ofstream{bad};
    out << "[daemon]\ndatabase = [\"a\"]\n";
  }
  auto const failed = cfg::read(bad);
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().starts_with(bad.string() + ":2: "));
  CHECK(failed.error().contains("the key 'database': arrays are not supported"));
  std::filesystem::remove_all(directory);
}

TEST_CASE("the home is CENTURION_HOME when it is set and not empty, else ~/.centurion", "[config]") {
  {
    auto const environment = scoped_environment{"CENTURION_HOME", "/opt/centurion-home"};
    CHECK(cfg::home() == std::filesystem::path{"/opt/centurion-home"});
  }
  {
    auto const unset = scoped_environment{"CENTURION_HOME", std::nullopt};
    auto const home  = scoped_environment{"HOME", "/home/someone"};
    CHECK(cfg::home() == std::filesystem::path{"/home/someone/.centurion"});
  }
  {
    auto const empty = scoped_environment{"CENTURION_HOME", ""};
    auto const home  = scoped_environment{"HOME", "/home/someone"};
    CHECK(cfg::home() == std::filesystem::path{"/home/someone/.centurion"});
  }
}
