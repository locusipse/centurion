// A run that ends in a draft pull request, through the command tree as the binary composes it: a repository with a branch
// to publish, a local bare repository that stands for the GitHub remote behind a stand-in `git`, a stand-in `gh` that keeps the
// pull requests in a file, and a bundle that prepares a publication, asks a gate and publishes. No network is used and no
// model is called. The stand-ins record every call they get beside their own copy, so a test reads what git and gh were asked.
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.daemon;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.engine.runtime;

namespace {

namespace app    = centurion::cmd::centurion;
namespace fs     = std::filesystem;
namespace json   = centurion::engine::json;
namespace daemon = centurion::daemon;

constexpr auto remote_url = std::string_view{"git@github.com:acme/widgets.git"};

auto quote(std::string_view text) -> std::string {
  auto result = std::string{"\""};
  for (auto const c : text) {
    if (c == '"' || c == '\\') {
      result += '\\';
      result += c;
    } else if (c == '\n') {
      result += "\\n";
    } else {
      result += c;
    }
  }
  return result + '"';
}

auto write(fs::path const& path, std::string_view text) -> void {
  fs::create_directories(path.parent_path());
  auto file = std::ofstream{path, std::ios::binary | std::ios::trunc};
  file << text;
  REQUIRE(file.good());
}

auto read(fs::path const& path) -> std::string {
  auto file = std::ifstream{path, std::ios::binary};
  return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

auto shell(std::string const& command) -> int {
  return std::system(command.c_str());
}

// What a command printed, without its trailing newline.
auto capture(std::string const& command, fs::path const& scratch) -> std::string {
  auto const file = scratch / "capture.txt";
  REQUIRE(shell("(" + command + ") > '" + file.string() + "' 2>&1") == 0);
  auto text = read(file);
  while (!text.empty() && text.back() == '\n') {
    text.pop_back();
  }
  return text;
}

// The absolute path of the `git` on PATH.
auto find_git() -> std::string {
  auto const* path = std::getenv("PATH");
  REQUIRE(path != nullptr);
  auto stream = std::istringstream{path};
  auto part   = std::string{};
  while (std::getline(stream, part, ':')) {
    auto const candidate = fs::path{part} / "git";
    if (!part.empty() && fs::exists(candidate)) {
      return candidate.string();
    }
  }
  FAIL("no git on PATH");
  return {};
}

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

/// Sets environment variables for one test and restores them at its end.
class environment {
  std::vector<std::pair<std::string, std::optional<std::string>>> _before;

public:
  void set(std::string name, std::optional<std::string> value) {
    auto const* current = std::getenv(name.c_str());
    _before.emplace_back(name, current != nullptr ? std::optional<std::string>{current} : std::nullopt);
    apply(name, value);
  }
  environment()                                      = default;
  environment(environment const&)                    = delete;
  auto operator=(environment const&) -> environment& = delete;
  ~environment() {
    for (auto const& [name, value] : _before | std::views::reverse) {
      apply(name, value);
    }
  }

private:
  static void apply(std::string const& name, std::optional<std::string> const& value) {
    if (value) {
      ::setenv(name.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(name.c_str());
    }
  }
};

/// A repository with a branch to publish, the local bare repository that stands for its GitHub remote, the stand-ins for `git`
/// and `gh`, and the composition the binary builds, with a bundle that publishes.
class publish_space {
  fs::path            _root;
  std::string         _git;
  environment         _environment;
  daemon::composition _composition;
  daemon::composition _client;

  void sh(std::string const& command) const {
    INFO(command);
    REQUIRE(shell(command) == 0);
  }

public:
  publish_space() : _git(find_git()) {
    auto pattern = (fs::temp_directory_path() / "centurion-publish-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    // No operator configuration is read: HOME is a directory with an empty git configuration, and no ssh agent is named.
    fs::create_directories(home());
    write(home() / ".gitconfig", "");
    _environment.set("HOME", home().string());
    _environment.set("CENTURION_HOME", (_root / "centurion-home").string());
    _environment.set("CENTURION_DATABASE", std::nullopt);
    _environment.set("CENTURION_STORE", std::nullopt);
    _environment.set("SSH_AUTH_SOCK", std::nullopt);
    for (auto const* name : {"GH_TOKEN", "GITHUB_TOKEN", "GIT_ASKPASS", "SSH_ASKPASS", "GIT_SSH_COMMAND"}) {
      _environment.set(name, std::nullopt);
    }
    auto const identity = std::string{" -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false"};
    fs::create_directories(repository());
    write(repository() / "NOTES.md", "The colour of the sky in this repo is teal.\n");
    sh("git init -q -b main '" + repository().string() + "' && git -C '" + repository().string() + "' add -A && git -C '" +
       repository().string() + "'" + identity + " commit -q -m init");
    sh("git init -q --bare -b main '" + remote().string() + "' && git -C '" + repository().string() + "' push -q '" +
       remote().string() + "' main");
    // The branch to publish: one commit past main.
    sh("git -C '" + repository().string() + "' switch -q -c centurion/change");
    write(repository() / "src/widget.txt", "a widget\n");
    sh("git -C '" + repository().string() + "' add -A && git -C '" + repository().string() + "'" + identity +
       " commit -q -m 'Add the widget'");
    sh("git -C '" + repository().string() + "' switch -q main");
    // The stand-ins, each with its state beside its own copy.
    for (auto const* name : {"fake-git", "fake-gh"}) {
      fs::create_directories(bin());
      fs::copy_file(std::string{name} == "fake-git" ? CENTURION_FAKE_GIT : CENTURION_FAKE_GH, bin() / name,
                    fs::copy_options::overwrite_existing);
    }
    write(bin() / "real-git", _git);
    write(bin() / "remote-url", std::string{remote_url});
    write(bin() / "remote-path", remote().string());
    auto composed = daemon::compose(_root / "centurion.db");
    REQUIRE(composed.has_value());
    _composition = std::move(*composed);
    // These tests are about something else, so no start is held for the list of folders and programs.
    _composition.options_.start_check_ = {};
    auto client                        = daemon::compose(_root / "centurion.db");
    REQUIRE(client.has_value());
    _client                       = std::move(*client);
    _client.options_.start_check_ = {};
    install_bundle();
  }
  publish_space(publish_space const&)                    = delete;
  auto operator=(publish_space const&) -> publish_space& = delete;
  ~publish_space() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto root() const -> fs::path {
    return _root;
  }
  [[nodiscard]] auto home() const -> fs::path {
    return _root / "home";
  }
  [[nodiscard]] auto repository() const -> fs::path {
    return _root / "repo";
  }
  [[nodiscard]] auto remote() const -> fs::path {
    return _root / "remote.git";
  }
  [[nodiscard]] auto bin() const -> fs::path {
    return _root / "bin";
  }

  /// A git command in the repository, printed.
  [[nodiscard]] auto git(std::string const& words) const -> std::string {
    return capture("git -C '" + repository().string() + "' " + words, _root);
  }

  /// The branches the remote holds, one `name hash` line each.
  [[nodiscard]] auto remote_branches() const -> std::string {
    return capture("git --git-dir '" + remote().string() + "' for-each-ref --format='%(refname) %(objectname)' refs/heads",
                   _root);
  }

  /// How many pull requests the stand-in `gh` holds.
  [[nodiscard]] auto pull_requests() const -> std::size_t {
    auto const text = read(bin() / "pulls.json");
    if (text.empty()) {
      return 0;
    }
    auto parsed = json::document::parse(text);
    REQUIRE(parsed.has_value());
    auto const array = parsed->root().get_array();
    REQUIRE(array.has_value());
    return array->size();
  }

  /// The grant of `git.publish` the bundle holds.
  [[nodiscard]] auto grant() const -> std::string {
    return std::format(R"({{"capability":"git.publish","limits":{{"repository":{},"remote_url":{},)"
                       R"("github":{{"owner":"acme","name":"widgets"}},"base":"main","branch_prefix":"centurion/",)"
                       R"("draft":true,"git":{},"gh":{},"max_title_bytes":256,"max_body_bytes":16384}}}})",
                       quote(repository().string()), quote(remote_url), quote((bin() / "fake-git").string()),
                       quote((bin() / "fake-gh").string()));
  }

  /// The bundle: the input's `mode` says what it does. `direct` prepares a publication and publishes it at once, under a gate key
  /// nobody opened.
  void install_bundle() const {
    auto const bundle = _root / "bundle";
    write(
        bundle / "bundle.json",
        std::format(
            R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":[],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"name":"publish-steps","version":1,"entry":"main.lua","lua_version":"5.5",)"
            R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":true,)"
            R"("required":{{"mode":"string"}}}},"authorized_principals":["local"],"needs":[{},)"
            R"({{"capability":"store.put","limits":{{"records":["gate","gate_settlement"]}}}},)"
            R"({{"capability":"store.read","limits":{{"records":["gate_answer"]}}}}]}})",
            grant()));
    write(bundle / "main.lua", R"lua(
local wf = require("centurion.workflow")
local input = json.decode(workflow.input())
if input.mode == "direct" then
  local prepared = json.decode(workflow.activity("prepare", "centurion.publish-prepare@1", json.encode({
    branch = "centurion/change", title = "Add the widget", body = "Adds the widget.\n", step_key = "publish-1" })))
  local published = json.decode(workflow.activity("publish", "centurion.publish@1", json.encode({
    publication_id = prepared.publication_id, gate_key = "phase-1.gate-1" })))
  return workflow.complete(json.encode(published))
end
local prepared = wf.publish_prepare({ branch = "centurion/change", title = "Add the widget", body = "Adds the widget.\n" })
local approved, answer
if input.mode == "unshown" then
  approved, answer = wf.gate("pr", "Open the pull request?", { publication = prepared.publication_id })
elseif input.mode == "plain" then
  approved, answer = wf.gate("pr", "Open this pull request?\n\n" .. prepared.block)
else
  approved, answer = wf.gate("pr", "Open this pull request?\n\n" .. prepared.block, { publication = prepared.publication_id })
end
if not approved then
  return wf.fail("pr_rejected", "the pr gate (" .. answer.key .. ") was rejected")
end
local pull = wf.publish(prepared.publication_id, answer.key)
return workflow.complete(json.encode(pull))
)lua");
    auto const installed = cli({"bundle", "install", bundle.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
  }

  [[nodiscard]] auto cli(std::vector<std::string> words, bool as_client = false) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", (_root / "centurion.db").string()});
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto application = app::make_application(as_client ? _client.options_ : _composition.options_,
                                             centurion::engine::commands::daemon_mode::join);
    REQUIRE(application.has_value());
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }

  /// The options a runtime that serves the run is opened with.
  [[nodiscard]] auto options() const -> centurion::engine::runtime::runtime_options const& {
    return _composition.options_;
  }

  /// Opens a runtime on the database, as `serve` does, until the run @p run ends, and returns `run show --json` of it.
  [[nodiscard]] auto serve_until_done(std::string const& run) const -> outcome {
    auto host = centurion::engine::runtime::runtime::open(options());
    REQUIRE(host.has_value());
    REQUIRE(host->recover().has_value());
    REQUIRE(host->start().has_value());
    auto shown = outcome{};
    for (auto tries = 0; tries < 600; ++tries) {
      shown = cli({"--json", "run", "show", run}, true);
      if (shown.out_.contains(R"("status":"completed")") || shown.out_.contains(R"("status":"failed")")) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }
    static_cast<void>(host->stop());
    return shown;
  }

  /// The id of the one question that waits.
  [[nodiscard]] auto question() const -> std::string {
    auto const listed = cli({"--json", "interaction", "list"}, true);
    REQUIRE(listed.code_ == 0);
    auto parsed = json::document::parse(listed.out_);
    REQUIRE(parsed.has_value());
    auto const list = parsed->root().get_array().or_else(
        [&](auto const&) { return parsed->root().at_key("interactions").and_then([](json::value v) { return v.get_array(); }); });
    REQUIRE(list.has_value());
    REQUIRE(list->size() == 1);
    return (*list->begin()).at_key("id").and_then([](json::value v) { return v.get<std::string>(); }).value_or("");
  }

  /// Starts the bundle in mode @p mode and waits for it.
  [[nodiscard]] auto start(std::string const& mode, std::string const& key) const -> outcome {
    return cli({"--json", "run", "start", "publish-steps", "--input", std::format(R"({{"mode":"{}"}})", mode), "--wait",
                "--timeout", "60", "--local", "--key", key});
  }
};

} // namespace

TEST_CASE("publish without an approved gate pushes nothing and opens no pull request", "[publish]") {
  auto const space = publish_space{};
  REQUIRE(space.remote_branches() == space.git("rev-parse main").insert(0, "refs/heads/main "));

  auto const ran = space.start("direct", "direct");
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
  CHECK((ran.out_ + ran.err_).contains("not_approved"));

  // The remote still holds only main, and the pull request list is untouched.
  CHECK(space.remote_branches() == space.git("rev-parse main").insert(0, "refs/heads/main "));
  CHECK(space.pull_requests() == 0);
}

namespace {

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

/// Starts the bundle in @p mode and returns the id of its run once it waits at the gate.
auto start_to_gate(publish_space const& space, std::string const& mode) -> std::string {
  auto const ran = space.start(mode, mode);
  INFO(ran.out_ << ran.err_);
  auto const waiting = parse(ran.out_);
  REQUIRE(string_at(waiting, "/status") == "waiting_user");
  return string_at(waiting, "/id");
}

auto nothing_left_the_machine(publish_space const& space) -> void {
  CHECK(space.remote_branches() == space.git("rev-parse main").insert(0, "refs/heads/main "));
  CHECK(space.pull_requests() == 0);
  CHECK_FALSE(read(space.bin() / "git.log").contains("[push]"));
}

} // namespace

TEST_CASE("a person's approval of the gate ends the run in a draft pull request", "[publish]") {
  auto const space = publish_space{};
  auto const run   = start_to_gate(space, "full");
  // Until the gate is answered nothing has left the machine.
  nothing_left_the_machine(space);

  auto const approved = space.cli({"gate", "approve", run, "--key", "approve-1"}, true);
  INFO(approved.out_ << approved.err_);
  REQUIRE(approved.code_ == 0);
  auto const shown = space.serve_until_done(run);
  INFO(shown.out_ << shown.err_);
  auto const done = parse(shown.out_);
  REQUIRE(string_at(done, "/status") == "completed");
  CHECK(string_at(done, "/result/outcome") == "opened");
  CHECK(string_at(done, "/result/branch") == "centurion/change");
  CHECK(string_at(done, "/result/url") == "https://github.com/acme/widgets/pull/1");
  CHECK(string_at(done, "/result/head") == space.git("rev-parse centurion/change"));

  CHECK(space.remote_branches().contains("refs/heads/centurion/change " + space.git("rev-parse centurion/change")));
  REQUIRE(space.pull_requests() == 1);
  auto const pulls = parse(read(space.bin() / "pulls.json"));
  CHECK(pulls.root().at_pointer("/0/draft").and_then([](json::value v) { return v.get<bool>(); }).value_or(false));
  CHECK(string_at(pulls, "/0/title") == "Add the widget");
  CHECK(string_at(pulls, "/0/base/ref") == "main");
}

TEST_CASE("a rejected gate publishes nothing", "[publish]") {
  auto const space = publish_space{};
  auto const run   = start_to_gate(space, "full");
  REQUIRE(space.cli({"gate", "reject", run, "--reason", "not now", "--key", "reject-1"}, true).code_ == 0);
  auto const shown = space.serve_until_done(run);
  INFO(shown.out_ << shown.err_);
  CHECK(shown.out_.contains(R"("status":"failed")"));
  CHECK(shown.out_.contains("pr_rejected"));
  nothing_left_the_machine(space);
}

TEST_CASE("the engine's own answer to the question is not a person's approval under publish", "[publish]") {
  auto const space = publish_space{};
  auto const run   = start_to_gate(space, "full");
  auto const asked = space.question();
  REQUIRE(space.cli({"interaction", "answer", asked, R"({"decision":"approve"})", "--key", "raw-1"}, true).code_ == 0);
  auto const shown = space.serve_until_done(run);
  INFO(shown.out_ << shown.err_);
  CHECK(shown.out_.contains(R"("status":"failed")"));
  CHECK(shown.out_.contains("not_approved"));
  nothing_left_the_machine(space);
}

TEST_CASE("a gate whose summary does not show the publication is refused before anyone is asked", "[publish]") {
  auto const space = publish_space{};
  auto const ran   = space.start("unshown", "unshown");
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
  CHECK((ran.out_ + ran.err_).contains("publication_not_shown"));
  nothing_left_the_machine(space);
}

TEST_CASE("a gate that shows no publication cannot authorise one", "[publish]") {
  auto const space = publish_space{};
  auto const run   = start_to_gate(space, "plain");
  REQUIRE(space.cli({"gate", "approve", run, "--key", "plain-1"}, true).code_ == 0);
  auto const shown = space.serve_until_done(run);
  INFO(shown.out_ << shown.err_);
  CHECK(shown.out_.contains(R"("status":"failed")"));
  CHECK(shown.out_.contains("publication_mismatch"));
  nothing_left_the_machine(space);
}

TEST_CASE("a pull request whose answer was lost is adopted by the retry, and one pull request exists", "[publish]") {
  auto const space = publish_space{};
  auto const run   = start_to_gate(space, "full");
  REQUIRE(space.cli({"gate", "approve", run, "--key", "approve-2"}, true).code_ == 0);
  write(space.bin() / "mode", "create_then_crash");
  auto const shown = space.serve_until_done(run);
  INFO(shown.out_ << shown.err_);
  auto const done = parse(shown.out_);
  REQUIRE(string_at(done, "/status") == "completed");
  CHECK(string_at(done, "/result/outcome") == "adopted");
  CHECK(space.pull_requests() == 1);
  CHECK(space.remote_branches().contains("refs/heads/centurion/change"));
}
