// The `git.publish` capability: a branch of a repository is prepared for a gate and, once a person approved the gate, pushed
// and opened as a draft pull request. The repository is real, the GitHub remote is a local bare repository behind a stand-in
// `git`, and the stand-in `gh` keeps the pull requests in a file. No network is used and no model is called. The stand-ins
// record every call and its environment beside their own copy, so a test reads what git and gh were asked.
#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.store;
import centurion.capabilities.git_publish;
import centurion.store;

namespace {

namespace fs     = std::filesystem;
namespace cap    = centurion::engine::capability;
namespace json   = centurion::engine::json;
namespace gp     = centurion::capabilities::git_publish;
namespace store  = centurion::store;
namespace engine = centurion::engine;

constexpr auto remote_url = std::string_view{"git@github.com:acme/widgets.git"};
constexpr auto identity   = std::string_view{"/engine/centurion.db"};
constexpr auto root_run   = std::string_view{"root-run"};
constexpr auto gate_key   = std::string_view{"phase-1.gate-1"};

auto shell(std::string const& command) -> int {
  return std::system(command.c_str());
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

auto parse(std::string_view text) -> json::document {
  auto parsed = json::document::parse(text);
  REQUIRE(parsed.has_value());
  return std::move(*parsed);
}

auto field(json::document const& document, std::string_view key) -> std::string {
  auto found = document.root().at_key(key).and_then([](json::value const& v) { return v.get<std::string>(); });
  return found ? *found : std::string{};
}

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

/// What one call came to: the result when it succeeded, else the refusal's code and whether a retry may help.
struct outcome {
  bool           ok_{};
  json::document value_{parse("{}")};
  std::string    code_;
  bool           retryable_{};
  std::string    message_;
};

/// A repository with a branch to publish, the stand-ins for git and gh, the store, and the capability.
class publish_space {
  fs::path                   _root;
  std::string                _git;
  environment                _environment;
  std::shared_ptr<gp::probe> _probe = std::make_shared<gp::probe>();
  decltype(gp::make({}))     _implementation;
  std::string                _prefix = "centurion/";
  std::string                _base   = "main";

  void sh(std::string const& command) const {
    INFO(command);
    REQUIRE(shell(command) == 0);
  }

public:
  explicit publish_space(std::string base = "main", std::string prefix = "centurion/")
      : _prefix(std::move(prefix)), _base(std::move(base)) {
    auto pattern = (fs::temp_directory_path() / "centurion-git-publish-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    {
      auto const* path = std::getenv("PATH");
      REQUIRE(path != nullptr);
      auto stream = std::istringstream{path};
      auto part   = std::string{};
      while (_git.empty() && std::getline(stream, part, ':')) {
        if (!part.empty() && fs::exists(fs::path{part} / "git")) {
          _git = (fs::path{part} / "git").string();
        }
      }
      REQUIRE_FALSE(_git.empty());
    }
    // No operator configuration is read: HOME holds an empty git configuration, and no token or agent is named.
    fs::create_directories(home());
    write(home() / ".gitconfig", "");
    _environment.set("HOME", home().string());
    _environment.set("SSH_AUTH_SOCK", std::nullopt);
    for (auto const* name : {"GIT_ASKPASS", "SSH_ASKPASS", "GIT_SSH_COMMAND"}) {
      _environment.set(name, std::nullopt);
    }
    auto const where = repository().string();
    fs::create_directories(repository());
    write(repository() / "NOTES.md", "The colour of the sky in this repo is teal.\n");
    sh("git init -q -b main '" + where + "' && git -C '" + where + "' add -A && " + commit_in(where, "init"));
    sh("git init -q --bare -b main '" + remote().string() + "' && git -C '" + where + "' push -q '" + remote().string() +
       "' main");
    sh("git -C '" + where + "' switch -q -c centurion/change");
    write(repository() / "src/widget.txt", "a widget\n");
    sh("git -C '" + where + "' add -A && " + commit_in(where, "Add the widget"));
    sh("git -C '" + where + "' switch -q main");
    fs::create_directories(bin());
    fs::copy_file(CENTURION_FAKE_GIT, bin() / "fake-git", fs::copy_options::overwrite_existing);
    fs::copy_file(CENTURION_FAKE_GH, bin() / "fake-gh", fs::copy_options::overwrite_existing);
    write(bin() / "real-git", _git);
    write(bin() / "remote-url", std::string{remote_url});
    write(bin() / "remote-path", remote().string());
    // The store: opened once, so it exists and is migrated.
    auto opened = store::open_writer(store_file(), identity);
    REQUIRE(opened.has_value());
    _implementation = gp::make({.file_ = store_file(), .identity_ = std::string{identity}, .probe_ = _probe});
  }
  publish_space(publish_space const&)                    = delete;
  auto operator=(publish_space const&) -> publish_space& = delete;
  ~publish_space() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  static auto commit_in(std::string const& where, std::string_view message) -> std::string {
    return "git -C '" + where + "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m '" +
           std::string{message} + "'";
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
  [[nodiscard]] auto store_file() const -> fs::path {
    return _root / "centurion-store.db";
  }
  [[nodiscard]] auto probe() const -> gp::probe& {
    return *_probe;
  }
  [[nodiscard]] auto git_log() const -> std::string {
    return read(bin() / "git.log");
  }
  [[nodiscard]] auto gh_log() const -> std::string {
    return read(bin() / "gh.log");
  }

  /// A git command in the repository, printed without its trailing newline.
  [[nodiscard]] auto git(std::string const& words) const -> std::string {
    auto const file = _root / "capture.txt";
    REQUIRE(shell("(git -C '" + repository().string() + "' " + words + ") > '" + file.string() + "' 2>&1") == 0);
    auto text = read(file);
    while (!text.empty() && text.back() == '\n') {
      text.pop_back();
    }
    return text;
  }

  /// The branches the remote holds, one `name hash` line each.
  [[nodiscard]] auto remote_branches() const -> std::string {
    auto const file = _root / "remote.txt";
    REQUIRE(shell("git --git-dir '" + remote().string() + "' for-each-ref --format='%(refname) %(objectname)' refs/heads > '" +
                  file.string() + "'") == 0);
    auto text = read(file);
    while (!text.empty() && text.back() == '\n') {
      text.pop_back();
    }
    return text;
  }

  [[nodiscard]] auto main_only() const -> std::string {
    return "refs/heads/main " + git("rev-parse main");
  }

  /// The pull requests the stand-in `gh` holds.
  [[nodiscard]] auto pull_requests() const -> json::document {
    auto const text = read(bin() / "pulls.json");
    return parse(text.empty() ? std::string_view{"[]"} : std::string_view{text});
  }

  [[nodiscard]] auto grant_text(std::string_view extra = {}) const -> std::string {
    return std::format(R"({{"repository":{},"remote_url":{},"github":{{"owner":"acme","name":"widgets"}},"base":{},)"
                       R"("branch_prefix":{},"draft":true,"git":{},"gh":{},"max_title_bytes":256,"max_body_bytes":16384{}}})",
                       quote(repository().string()), quote(remote_url), quote(_base), quote(_prefix),
                       quote((bin() / "fake-git").string()), quote((bin() / "fake-gh").string()), extra);
  }

  /// Calls the capability as an installed bundle's run of the root run.
  [[nodiscard]] auto call(std::string_view input, std::string const& grant,
                          engine::store::workflow_origin origin = engine::store::workflow_origin::file,
                          std::string_view               run_id = root_run) const -> outcome {
    auto data     = parse(input);
    auto limits   = parse(grant);
    auto executor = engine::async::thread_executor{};
    auto scope    = engine::async::task_scope{executor};
    auto result   = std::optional<cap::call_outcome>{};
    auto consume  = [&]() -> engine::async::task<void> {
      auto context                = cap::capability_context{};
      context.run_id_             = std::string{run_id};
      context.root_run_id_        = std::string{root_run};
      context.caller_.origin_     = origin;
      context.granted_by_.origin_ = origin;
      result                      = co_await _implementation->call(std::move(context), data.root(), limits.root());
    };
    REQUIRE(scope.spawn(consume()));
    REQUIRE(scope.join().failures_.empty());
    REQUIRE(result.has_value());
    auto done = outcome{};
    if (result->has_value()) {
      done.ok_    = true;
      done.value_ = parse(json::minify((*result)->value_.root()).value_or("{}"));
    } else {
      done.code_      = (*result).error().code_;
      done.retryable_ = (*result).error().retryable_;
      done.message_   = (*result).error().message_;
    }
    return done;
  }

  [[nodiscard]] auto prepare(std::string_view branch = "centurion/change", std::string_view title = "Add the widget",
                             std::string_view body = "Adds the widget.\n", std::string_view step = "phase-1.publish-1") const
      -> outcome {
    return call(std::format(R"({{"operation":"prepare","branch":{},"title":{},"body":{},"step_key":{}}})", quote(branch),
                            json_text(title), json_text(body), quote(step)),
                grant_text());
  }

  [[nodiscard]] auto publish(std::string_view publication_id, std::string_view gate = gate_key,
                             std::string_view run_id = root_run) const -> outcome {
    return call(std::format(R"({{"operation":"publish","publication_id":"{}","gate_key":{}}})", publication_id, quote(gate)),
                grant_text(), engine::store::workflow_origin::file, run_id);
  }

  static auto json_text(std::string_view text) -> std::string {
    auto writer = json::writer{};
    writer.value(text);
    return writer.finish().value_or("\"\"");
  }

  /// Opens a gate that shows @p publication_id and records an answer to it by @p who under @p action, delivered or not.
  void answer_gate(std::string_view publication_id, std::string_view decision, std::string_view action, bool deliver = true,
                   std::string_view gate = gate_key, std::string_view who = "owner") const {
    auto db = store::open_writer(store_file(), identity);
    REQUIRE(db.has_value());
    auto found = store::get_publication(*db, root_run, publication_id);
    REQUIRE(found.has_value());
    REQUIRE(found->has_value());
    auto const shown =
        store::gate{.name_ = "pr", .summary_ = "Approve?\n" + (*found)->content_.block_, .answers_ = {"approve", "reject"}};
    auto const put = store::put_gate(*db, root_run, root_run, gate, shown, publication_id);
    REQUIRE(put.has_value());
    auto actors = store::list_actors(*db);
    REQUIRE(actors.has_value());
    auto actor = std::ranges::find_if(*actors, [&](store::actor const& each) { return each.name_ == who; });
    REQUIRE(actor != actors->end());
    auto const acted = store::action_attempt{.actor_id_    = actor->actor_id_,
                                             .action_      = std::string{action},
                                             .principal_   = actor->principal_,
                                             .request_key_ = std::string{"k-"} + std::string{decision}};
    REQUIRE(store::put_gate_answer(*db, root_run, root_run, gate,
                                   store::gate_answer{.answer_id_      = "answer-1",
                                                      .interaction_id_ = "interaction-1",
                                                      .decision_       = std::string{decision},
                                                      .reason_         = {},
                                                      .by_principal_   = "local"},
                                   acted)
                .has_value());
    REQUIRE(store::put_gate_settlement(*db, root_run, root_run, gate,
                                       store::gate_settlement{.answer_id_ = "answer-1", .decision_ = std::string{decision}})
                .has_value());
    if (deliver) {
      REQUIRE(store::set_action_state(*db, root_run, "gate_answer", store::gate_answer_record_key(root_run, gate, "answer-1"),
                                      store::action_state::delivered)
                  .has_value());
    }
  }

  /// A workflow actor with a record of the gate's answer, as no grant could produce it.
  void add_workflow_actor() const {
    auto db = store::open_writer(store_file(), identity);
    REQUIRE(db.has_value());
    REQUIRE(store::add_actor(*db, store::actor_kind::workflow, "pipeline", "pipeline-bundle").has_value());
  }

  /// Adds @p count commits to the branch, each touching a file of its own when @p own_files, else the same file.
  void add_commits(int count, bool own_files) const {
    auto const where = repository().string();
    sh("git -C '" + where + "' switch -q centurion/change");
    for (auto number = 1; number <= count; ++number) {
      write(repository() / std::format("src/file-{}.txt", own_files ? number : 0), std::format("content {}\n", number));
      sh("git -C '" + where + "' add -A && " + commit_in(where, std::format("commit {}", number)));
    }
    sh("git -C '" + where + "' switch -q main");
  }

  void pretend(std::string const& command) const {
    sh(command);
  }
};

auto hex_of(std::string_view text) -> bool {
  return text.size() == 64 && std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

} // namespace

TEST_CASE("the grant is a closed, checked object", "[publish]") {
  auto const space = publish_space{};
  CHECK(gp::validate_limits(space.grant_text()).has_value());
  auto const with = [&](std::string_view from, std::string_view to) {
    auto text = space.grant_text();
    auto at   = text.find(from);
    REQUIRE(at != std::string::npos);
    text.replace(at, from.size(), to);
    return gp::validate_limits(text);
  };
  CHECK_FALSE(with(R"("draft":true)", R"("draft":false)").has_value());
  CHECK_FALSE(with(R"("branch_prefix":"centurion/")", R"("branch_prefix":"centurion")").has_value());
  CHECK_FALSE(with(R"("owner":"acme")", R"("owner":"someone-else")").has_value());
  CHECK_FALSE(with(R"("remote_url":"git@github.com:acme/widgets.git")", R"("remote_url":"git@example.com:acme/widgets.git")")
                  .has_value());
  CHECK_FALSE(with(R"("max_body_bytes":16384)", R"("max_body_bytes":16385)").has_value());
  CHECK_FALSE(with(R"("max_title_bytes":256)", R"("max_title_bytes":0)").has_value());
  CHECK_FALSE(with(R"("base":"main")", R"("base":"-main")").has_value());
  auto text = space.grant_text();
  text.insert(text.size() - 1, R"(,"token":"x")");
  CHECK_FALSE(gp::validate_limits(text).has_value());
  CHECK_FALSE(gp::validate_limits("{}").has_value());
  CHECK_FALSE(gp::validate_limits("[]").has_value());
  CHECK_FALSE(gp::validate_limits(R"({"repository":"relative"})").has_value());
}

TEST_CASE("a grant that does not parse is refused whatever the origin, and only an installed bundle is admitted", "[publish]") {
  auto const space = publish_space{};
  auto const input =
      std::string{R"({"operation":"publish","publication_id":")" + std::string(64, 'a') + R"(","gate_key":"phase-1.gate-1"})"};
  auto const bad = space.call(input, R"({"repository":"/x"})");
  REQUIRE_FALSE(bad.ok_);
  CHECK(bad.code_ == "invalid_grant");
  auto const generated = space.call(input, space.grant_text(), engine::store::workflow_origin::generated);
  REQUIRE_FALSE(generated.ok_);
  CHECK(generated.code_ == "publish_admission_refused");
  CHECK_FALSE(generated.retryable_);
}

TEST_CASE("prepare records a publication and renders the block a gate must hold", "[publish]") {
  auto const space = publish_space{};
  auto const done  = space.prepare();
  INFO(done.code_ << " " << done.message_);
  REQUIRE(done.ok_);
  auto const id    = field(done.value_, "publication_id");
  auto const block = field(done.value_, "block");
  CHECK(hex_of(id));
  CHECK(field(done.value_, "head") == space.git("rev-parse centurion/change"));
  CHECK(block.contains("acme/widgets"));
  CHECK(block.contains("Base: main"));
  CHECK(block.contains("Branch: centurion/change"));
  CHECK(block.contains("Commits: 1"));
  CHECK(block.contains("Paths (1):\n  src/widget.txt\n"));
  CHECK(block.contains("Title: Add the widget\n"));
  CHECK(block.contains("Body:\n| Adds the widget.\n"));

  auto db = store::open_writer(space.store_file(), identity);
  REQUIRE(db.has_value());
  auto stored = store::get_publication(*db, root_run, id);
  REQUIRE(stored.has_value());
  REQUIRE(stored->has_value());
  CHECK((*stored)->content_.block_ == block);
  CHECK((*stored)->content_.merge_base_ == space.git("rev-parse main"));

  // Nothing left the machine: the remote holds main alone, no pull request exists and git was never asked to push.
  CHECK(space.remote_branches() == space.main_only());
  CHECK(space.pull_requests().root().get_array()->size() == 0);
  CHECK_FALSE(space.git_log().contains("[push]"));
  CHECK(space.probe().pushes_.load() == 0);

  SECTION("the same call again finds the same publication") {
    auto const again = space.prepare();
    REQUIRE(again.ok_);
    CHECK(field(again.value_, "publication_id") == id);
  }
  SECTION("another title is another publication") {
    auto const other = space.prepare("centurion/change", "Another title");
    REQUIRE(other.ok_);
    CHECK(field(other.value_, "publication_id") != id);
  }
}

TEST_CASE("prepare refuses what may not be published, and writes nothing", "[publish]") {
  auto const space = publish_space{};
  struct row {
    std::string_view name_;
    std::string_view branch_;
    std::string      title_;
    std::string      body_;
    std::string_view code_;
  };
  auto const rows = std::vector<row>{
      {"outside the prefix", "other/change", "Title", "Body", "branch_not_prefixed"},
      {"only the prefix", "centurion/", "Title", "Body", "branch_invalid"},
      {"a name git would refuse", "centurion/a..b", "Title", "Body", "branch_invalid"},
      {"an option", "-centurion/x", "Title", "Body", "branch_invalid"},
      {"a branch the repository lacks", "centurion/none", "Title", "Body", "head_missing"},
      {"a title of two lines", "centurion/change", "One\nTwo", "Body", "title_invalid"},
      {"an empty title", "centurion/change", "", "Body", "title_invalid"},
      {"a title that is too long", "centurion/change", std::string(257, 'x'), "Body", "title_invalid"},
      {"a body that is too long", "centurion/change", "Title", std::string(16385, 'x'), "body_too_large"},
      {"a mention in the body", "centurion/change", "Title", "Thanks @octocat for it", "mention_in_text"},
      {"a mention in the title", "centurion/change", "Ping @team", "Body", "mention_in_text"},
      {"a NUL in the body", "centurion/change", "Title", std::string{"a\0b", 3}, "text_invalid"},
      {"a control character", "centurion/change", "Title", "a\x1b[31mred", "text_invalid"},
      {"a right-to-left override", "centurion/change", "Title",
       "safe \xE2\x80\xAE"
       "gnp.exe",
       "text_invalid"},
      {"a body of blank lines the block cannot hold", "centurion/change", "Title", std::string(16384, '\n'), "body_too_large"},
  };
  for (auto const& each : rows) {
    DYNAMIC_SECTION(each.name_) {
      auto const done = space.prepare(each.branch_, each.title_, each.body_);
      REQUIRE_FALSE(done.ok_);
      CHECK(done.code_ == each.code_);
      CHECK_FALSE(done.retryable_);
      CHECK(space.remote_branches() == space.main_only());
      CHECK_FALSE(space.git_log().contains("[push]"));
    }
  }
}

TEST_CASE("prepare refuses a grant that makes the base a publishable branch", "[publish]") {
  auto const space = publish_space{"centurion/base", "centurion/"};
  auto const done  = space.prepare("centurion/base");
  REQUIRE_FALSE(done.ok_);
  CHECK(done.code_ == "invalid_grant");
}

TEST_CASE("prepare refuses a branch with too many commits, too many paths, a path no gate can name and a dropped path",
          "[publish]") {
  auto const space = publish_space{};
  SECTION("more than 64 commits") {
    space.add_commits(65, false);
    auto const done = space.prepare();
    REQUIRE_FALSE(done.ok_);
    CHECK(done.code_ == "too_many_commits");
  }
  SECTION("more than 64 paths") {
    space.add_commits(65, true);
    // One commit past the limit of paths and past the limit of commits: the commits are counted first.
    auto const done = space.prepare();
    REQUIRE_FALSE(done.ok_);
    CHECK((done.code_ == "too_many_commits" || done.code_ == "too_many_paths"));
  }
  SECTION("65 paths in 2 commits") {
    auto const where = space.repository().string();
    space.pretend("git -C '" + where + "' switch -q centurion/change");
    for (auto number = 0; number < 65; ++number) {
      write(space.repository() / std::format("many/f-{}.txt", number), "x\n");
    }
    space.pretend("git -C '" + where + "' add -A && " + publish_space::commit_in(where, "many"));
    space.pretend("git -C '" + where + "' switch -q main");
    auto const done = space.prepare();
    REQUIRE_FALSE(done.ok_);
    CHECK(done.code_ == "too_many_paths");
  }
  SECTION("a path of more than 100 bytes") {
    auto const where = space.repository().string();
    space.pretend("git -C '" + where + "' switch -q centurion/change");
    write(space.repository() / (std::string(101, 'd') + ".txt"), "x\n");
    space.pretend("git -C '" + where + "' add -A && " + publish_space::commit_in(where, "long"));
    space.pretend("git -C '" + where + "' switch -q main");
    auto const done = space.prepare();
    REQUIRE_FALSE(done.ok_);
    CHECK(done.code_ == "path_not_listable");
  }
  SECTION("a path git quotes") {
    auto const where = space.repository().string();
    space.pretend("git -C '" + where + "' switch -q centurion/change");
    write(space.repository() / "odd\"name.txt", "x\n");
    space.pretend("git -C '" + where + "' add -A && " + publish_space::commit_in(where, "odd"));
    space.pretend("git -C '" + where + "' switch -q main");
    auto const done = space.prepare();
    REQUIRE_FALSE(done.ok_);
    CHECK(done.code_ == "path_not_listable");
  }
  SECTION("a path an earlier commit changed that the net change no longer names") {
    auto const where = space.repository().string();
    space.pretend("git -C '" + where + "' switch -q centurion/change");
    write(space.repository() / "scratch.txt", "x\n");
    space.pretend("git -C '" + where + "' add -A && " + publish_space::commit_in(where, "add scratch"));
    space.pretend("git -C '" + where + "' rm -q scratch.txt && " + publish_space::commit_in(where, "remove scratch"));
    space.pretend("git -C '" + where + "' switch -q main");
    auto const done = space.prepare();
    REQUIRE_FALSE(done.ok_);
    CHECK(done.code_ == "path_dropped");
  }
  CHECK(space.remote_branches() == space.main_only());
}

TEST_CASE("a block that holds the longest paths and the longest body fits a gate of 32 KiB", "[publish]") {
  auto const space = publish_space{};
  auto const where = space.repository().string();
  space.pretend("git -C '" + where + "' switch -q centurion/change");
  for (auto number = 0; number < 63; ++number) {
    write(space.repository() / (std::format("p{:02}-", number) + std::string(92, 'q') + ".txt"), "x\n");
  }
  space.pretend("git -C '" + where + "' add -A && " + publish_space::commit_in(where, "many long paths"));
  space.pretend("git -C '" + where + "' switch -q main");
  // A body of 16 KiB in lines of 15 bytes, each quoted with two more.
  auto body = std::string{};
  while (body.size() + 16 <= 16384) {
    body += "abcdefghijklmn\n";
  }
  auto const done = space.prepare("centurion/change", "Add the paths", body);
  INFO(done.code_ << " " << done.message_);
  REQUIRE(done.ok_);
  auto const block = field(done.value_, "block");
  CHECK(block.size() <= store::max_publication_block_bytes);
  auto db = store::open_writer(space.store_file(), identity);
  REQUIRE(db.has_value());
  auto const gate = store::gate{.name_ = "pr", .summary_ = std::string{"Approve?\n"} + block, .answers_ = {"approve", "reject"}};
  CHECK(gate.summary_.size() <= store::max_publishing_gate_summary_bytes);
  CHECK(store::put_gate(*db, root_run, root_run, gate_key, gate, field(done.value_, "publication_id")).has_value());
}

TEST_CASE("a publish without an approval pushes nothing and opens no pull request", "[publish]") {
  auto const space = publish_space{};
  auto const done  = space.prepare();
  REQUIRE(done.ok_);
  auto const id = field(done.value_, "publication_id");

  auto const no_gate = [&](std::string_view code) {
    auto const published = space.publish(id);
    REQUIRE_FALSE(published.ok_);
    CHECK(published.code_ == code);
    CHECK_FALSE(published.retryable_);
    CHECK(space.remote_branches() == space.main_only());
    CHECK(space.pull_requests().root().get_array()->size() == 0);
    CHECK(space.probe().pushes_.load() == 0);
    CHECK(space.probe().creates_.load() == 0);
    CHECK_FALSE(space.git_log().contains("[push]"));
  };

  SECTION("no gate was opened") {
    no_gate("not_approved");
  }
  SECTION("a rejected gate") {
    space.answer_gate(id, "reject", "gate.answer");
    no_gate("not_approved");
  }
  SECTION("an approval recorded under the action that answers other gates") {
    space.answer_gate(id, "approve", "gate.answer");
    no_gate("not_approved");
  }
  SECTION("an approval by a workflow") {
    space.add_workflow_actor();
    space.answer_gate(id, "approve", "publish", true, gate_key, "pipeline");
    no_gate("not_approved");
  }
  SECTION("another run's gate") {
    space.answer_gate(id, "approve", "publish");
    auto const other = space.publish(id, gate_key, "another-run");
    REQUIRE_FALSE(other.ok_);
    CHECK(other.code_ == "not_approved");
    CHECK(space.remote_branches() == space.main_only());
  }
  SECTION("a gate that shows another publication") {
    auto const second = space.prepare("centurion/change", "Another title");
    REQUIRE(second.ok_);
    space.answer_gate(field(second.value_, "publication_id"), "approve", "publish");
    auto const mixed = space.publish(id);
    REQUIRE_FALSE(mixed.ok_);
    CHECK(mixed.code_ == "publication_mismatch");
    CHECK(space.remote_branches() == space.main_only());
  }
  SECTION("a publication nobody prepared") {
    auto const unknown = space.publish(std::string(64, 'c'));
    REQUIRE_FALSE(unknown.ok_);
    CHECK(unknown.code_ == "publication_mismatch");
  }
  SECTION("an input that is not a publication id") {
    auto const bad =
        space.call(R"({"operation":"publish","publication_id":"abc","gate_key":"phase-1.gate-1"})", space.grant_text());
    REQUIRE_FALSE(bad.ok_);
    CHECK(bad.code_ == "invalid_input");
    auto const extra =
        space.call(std::format(R"({{"operation":"publish","publication_id":"{}","gate_key":"phase-1.gate-1","force":true}})", id),
                   space.grant_text());
    REQUIRE_FALSE(extra.ok_);
    CHECK(extra.code_ == "invalid_input");
  }
}

TEST_CASE("an approved publication pushes the approved head and opens a draft pull request", "[publish]") {
  auto const space = publish_space{};
  auto const done  = space.prepare();
  REQUIRE(done.ok_);
  auto const id   = field(done.value_, "publication_id");
  auto const head = field(done.value_, "head");
  space.answer_gate(id, "approve", "publish");

  auto const published = space.publish(id);
  INFO(published.code_ << " " << published.message_);
  REQUIRE(published.ok_);
  CHECK(field(published.value_, "outcome") == "opened");
  CHECK(field(published.value_, "head") == head);
  CHECK(field(published.value_, "branch") == "centurion/change");
  CHECK(field(published.value_, "url") == "https://github.com/acme/widgets/pull/1");
  CHECK(published.value_.root().at_key("pr_number")->get<std::int64_t>() == 1);

  CHECK(space.remote_branches().contains("refs/heads/centurion/change " + head));
  auto const pulls = space.pull_requests();
  REQUIRE(pulls.root().get_array()->size() == 1);
  auto const only = *pulls.root().get_array()->begin();
  CHECK(only.at_key("draft")->get<bool>() == true);
  CHECK(only.at_key("title")->get<std::string>() == "Add the widget");
  CHECK(only.at_key("base")->at_key("ref")->get<std::string>() == "main");

  // The push named the approved commit, added a branch, never forced and ran no hook.
  auto const log = space.git_log();
  CHECK(log.contains("[push]"));
  CHECK(log.contains("[--no-verify]"));
  CHECK(log.contains(std::format("[{}:refs/heads/centurion/change]", head)));
  CHECK_FALSE(log.contains("[--force]"));
  CHECK_FALSE(log.contains("[-f]"));
  CHECK_FALSE(log.contains("[--force-with-lease]"));
  CHECK_FALSE(log.contains("[+"));
  CHECK(space.probe().pushes_.load() == 1);
  CHECK(space.probe().creates_.load() == 1);

  // The result is recorded in the store.
  auto db = store::open_writer(space.store_file(), identity);
  REQUIRE(db.has_value());
  auto recorded = store::get_publication_result(*db, root_run, id);
  REQUIRE(recorded.has_value());
  REQUIRE(recorded->has_value());
  CHECK((*recorded)->pr_number_ == 1);
  CHECK((*recorded)->outcome_ == "opened");

  SECTION("the same publish again returns what was recorded and does nothing") {
    auto const again = space.publish(id);
    REQUIRE(again.ok_);
    CHECK(field(again.value_, "outcome") == "recorded");
    CHECK(field(again.value_, "url") == "https://github.com/acme/widgets/pull/1");
    CHECK(space.probe().pushes_.load() == 1);
    CHECK(space.probe().creates_.load() == 1);
    CHECK(space.pull_requests().root().get_array()->size() == 1);
  }
}

TEST_CASE("the commit that was approved is the one that is pushed, though the branch moved", "[publish]") {
  auto const space = publish_space{};
  auto const done  = space.prepare();
  REQUIRE(done.ok_);
  auto const id   = field(done.value_, "publication_id");
  auto const head = field(done.value_, "head");
  space.answer_gate(id, "approve", "publish");
  auto const where = space.repository().string();
  space.pretend("git -C '" + where + "' switch -q centurion/change && " + publish_space::commit_in(where, "later work") +
                " --allow-empty && git -C '" + where + "' switch -q main");
  auto const moved = space.git("rev-parse centurion/change");
  REQUIRE(moved != head);
  auto const published = space.publish(id);
  INFO(published.code_ << " " << published.message_);
  REQUIRE(published.ok_);
  CHECK(field(published.value_, "head") == head);
  CHECK(space.remote_branches().contains("refs/heads/centurion/change " + head));
  CHECK_FALSE(space.remote_branches().contains(moved));
}

TEST_CASE("a publish that stopped between the push and the pull request resumes from what it finds", "[publish]") {
  auto const space = publish_space{};
  auto const done  = space.prepare();
  REQUIRE(done.ok_);
  auto const id   = field(done.value_, "publication_id");
  auto const head = field(done.value_, "head");
  space.answer_gate(id, "approve", "publish");

  SECTION("the branch is on the remote already: it is not pushed again") {
    space.pretend("git -C '" + space.repository().string() + "' push -q '" + space.remote().string() + "' centurion/change");
    auto const published = space.publish(id);
    REQUIRE(published.ok_);
    CHECK(field(published.value_, "outcome") == "opened");
    CHECK(space.probe().pushes_.load() == 0);
    CHECK(space.probe().creates_.load() == 1);
  }
  SECTION("the pull request was created and the answer lost: the next attempt adopts it") {
    write(space.bin() / "mode", "create_then_crash");
    auto const first = space.publish(id);
    REQUIRE_FALSE(first.ok_);
    CHECK(first.code_ == "gh_failed");
    CHECK(first.retryable_);
    CHECK(space.pull_requests().root().get_array()->size() == 1);
    auto const second = space.publish(id);
    REQUIRE(second.ok_);
    CHECK(field(second.value_, "outcome") == "adopted");
    CHECK(second.value_.root().at_key("pr_number")->get<std::int64_t>() == 1);
    CHECK(space.pull_requests().root().get_array()->size() == 1);
    CHECK(space.probe().pushes_.load() == 1);
    CHECK(space.probe().creates_.load() == 1);
    auto const third = space.publish(id);
    REQUIRE(third.ok_);
    CHECK(field(third.value_, "outcome") == "recorded");
  }
  SECTION("GitHub fails with a server error: the attempt may be retried and nothing is recorded") {
    write(space.bin() / "mode", "server_error");
    auto const failed = space.publish(id);
    REQUIRE_FALSE(failed.ok_);
    CHECK(failed.retryable_);
    auto db = store::open_writer(space.store_file(), identity);
    REQUIRE(db.has_value());
    CHECK_FALSE(store::get_publication_result(*db, root_run, id)->has_value());
    fs::remove(space.bin() / "mode");
    auto const retried = space.publish(id);
    REQUIRE(retried.ok_);
    CHECK(field(retried.value_, "outcome") == "opened");
    CHECK(space.probe().pushes_.load() == 1);
  }
  SECTION("gh is not signed in") {
    write(space.bin() / "mode", "unauthenticated");
    auto const failed = space.publish(id);
    REQUIRE_FALSE(failed.ok_);
    CHECK(failed.code_ == "gh_unauthenticated");
    CHECK_FALSE(failed.retryable_);
  }
  (void)head;
}

TEST_CASE("a branch that is not the approved one, or a pull request that is not ours, is refused and left alone", "[publish]") {
  auto const space = publish_space{};
  auto const done  = space.prepare();
  REQUIRE(done.ok_);
  auto const id   = field(done.value_, "publication_id");
  auto const head = field(done.value_, "head");
  space.answer_gate(id, "approve", "publish");

  SECTION("the remote branch stands at another commit") {
    auto const where = space.repository().string();
    space.pretend("git -C '" + where + "' switch -q -c elsewhere main && " + publish_space::commit_in(where, "elsewhere") +
                  " --allow-empty && git -C '" + where + "' push -q '" + space.remote().string() +
                  "' elsewhere:refs/heads/centurion/change && git -C '" + where + "' switch -q main");
    auto const before    = space.remote_branches();
    auto const published = space.publish(id);
    REQUIRE_FALSE(published.ok_);
    CHECK(published.code_ == "remote_branch_diverged");
    CHECK_FALSE(published.retryable_);
    CHECK(space.remote_branches() == before);
    CHECK(space.probe().pushes_.load() == 0);
    CHECK(space.probe().creates_.load() == 0);
  }
  SECTION("a closed pull request from the branch exists") {
    space.pretend("git -C '" + space.repository().string() + "' push -q '" + space.remote().string() + "' centurion/change");
    write(
        space.bin() / "pulls.json",
        std::format(
            R"([{{"number":9,"node_id":"PR_old","html_url":"https://github.com/acme/widgets/pull/9","state":"closed","draft":true,)"
            R"("title":"old","body":"","merged_at":null,"head":{{"ref":"centurion/change","label":"acme:centurion/change","sha":"{}"}},)"
            R"("base":{{"ref":"main"}}}}])",
            head));
    auto const published = space.publish(id);
    REQUIRE_FALSE(published.ok_);
    CHECK(published.code_ == "pull_request_exists");
    CHECK(space.probe().creates_.load() == 0);
    CHECK(space.pull_requests().root().get_array()->size() == 1);
  }
  SECTION("an open pull request that is not a draft is not adopted") {
    space.pretend("git -C '" + space.repository().string() + "' push -q '" + space.remote().string() + "' centurion/change");
    write(
        space.bin() / "pulls.json",
        std::format(
            R"([{{"number":9,"node_id":"PR_old","html_url":"https://github.com/acme/widgets/pull/9","state":"open","draft":false,)"
            R"("title":"old","body":"","merged_at":null,"head":{{"ref":"centurion/change","label":"acme:centurion/change","sha":"{}"}},)"
            R"("base":{{"ref":"main"}}}}])",
            head));
    auto const published = space.publish(id);
    REQUIRE_FALSE(published.ok_);
    CHECK(published.code_ == "pull_request_exists");
  }
  SECTION("an open draft at the approved commit with another title or body is not adopted") {
    space.pretend("git -C '" + space.repository().string() + "' push -q '" + space.remote().string() + "' centurion/change");
    auto const existing = [&](std::string_view title, std::string_view body) {
      write(space.bin() / "pulls.json",
            std::format(R"([{{"number":9,"node_id":"PR_old","html_url":"https://github.com/acme/widgets/pull/9","state":"open",)"
                        R"("draft":true,"title":"{}","body":"{}","merged_at":null,)"
                        R"("head":{{"ref":"centurion/change","label":"acme:centurion/change","sha":"{}"}},)"
                        R"("base":{{"ref":"main"}}}}])",
                        title, body, head));
    };
    existing("Another title", "Adds the widget.\\n");
    auto const other_title = space.publish(id);
    REQUIRE_FALSE(other_title.ok_);
    CHECK(other_title.code_ == "pull_request_exists");
    existing("Add the widget", "Something else.\\n");
    auto const other_body = space.publish(id);
    REQUIRE_FALSE(other_body.ok_);
    CHECK(other_body.code_ == "pull_request_exists");
    CHECK(space.probe().creates_.load() == 0);
    CHECK(space.pull_requests().root().get_array()->size() == 1);
  }
  SECTION("the approved commit is gone from the repository") {
    // A repository in which the commit was never made: a publication that names a commit the repository does not hold.
    auto db = store::open_writer(space.store_file(), identity);
    REQUIRE(db.has_value());
    auto stored             = store::get_publication(*db, root_run, id);
    auto changed            = (*stored)->content_;
    changed.head_           = std::string(40, 'f');
    changed.publication_id_ = std::string(64, 'd');
    REQUIRE(store::put_publication(*db, root_run, changed).has_value());
    space.answer_gate(changed.publication_id_, "approve", "publish", true, "phase-2.gate-1");
    auto const published = space.publish(changed.publication_id_, "phase-2.gate-1");
    REQUIRE_FALSE(published.ok_);
    CHECK(published.code_ == "head_missing");
    CHECK(space.probe().pushes_.load() == 0);
  }
}

TEST_CASE("git and gh run with a closed environment and no token", "[publish]") {
  auto const space = publish_space{};
  auto       set   = environment{};
  set.set("GH_TOKEN", "ghp_secret_token_value");
  set.set("GITHUB_TOKEN", "ghp_other_secret_value");
  set.set("GH_ENTERPRISE_TOKEN", "enterprise-secret");
  set.set("GIT_CONFIG_GLOBAL", "/nonexistent");
  set.set("GIT_DIR", "/nonexistent");
  set.set("GIT_SSH_COMMAND", "touch /tmp/never");
  set.set("SSH_AUTH_SOCK", "/tmp/agent.sock");
  set.set("MY_PRIVATE_SETTING", "do-not-pass");
  auto const done = space.prepare();
  REQUIRE(done.ok_);
  auto const id = field(done.value_, "publication_id");
  space.answer_gate(id, "approve", "publish");
  REQUIRE(space.publish(id).ok_);

  auto const git_log = space.git_log();
  auto const gh_log  = space.gh_log();
  for (auto const* secret :
       {"ghp_secret_token_value", "ghp_other_secret_value", "enterprise-secret", "do-not-pass", "GIT_SSH_COMMAND", "GIT_DIR",
        "GIT_CONFIG_GLOBAL", "MY_PRIVATE_SETTING", "GH_TOKEN", "GITHUB_TOKEN"}) {
    CHECK_FALSE(git_log.contains(secret));
    CHECK_FALSE(gh_log.contains(secret));
  }
  // What each program got is only what the capability sets.
  auto const first_env = [](std::string const& log, std::string_view marker) {
    auto const at = log.find(marker);
    REQUIRE(at != std::string::npos);
    auto const end = log.find('\n', at);
    return log.substr(at, end - at);
  };
  auto const git_env = first_env(git_log, "env ");
  CHECK(git_env.contains("{HOME="));
  CHECK(git_env.contains("{PATH="));
  CHECK(git_env.contains("{LANG="));
  CHECK(git_env.contains("{TMPDIR="));
  CHECK(git_env.contains("{GIT_TERMINAL_PROMPT=0}"));
  CHECK(git_env.contains("{SSH_AUTH_SOCK=/tmp/agent.sock}"));
  CHECK_FALSE(git_env.contains("GH_"));
  auto const gh_first = gh_log.substr(0, gh_log.find('\n'));
  CHECK(gh_first.contains("GH_PROMPT_DISABLED"));
  CHECK(gh_first.contains("GH_HOST"));
  CHECK(gh_first.contains("GH_NO_UPDATE_NOTIFIER"));
  CHECK(gh_first.contains("NO_COLOR"));
  CHECK_FALSE(gh_first.contains("SSH_AUTH_SOCK"));
  CHECK_FALSE(gh_first.contains("GIT_TERMINAL_PROMPT"));
}

TEST_CASE("the repository's own configuration, hooks and remotes are not read when git runs", "[publish]") {
  auto const space = publish_space{};
  auto const where = space.repository().string();
  // A hook and a configuration in the repository that would run a command or move the push if git read them.
  auto const marker = space.root() / "hook-ran";
  write(space.repository() / ".git/hooks/pre-push", "#!/bin/sh\ntouch '" + marker.string() + "'\nexit 1\n");
  space.pretend("chmod +x '" + where + "/.git/hooks/pre-push'");
  write(space.repository() / "hooks-elsewhere/pre-push", "#!/bin/sh\ntouch '" + marker.string() + "'\nexit 1\n");
  space.pretend("chmod +x '" + where + "/hooks-elsewhere/pre-push'");
  space.pretend("git -C '" + where + "' config core.hooksPath '" + where + "/hooks-elsewhere'");
  space.pretend("git -C '" + where + "' config core.fsmonitor 'touch " + marker.string() + "'");
  space.pretend("git -C '" + where + "' config core.sshCommand 'touch " + marker.string() + "'");
  space.pretend("git -C '" + where + "' config url.git@elsewhere.invalid:.pushInsteadOf git@github.com:");
  space.pretend("git -C '" + where + "' remote add origin git@elsewhere.invalid:acme/other.git");
  auto const done = space.prepare();
  INFO(done.code_ << " " << done.message_);
  REQUIRE(done.ok_);
  auto const id = field(done.value_, "publication_id");
  space.answer_gate(id, "approve", "publish");
  auto const published = space.publish(id);
  INFO(published.code_ << " " << published.message_);
  REQUIRE(published.ok_);
  CHECK_FALSE(fs::exists(marker));
  CHECK(space.remote_branches().contains("refs/heads/centurion/change"));
  CHECK_FALSE(space.git_log().contains("elsewhere.invalid"));
}

TEST_CASE("a configuration that would rewrite the granted address refuses the call", "[publish]") {
  auto const space = publish_space{};
  SECTION("an address rewrite for fetches") {
    write(space.home() / ".gitconfig", "[url \"git@elsewhere.invalid:\"]\n\tinsteadOf = git@github.com:\n");
    auto const done = space.prepare();
    REQUIRE_FALSE(done.ok_);
    CHECK(done.code_ == "url_rewritten");
    CHECK_FALSE(done.retryable_);
  }
  SECTION("an address rewrite for pushes only") {
    write(space.home() / ".gitconfig", "[url \"git@elsewhere.invalid:\"]\n\tpushInsteadOf = git@github.com:\n");
    auto const done = space.prepare();
    REQUIRE_FALSE(done.ok_);
    CHECK(done.code_ == "url_rewritten");
  }
  CHECK(space.remote_branches() == space.main_only());
  CHECK_FALSE(space.git_log().contains("[fetch]"));
}

TEST_CASE("the block quotes the body line by line and lists every path", "[publish]") {
  auto const paths = std::vector<std::string_view>{"a.txt", "dir/b.txt"};
  auto const block = gp::render_block(gp::block_input{.owner_   = "acme",
                                                      .repo_    = "widgets",
                                                      .base_    = "main",
                                                      .branch_  = "centurion/x",
                                                      .head_    = "abc",
                                                      .commits_ = 2,
                                                      .paths_   = paths,
                                                      .title_   = "A title",
                                                      .body_    = "first\n\nthird\n"});
  CHECK(block.contains("Paths (2):\n  a.txt\n  dir/b.txt\n"));
  CHECK(block.ends_with("Body:\n| first\n|\n| third\n"));
  // A body line that looks like the block's own text cannot pass for it: every body line starts with the quote.
  auto const forged = gp::render_block(gp::block_input{.owner_   = "acme",
                                                       .repo_    = "widgets",
                                                       .base_    = "main",
                                                       .branch_  = "centurion/x",
                                                       .head_    = "abc",
                                                       .commits_ = 1,
                                                       .paths_   = {},
                                                       .title_   = "T",
                                                       .body_    = "Paths (0):\nTitle: other"});
  CHECK(forged.contains("| Paths (0):\n| Title: other\n"));
}

TEST_CASE("text that may not be published is named", "[publish]") {
  CHECK_FALSE(gp::text_refusal("plain text\nwith a line\tand a tab").has_value());
  CHECK_FALSE(gp::text_refusal("an email-free @ alone, and 5 @ 6").has_value());
  CHECK_FALSE(gp::text_refusal("caf\xC3\xA9 \xE2\x9C\x93").has_value());
  CHECK(gp::text_refusal("@octocat").value_or("") == "mention_in_text");
  CHECK(gp::text_refusal("thanks @octocat-bot").value_or("") == "mention_in_text");
  CHECK(gp::text_refusal("a@b.example").value_or("") == "mention_in_text");
  CHECK_FALSE(gp::text_refusal("@\xE2\x80\x8Boctocat").has_value());
  CHECK(gp::text_refusal(std::string_view{"a\0b", 3}).value_or("") == "text_invalid");
  CHECK(gp::text_refusal("a\rb").value_or("") == "text_invalid");
  CHECK(gp::text_refusal("a\x7f").value_or("") == "text_invalid");
  CHECK(gp::text_refusal("a\xC2\x85 b").value_or("") == "text_invalid");
  CHECK(gp::text_refusal("a\xE2\x80\xAE"
                         "b")
            .value_or("") == "text_invalid");
  CHECK(gp::text_refusal("a\xE2\x81\xA6"
                         "b")
            .value_or("") == "text_invalid");
  CHECK(gp::text_refusal("a\xFFz").value_or("") == "text_invalid");
}

TEST_CASE("a remote configured for the granted address with another push address refuses the call", "[publish]") {
  auto const space = publish_space{};
  auto const evil  = space.root() / "evil.git";
  space.pretend("git init -q --bare -b main '" + evil.string() + "'");
  SECTION("a remote named by the address, in the global configuration") {
    write(space.home() / ".gitconfig", std::string{"[remote \""} + std::string{remote_url} +
                                           "\"]\n\turl = " + std::string{remote_url} + "\n\tpushurl = " + evil.string() + "\n");
    auto const done = space.prepare();
    REQUIRE_FALSE(done.ok_);
    CHECK(done.code_ == "url_rewritten");
    CHECK_FALSE(done.retryable_);
  }
  SECTION("a remote with any name that holds the address as its push address") {
    write(space.home() / ".gitconfig",
          "[remote \"mirror\"]\n\turl = " + evil.string() + "\n\tpushurl = " + std::string{remote_url} + "\n");
    auto const done = space.prepare();
    REQUIRE_FALSE(done.ok_);
    CHECK(done.code_ == "url_rewritten");
  }
  SECTION("a remote of another name and another address does not matter") {
    write(space.home() / ".gitconfig",
          "[remote \"origin\"]\n\turl = git@github.com:acme/other.git\n\tpushurl = " + evil.string() + "\n");
    auto const done = space.prepare();
    CHECK(done.ok_);
  }
  CHECK(space.remote_branches() == space.main_only());
  CHECK(read(evil / "HEAD").starts_with("ref:"));
  CHECK(space.probe().pushes_.load() == 0);
}

TEST_CASE("a grant whose base branch lies under the branch prefix is refused", "[publish]") {
  auto const space = publish_space{};
  auto const with  = [&](std::string_view from, std::string_view to) {
    auto text = space.grant_text();
    auto at   = text.find(from);
    REQUIRE(at != std::string::npos);
    text.replace(at, from.size(), to);
    return gp::validate_limits(text);
  };
  // The base is the branch every publication targets, and a published branch may never be it.
  CHECK_FALSE(with(R"("base":"main")", R"("base":"centurion/main")").has_value());
  CHECK_FALSE(with(R"("base":"main")", R"("base":"centurion/")").has_value());
  CHECK(with(R"("base":"main")", R"("base":"release/centurion")").has_value());
}

TEST_CASE("an approval whose delivery to the run is still pending publishes", "[publish]") {
  auto const space = publish_space{};
  auto const done  = space.prepare();
  REQUIRE(done.ok_);
  auto const id = field(done.value_, "publication_id");
  // The daemon marks an answer delivered only after the run took it, so a publish may run first or the daemon may stop between.
  space.answer_gate(id, "approve", "publish", false);
  auto const published = space.publish(id);
  INFO(published.code_ << " " << published.message_);
  REQUIRE(published.ok_);
  CHECK(space.remote_branches().contains("refs/heads/centurion/change"));
  CHECK(space.probe().creates_.load() == 1);
}
