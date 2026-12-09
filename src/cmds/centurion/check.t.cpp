// `centurion.check@1` through the command tree, as the binary composes it: Centurion's registry with the process
// install applied. It runs the supervisor's fixture tool in a temporary worktree; no shell beyond /bin/sh for the
// plugin's example, no network and no vendor binary.
#include <catch2/catch_test_macros.hpp>

#include <sys/stat.h>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.async;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.host;
import centurion.process.install;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace json   = centurion::engine::json;

constexpr auto fixture = std::string_view{CENTURION_SUPERVISOR_FIXTURE};

auto quote(std::string_view text) -> std::string {
  auto result = std::string{"\""};
  for (auto const c : text) {
    if (c == '"' || c == '\\') {
      result += '\\';
    }
    result += c;
  }
  return result + '"';
}

auto read(fs::path const& path) -> std::string {
  auto file = std::ifstream{path, std::ios::binary};
  return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

auto write(fs::path const& path, std::string_view text) -> void {
  fs::create_directories(path.parent_path());
  auto file = std::ofstream{path, std::ios::binary | std::ios::trunc};
  file << text;
  REQUIRE(file.good());
}

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

/// A temporary directory holding a worktree, and a runtime built the way `centurion`'s main builds it.
class bench {
  fs::path                         _root;
  engine::async::thread_executor   _executor;
  engine::runtime::runtime_options _options;

public:
  /// @param with_install Whether the process install is applied, as in the binary.
  explicit bench(bool with_install = true) {
    auto pattern = (fs::temp_directory_path() / "centurion-check-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    fs::create_directories(worktree());
    auto extensions = centurion::host::make_extensions(_executor);
    REQUIRE(extensions.has_value());
    _options = centurion::host::runtime_options(_root / "centurion.db", *extensions);
    if (with_install) {
      auto installed = centurion::process::install(**extensions, _options);
      REQUIRE(installed.has_value());
    }
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto root() const -> fs::path {
    return _root;
  }
  [[nodiscard]] auto worktree() const -> fs::path {
    return _root / "wt";
  }

  /// Runs `centurion --database <db> <words...>`.
  [[nodiscard]] auto cli(std::vector<std::string> words) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", (_root / "centurion.db").string()});
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto application = app::make_application(_options);
    REQUIRE(application.has_value());
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }

  /// A `process.exec` grant of @p programs in the worktree.
  [[nodiscard]] auto grant(std::vector<std::string> const& programs) const -> std::string {
    auto list = std::string{};
    for (auto const& program : programs) {
      list += (list.empty() ? "" : ",") + quote(program);
    }
    return std::format(
        R"([{{"capability":"process.exec","limits":{{"worktree":{},"programs":[{}],"max_deadline_ms":60000,"max_output_bytes":65536}}}}])",
        quote(worktree().string()), list);
  }

  /// Writes the script that runs the fixture twice through `centurion.check@1`, and returns its path.
  [[nodiscard]] auto script() const -> fs::path {
    auto const path = _root / "check_twice.lua";
    write(path, R"lua(
local input = json.decode(workflow.input())
local function check(key, name, argv)
  return json.decode(workflow.activity(key, "centurion.check@1", json.encode({ name = name, argv = argv })))
end
local ok = check("ok", "fine", { input.fixture, "--exit", "0" })
local bad = check("bad", "broken", { input.fixture, "--err", "fail", "--exit", "1" })
return workflow.complete(json.encode({ ok = ok, bad = bad }))
)lua");
    return path;
  }

  [[nodiscard]] auto run_script(std::string const& grants) const -> outcome {
    auto const input = std::format(R"({{"fixture":{}}})", quote(fixture));
    auto       words = std::vector<std::string>{"--json",           "script",     "run",     script().string(),
                                                "--engine-version", "lua-5.5-v7", "--input", input,
                                                "--wait",           "--timeout",  "30"};
    if (!grants.empty()) {
      words.insert(words.end(), {"--grants", grants});
    }
    return cli(std::move(words));
  }
};

auto parse(std::string const& text) -> json::document {
  INFO(text);
  auto parsed = json::document::parse(text);
  REQUIRE(parsed.has_value());
  return std::move(*parsed);
}

auto string_at(json::document const& document, std::string_view pointer) -> std::string {
  CAPTURE(pointer);
  auto found = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<std::string>(); });
  REQUIRE(found.has_value());
  return *found;
}

auto bool_at(json::document const& document, std::string_view pointer) -> bool {
  CAPTURE(pointer);
  auto found = document.root().at_pointer(pointer).and_then([](json::value v) { return v.get<bool>(); });
  REQUIRE(found.has_value());
  return *found;
}

} // namespace

