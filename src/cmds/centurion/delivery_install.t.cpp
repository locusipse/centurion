// `centurion delivery install` (ADR-0115 section 3): the delivery chain's seven stage bundles and `centurion-agent-call@2`,
// installed from a plugin directory with their placeholders filled in, offline and in-process.
#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.daemon;
import centurion.engine.cli;
import centurion.engine.commands;

namespace {

namespace app = centurion::cmd::centurion;
namespace fs  = std::filesystem;

constexpr auto stage_names = std::array<std::string_view, 7>{"conductor", "spec", "plan", "build", "review", "decide", "revise"};

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

auto read(fs::path const& path) -> std::string {
  auto file = std::ifstream{path, std::ios::binary};
  return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

// One database in a scratch directory, with a repository to install the chain for. CENTURION_HOME is the directory, so the
// run reads no real `config.toml`.
class bench {
  fs::path                                                        _root;
  std::vector<std::pair<std::string, std::optional<std::string>>> _before;

  void set(std::string name, std::optional<std::string> value) {
    auto const* current = std::getenv(name.c_str());
    _before.emplace_back(name, current != nullptr ? std::optional<std::string>{current} : std::nullopt);
    restore(name, value);
  }
  static void restore(std::string const& name, std::optional<std::string> const& value) {
    if (value) {
      ::setenv(name.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(name.c_str());
    }
  }

public:
  bench() {
    auto pattern = std::string{"/tmp/cdi-XXXXXX"};
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    set("CENTURION_HOME", _root.string());
    set("CENTURION_DATABASE", std::nullopt);
    set("CENTURION_STORE", std::nullopt);
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    for (auto const& [name, value] : _before | std::views::reverse) {
      restore(name, value);
    }
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto database() const -> fs::path {
    return _root / "c.db";
  }
  /// A directory with a `.git`, as a repository's top looks to the command.
  [[nodiscard]] auto repository(std::string_view name) const -> fs::path {
    auto const path = _root / name;
    fs::create_directories(path / ".git");
    return path;
  }
  /// Every byte the database holds, and its journal, for a search of what was installed.
  [[nodiscard]] auto stored() const -> std::string {
    auto content = std::string{};
    for (auto const* suffix : {"", "-wal"}) {
      content += read(fs::path{database().string() + suffix});
    }
    return content;
  }

  [[nodiscard]] auto cli(std::vector<std::string> words) const -> outcome {
    auto composed = centurion::daemon::compose(database());
    REQUIRE(composed.has_value());
    auto application = app::make_application(composed->options_, centurion::engine::commands::daemon_mode::never);
    REQUIRE(application.has_value());
    words.insert(words.begin(), {"centurion", "--database", database().string(), "--daemon", "never"});
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = app::run_command_line(*application, pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }

  /// `delivery install --from` the checkout's plugin, for @p repository, with @p more words.
  [[nodiscard]] auto install(fs::path const& repository, std::vector<std::string> more = {}) const -> outcome {
    auto words = std::vector<std::string>{"delivery", "install",        "--repository", repository.string(),
                                          "--from",   CENTURION_PLUGIN, "--git",        "/opt/test/bin/git"};
    words.insert(words.end(), more.begin(), more.end());
    return cli(std::move(words));
  }
};

} // namespace

TEST_CASE("the three placeholders are filled in, escaped as JSON, with the check programs one string each",
          "[centurion][delivery]") {
  auto const text = std::string_view{
      R"({"repository":"/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH","again":"/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH",)"
      R"("programs":["/REPLACE/WITH/ABSOLUTE/PATH/TO/git","/REPLACE/WITH/ABSOLUTE/PATH/TO/CHECK_PROGRAM"]})"};
  auto const filled = app::fill_delivery_placeholders(
      text, {.repository_ = "/r/with \"quote\" and \\", .git_ = "/usr/bin/git", .check_programs_ = {"/bin/sh", "/usr/bin/make"}});
  CHECK(filled == R"({"repository":"/r/with \"quote\" and \\","again":"/r/with \"quote\" and \\",)"
                  R"("programs":["/usr/bin/git","/bin/sh", "/usr/bin/make"]})");
  CHECK_FALSE(filled.contains("/REPLACE/"));
}

TEST_CASE("every delivery manifest holds the placeholders the command fills, and no other", "[centurion][delivery]") {
  auto const plugin = fs::path{CENTURION_PLUGIN};
  for (auto const stage : stage_names) {
    auto const text   = read(plugin / "delivery" / std::string{stage} / "bundle.json");
    auto const filled = app::fill_delivery_placeholders(text, {.repository_ = "/r", .git_ = "/g", .check_programs_ = {"/c"}});
    INFO(stage);
    CHECK_FALSE(filled.contains("/REPLACE/"));
    // Only `decide`, which holds no grant, has no placeholder.
    CHECK((stage == "decide") != text.contains("/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH"));
  }
  CHECK(read(plugin / "skills/author-workflow/library/agent-call/bundle.json").find("/REPLACE/") == std::string::npos);
}

TEST_CASE("delivery install --from a checkout installs the seven stages and the agent-call library, with no placeholder left",
          "[centurion][delivery]") {
  bench const here;
  auto const  repository = here.repository("repo");
  auto const  installed  = here.install(repository);
  INFO(installed.out_ << installed.err_);
  REQUIRE(installed.code_ == 0);
  for (auto const stage : stage_names) {
    CHECK(installed.out_.contains(std::format("installed centurion-delivery-{}@1", stage)));
  }
  CHECK(installed.out_.contains("installed centurion-agent-call@2"));

  auto const listed = here.cli({"bundle", "list"});
  INFO(listed.out_ << listed.err_);
  REQUIRE(listed.code_ == 0);
  for (auto const stage : stage_names) {
    CHECK(listed.out_.contains(std::format("centurion-delivery-{}@1", stage)));
  }
  CHECK(listed.out_.contains("centurion-agent-call@2"));

  // What the database holds names the repository (the control), the git and the default check programs, and no placeholder.
  auto const stored = here.stored();
  CHECK(stored.contains(repository.string()));
  CHECK(stored.contains("/opt/test/bin/git"));
  CHECK(stored.contains("/usr/bin/make"));
  CHECK_FALSE(stored.contains("/REPLACE/WITH"));
}

TEST_CASE("the check programs are the --check values, repeated or not, else /bin/sh and /usr/bin/make", "[centurion][delivery]") {
  bench const here;
  auto const  repository = here.repository("repo");
  auto const  installed  = here.install(repository, {"--check", "/opt/a/lint", "--check=/opt/b/test"});
  INFO(installed.out_ << installed.err_);
  REQUIRE(installed.code_ == 0);
  auto const stored = here.stored();
  CHECK(stored.contains("/opt/a/lint"));
  CHECK(stored.contains("/opt/b/test"));
  CHECK_FALSE(stored.contains("/usr/bin/make"));
  CHECK_FALSE(stored.contains("/REPLACE/WITH"));
}

TEST_CASE("a second install for the same repository changes nothing, and one for another repository fails naming the bundles",
          "[centurion][delivery]") {
  bench const here;
  REQUIRE(here.install(here.repository("one")).code_ == 0);

  auto const again = here.install(here.repository("one"));
  INFO(again.out_ << again.err_);
  REQUIRE(again.code_ == 0);
  CHECK(again.out_.contains("unchanged centurion-delivery-conductor@1"));
  CHECK_FALSE(again.out_.contains("installed centurion-delivery"));

  auto const other = here.install(here.repository("two"));
  INFO(other.out_ << other.err_);
  CHECK(other.code_ != 0);
  CHECK(other.err_.contains("centurion-delivery-build"));
  CHECK(other.err_.contains("one repository's delivery chain"));
  CHECK(other.err_.contains("centurion-agent-call@2"));
}

TEST_CASE("delivery install refuses what it cannot use before it installs anything", "[centurion][delivery]") {
  bench const here;
  auto const  repository = here.repository("repo");

  auto const none = here.cli({"delivery", "install", "--from", CENTURION_PLUGIN});
  CHECK(none.code_ != 0);
  CHECK(none.err_.contains("--repository is required"));

  auto const missing =
      here.cli({"delivery", "install", "--repository", (repository / "nowhere").string(), "--from", CENTURION_PLUGIN});
  CHECK(missing.code_ != 0);
  CHECK(missing.err_.contains("is not a directory"));

  auto const bare = (here.database().parent_path() / "bare");
  fs::create_directories(bare);
  auto const ungit = here.cli({"delivery", "install", "--repository", bare.string(), "--from", CENTURION_PLUGIN});
  CHECK(ungit.code_ != 0);
  CHECK(ungit.err_.contains("no .git"));

  auto const empty = here.cli({"delivery", "install", "--repository", repository.string(), "--from", bare.string()});
  CHECK(empty.code_ != 0);
  CHECK(empty.err_.contains("holds no delivery bundles"));

  auto const nogit = here.cli(
      {"delivery", "install", "--repository", repository.string(), "--from", CENTURION_PLUGIN, "--git", "no-such-program-here"});
  CHECK(nogit.code_ != 0);
  CHECK(nogit.err_.contains("is not on PATH"));

  CHECK(here.cli({"bundle", "list"}).out_.empty());
}

TEST_CASE("without --from the plugin is read from beside the executable's share/", "[centurion][delivery]") {
  auto const beside = app::plugin_beside_executable();
  REQUIRE(beside.has_value());
  CHECK(beside->is_absolute());
  CHECK(beside->string().ends_with("/share/centurion/plugins/centurion"));
}