TEST_CASE("a script runs centurion.check twice under a process.exec grant", "[check]") {
  auto const space = bench{};
  auto const ran   = space.run_script(space.grant({std::string{fixture}}));
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  CHECK(string_at(result, "/status") == "completed");
  CHECK(string_at(result, "/result/ok/name") == "fine");
  CHECK(bool_at(result, "/result/ok/passed"));
  CHECK_FALSE(bool_at(result, "/result/ok/timed_out"));
  CHECK_FALSE(bool_at(result, "/result/bad/passed"));
  CHECK(string_at(result, "/result/bad/name") == "broken");
  CHECK(string_at(result, "/result/bad/stderr/text") == "fail");

  auto const effects = space.cli({"--json", "run", "effects", string_at(result, "/id")});
  INFO(effects.out_ << effects.err_);
  REQUIRE(effects.code_ == 0);
  auto const calls = parse(effects.out_);
  CHECK(effects.out_.contains("process.exec"));
  CHECK(effects.out_.contains("run_again"));
  CHECK_FALSE(effects.out_.contains(R"("rule":"once")"));
  auto count = std::size_t{};
  for (auto at = effects.out_.find(R"("capability":"process.exec")"); at != std::string::npos;
       at      = effects.out_.find(R"("capability":"process.exec")", at + 1)) {
    ++count;
  }
  CHECK(count == 2);
}

TEST_CASE("a run without the process.exec grant fails the activity", "[check]") {
  auto const space = bench{};
  auto const ran   = space.run_script("");
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
  CHECK((ran.out_ + ran.err_).contains("capability_not_granted"));
}

TEST_CASE("without the install nothing registers the check activity", "[check]") {
  auto const space = bench{false};
  auto const ran   = space.run_script(space.grant({std::string{fixture}}));
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
}

TEST_CASE("the plugin's example bundle runs against a worktree", "[check][example]") {
  auto const space  = bench{};
  auto const bundle = space.root() / "bundle";
  fs::create_directories(bundle);
  for (auto const* file : {"bundle.json", "main.lua"}) {
    fs::copy_file(fs::path{CENTURION_CHECK_EXAMPLE} / file, bundle / file);
  }
  auto       manifest    = read(bundle / "bundle.json");
  auto const placeholder = std::string{"/absolute/path/to/worktree"};
  REQUIRE(manifest.contains(placeholder));
  manifest.replace(manifest.find(placeholder), placeholder.size(), space.worktree().string());
  write(bundle / "bundle.json", manifest);
  write(space.worktree() / "build.sh", "echo building\n");
  write(space.worktree() / "test.sh", "echo testing\n");

  auto const installed = space.cli({"bundle", "install", bundle.string()});
  INFO(installed.out_ << installed.err_);
  REQUIRE(installed.code_ == 0);
  auto const ran = space.cli({"--json", "run", "start", "example-check", "--wait", "--timeout", "30", "--local"});
  INFO(ran.out_ << ran.err_);
  REQUIRE(ran.code_ == 0);
  auto const result = parse(ran.out_);
  CHECK(string_at(result, "/status") == "completed");
  CHECK(bool_at(result, "/result/passed"));
  CHECK(string_at(result, "/result/build") == "building\n");
  CHECK(string_at(result, "/result/test") == "testing\n");

  // A failing script is a value the workflow turns into its own failure.
  write(space.worktree() / "test.sh", "echo broken >&2\nexit 3\n");
  auto const again =
      space.cli({"--json", "run", "start", "example-check", "--wait", "--timeout", "30", "--local", "--key", "again"});
  INFO(again.out_ << again.err_);
  CHECK(again.code_ != 0);
  CHECK((again.out_ + again.err_).contains("test_failed"));
}

TEST_CASE("a bundle that grants a vendor agent fails at the start", "[check]") {
  auto const space  = bench{};
  auto const bundle = space.root() / "bundle";
  fs::create_directories(bundle);
  for (auto const* file : {"bundle.json", "main.lua"}) {
    fs::copy_file(fs::path{CENTURION_CHECK_EXAMPLE} / file, bundle / file);
  }
  auto const fake = space.root() / "bin" / "codex";
  write(fake, "#!/bin/sh\nexit 0\n");
  REQUIRE(::chmod(fake.c_str(), 0755) == 0);
  auto manifest = read(bundle / "bundle.json");
  for (auto const& [from, to] : {std::pair{std::string{"/absolute/path/to/worktree"}, space.worktree().string()},
                                 std::pair{std::string{"/bin/sh"}, fake.string()}}) {
    REQUIRE(manifest.contains(from));
    manifest.replace(manifest.find(from), from.size(), to);
  }
  write(bundle / "bundle.json", manifest);

  auto const installed = space.cli({"bundle", "install", bundle.string()});
  INFO(installed.out_ << installed.err_);
  REQUIRE(installed.code_ == 0);
  auto const ran = space.cli({"--json", "run", "start", "example-check", "--wait", "--timeout", "30", "--local"});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
  CHECK((ran.out_ + ran.err_).contains("grant_refused"));
  CHECK((ran.out_ + ran.err_).contains("vendor agent"));
}
