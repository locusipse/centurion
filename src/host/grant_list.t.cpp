// The list of folders and programs a run may be granted, what a start's grants need from it, and the question a start is
// held with.
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

import centurion.config;
import centurion.engine.async;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.host;
import centurion.host.grant_list;
import centurion.process.install;
import centurion.store;
import std;

namespace grants = centurion::host::grant_list;
namespace fs     = std::filesystem;
namespace st     = centurion::engine::store;

namespace {

constexpr auto patient = std::chrono::seconds{20};

// A folder of this test's own with a git work tree, a program and a list file, removed afterwards.
class place {
  fs::path _root;

public:
  place() {
    static auto count = 0;
    auto const  made  = fs::temp_directory_path() / std::format("centurion-grants-{}-{}", ::getpid(), ++count);
    fs::remove_all(made);
    fs::create_directories(made / "work" / ".git");
    fs::create_directories(made / "other" / ".git");
    _root = fs::canonical(made);
    program("tool");
  }
  place(place const&)                    = delete;
  auto operator=(place const&) -> place& = delete;
  ~place() {
    auto ignored = std::error_code{};
    fs::remove_all(_root, ignored);
  }
  [[nodiscard]] auto root() const -> fs::path const& {
    return _root;
  }
  [[nodiscard]] auto work() const -> std::string {
    return (_root / "work").string();
  }
  [[nodiscard]] auto config() const -> fs::path {
    return _root / "config.toml";
  }
  auto program(std::string const& name) const -> std::string {
    auto const path = _root / name;
    std::ofstream{path} << "#!/bin/sh\n";
    fs::permissions(path, fs::perms::owner_all);
    return path.string();
  }
};

auto quoted(std::string_view text) -> std::string {
  auto out = std::string{"\""};
  for (auto const byte : text) {
    if (byte == '"' || byte == '\\') {
      out += '\\';
      out += byte;
    } else if (static_cast<unsigned char>(byte) < 0x20) {
      out += std::format("\\u{:04x}", static_cast<int>(byte));
    } else {
      out += byte;
    }
  }
  return out + "\"";
}

/// A folder that exists and no list of a test names.
auto sources_of_this_test() -> fs::path {
  return fs::path{__FILE__}.parent_path();
}

/// A digest of the right shape for a start a test tells the check of.
std::string const sample_digest(64, 'a');

auto flow(std::string digest = std::string(64, 'a')) -> grants::workflow {
  return {.name_ = "team/flow", .version_ = 3, .digest_ = std::move(digest), .children_ = {}};
}

auto read_grant(std::string_view repository) -> st::capability_grant {
  return {"workspace.read", std::format(R"({{"repository":{}}})", quoted(repository))};
}

auto exec_grant(std::string_view worktree, std::string_view program) -> st::capability_grant {
  return {"process.exec", std::format(R"({{"worktree":{},"programs":[{}],"max_deadline_ms":1000,"max_output_bytes":1024}})",
                                      quoted(worktree), quoted(program))};
}

auto asked(std::vector<st::capability_grant> const& held) -> std::vector<grants::item> {
  auto const found   = grants::asks(held);
  auto const message = found ? std::string{} : found.error();
  INFO(message);
  REQUIRE(found.has_value());
  return *found;
}

auto paths(std::vector<grants::item> const& items) -> std::vector<std::string> {
  auto out = std::vector<std::string>{};
  for (auto const& each : items) {
    out.push_back(each.path_);
  }
  return out;
}

auto text_of(fs::path const& file) -> std::string {
  auto in = std::ifstream{file, std::ios::binary};
  return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

} // namespace

TEST_CASE("what a start needs is the resolved folders and programs, each once", "[grant_list]") {
  auto const at = place{};
  fs::create_directory_symlink(at.root() / "work", at.root() / "link");
  fs::create_symlink(at.root() / "tool", at.root() / "alias");
  auto const found = asked({exec_grant((at.root() / "link").string() + "/", (at.root() / "alias").string()),
                            read_grant(at.work()),
                            {"store.put", R"({"records":["gate"]})"}});
  REQUIRE(found.size() == 2);
  CHECK(found[0].kind_ == grants::kind::folder);
  CHECK(found[0].path_ == at.work());
  CHECK(found[1].kind_ == grants::kind::program);
  CHECK(found[1].path_ == (at.root() / "tool").string());
  CHECK(found[1].asked_ == (at.root() / "alias").string());
}

TEST_CASE("a path that cannot be shown as it is is refused", "[grant_list]") {
  auto const at = place{};
  for (auto const* name : {"a\nb", "a\tb", "a\x1b[2Kb",
                           "a\xe2\x80\xae"
                           "b",
                           "a\xe2\x80\x8b"
                           "b",
                           "end "}) {
    auto const folder = at.root() / name;
    fs::create_directories(folder);
    auto const found = grants::asks(std::vector{exec_grant(folder.string(), (at.root() / "tool").string())});
    INFO(name);
    REQUIRE_FALSE(found.has_value());
    CHECK(found.error().contains("cannot be shown"));
    CHECK_FALSE(found.error().contains('\n'));
    CHECK_FALSE(found.error().contains('\x1b'));
  }
  // A link with a plain name that leads to such a folder is refused for where it leads.
  fs::create_directory_symlink(at.root() / "a\nb", at.root() / "plain");
  CHECK_FALSE(grants::asks(std::vector{exec_grant((at.root() / "plain").string(), (at.root() / "tool").string())}).has_value());
  for (auto const& each : {std::string{}, std::string{"relative"}, at.work() + std::string{"\0x", 2},
                           "/" + std::string(2000, 'a'), (at.root() / "absent").string()}) {
    CHECK_FALSE(grants::asks(std::vector{exec_grant(each, (at.root() / "tool").string())}).has_value());
  }
}

TEST_CASE("a capability this does not know is refused", "[grant_list]") {
  auto const found = grants::asks(std::vector<st::capability_grant>{{"files.write", "{}"}});
  REQUIRE_FALSE(found.has_value());
  CHECK(found.error().contains("files.write"));
}

TEST_CASE("every capability a Centurion process registers is known to the list", "[grant_list]") {
  auto executor = centurion::engine::async::thread_executor{};
  auto registry = centurion::host::make_extensions(executor);
  REQUIRE(registry.has_value());
  auto options = centurion::host::runtime_options(":memory:", *registry);
  REQUIRE(centurion::process::install(**registry, options, {}).has_value());
  REQUIRE(options.capabilities_.size() > 8);
  for (auto const& each : options.capabilities_) {
    auto const name  = each->descriptor().name_;
    auto const found = grants::asks(std::vector<st::capability_grant>{{name, "{}"}});
    INFO(name);
    CHECK((found.has_value() || !found.error().contains("not known")));
  }
}

TEST_CASE("a folder covers what is under it by whole parts, and never a program", "[grant_list]") {
  auto const item = [](grants::kind what, std::string path) {
    return grants::item{.kind_ = what, .path_ = path, .asked_ = path};
  };
  auto const needed =
      std::vector{item(grants::kind::folder, "/a/bc"), item(grants::kind::folder, "/a/b/c"), item(grants::kind::folder, "/a/b"),
                  item(grants::kind::program, "/a/b/tool"), item(grants::kind::program, "/p/tool")};
  auto const mine = [](std::string label, grants::kind what, std::string path) {
    return grants::entry{.label_    = std::move(label),
                         .kind_     = what,
                         .path_     = std::move(path),
                         .workflow_ = "team/flow@3",
                         .digest_   = std::string(64, 'a')};
  };
  auto const listed = std::vector{mine("b", grants::kind::folder, "/a/b"), mine("t", grants::kind::program, "/p/tool")};
  CHECK(paths(grants::missing(needed, listed, flow())) == std::vector<std::string>{"/a/bc", "/a/b/tool"});
}

TEST_CASE("approvals are added once, listed and taken out", "[grant_list]") {
  auto const at = place{};
  std::ofstream{at.config()} << "# mine\n[pools]\nheavy = 1\n";
  auto const needed = asked({exec_grant(at.work(), (at.root() / "tool").string()), read_grant((at.root() / "other").string())});
  REQUIRE(grants::add(at.config(), flow(), needed, patient).has_value());
  auto const once = text_of(at.config());
  CHECK(once.starts_with("# mine\n[pools]\nheavy = 1\n"));
  auto const listed = grants::load(at.config());
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 3);
  CHECK(grants::missing(needed, *listed, flow()).empty());
  REQUIRE(grants::add(at.config(), flow(), needed, patient).has_value());
  CHECK(text_of(at.config()) == once);

  auto const removed = grants::remove(at.config(), "team/flow work", patient);
  REQUIRE(removed.has_value());
  REQUIRE(removed->size() == 1);
  CHECK(removed->front().path_ == at.work());
  CHECK(grants::missing(needed, *grants::load(at.config()), flow()).size() == 1);
  auto const again = grants::remove(at.config(), "team/flow work", patient);
  REQUIRE(again.has_value());
  CHECK(again->empty());
}

TEST_CASE("two folders of one name get two labels, and odd names are plain ones", "[grant_list]") {
  auto const at = place{};
  auto const a  = at.root() / "one" / "my work";
  auto const b  = at.root() / "two" / "my work";
  fs::create_directories(a);
  fs::create_directories(b);
  REQUIRE(grants::add(at.config(), flow(), asked({read_grant(a.string()), read_grant(b.string())}), patient).has_value());
  auto const listed = grants::load(at.config());
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 2);
  CHECK((*listed)[0].label_ == "team/flow my-work");
  CHECK((*listed)[1].label_ == "team/flow my-work-2");
}

TEST_CASE("an entry without an absolute path stops the list", "[grant_list]") {
  auto const at = place{};
  for (auto const* text : {"[grant_folder.\"x\"]\n", "[grant_folder.\"x\"]\npath = \"rel\"\n",
                           "[grant_program.\"x\"]\npath = 3\n", "[grant_folder.\"x\"\n"}) {
    std::ofstream{at.config()} << text;
    auto const listed = grants::load(at.config());
    REQUIRE_FALSE(listed.has_value());
    CHECK(listed.error().contains(at.config().string()));
  }
}

TEST_CASE("an approval adds only what the question named", "[grant_list]") {
  auto const at   = place{};
  auto const held = std::vector{exec_grant(at.work(), (at.root() / "tool").string())};
  auto const text = grants::question(flow(), asked(held), held, at.config());
  CHECK(text.starts_with("team/flow@3 (digest aaaaaaaaaaaa) asks to be allowed, on this machine.\n"));
  CHECK(text.contains("  to work in the folder  " + at.work() + "\n"));
  CHECK(text.contains("  to run the program     " + (at.root() / "tool").string() + "\n"));
  CHECK(text.contains("does not stop a program from reading or changing files elsewhere"));
  auto const adds = grants::approvable(text, held, at.config(), flow());
  REQUIRE(adds.has_value());
  CHECK(adds->size() == 2);

  // The same grants, after a link has come to lead elsewhere.
  fs::create_directory_symlink(at.root() / "work", at.root() / "link");
  auto const through    = std::vector{exec_grant((at.root() / "link").string(), (at.root() / "tool").string())};
  auto const asked_then = grants::question(flow(), asked(through), through, at.config());
  CHECK(asked_then.contains("(the grant names it " + (at.root() / "link").string() + ")"));
  fs::remove(at.root() / "link");
  fs::create_directory_symlink(at.root() / "other", at.root() / "link");
  auto const stale = grants::approvable(asked_then, through, at.config(), flow());
  REQUIRE_FALSE(stale.has_value());
  CHECK(stale.error().contains((at.root() / "other").string()));

  // What the list has come to cover needs no line.
  REQUIRE(grants::add(at.config(), flow(), asked(held), patient).has_value());
  auto const none = grants::approvable(text, held, at.config(), flow());
  REQUIRE(none.has_value());
  CHECK(none->empty());
}

TEST_CASE("the check of a start records one question for all that is missing", "[grant_list]") {
  auto const at     = place{};
  auto const store  = at.root() / "store.db";
  auto const check  = grants::start_check(at.config(), store, "identity");
  auto const digest = std::string(64, 'a');
  auto const held   = std::vector{exec_grant(at.work(), (at.root() / "tool").string())};
  auto const ask    = [&](std::string_view run, std::vector<st::capability_grant> const& what) {
    return check({.run_id_         = run,
                  .principal_      = "local",
                  .bundle_name_    = "flow",
                  .bundle_version_ = 3,
                  .grants_         = what,
                  .content_sha256_ = sample_digest});
  };

  auto const nothing = ask("run-0", {{"store.put", R"({"records":["gate"]})"}});
  REQUIRE(nothing.has_value());
  CHECK_FALSE(nothing->has_value());
  CHECK_FALSE(fs::exists(store));

  auto const first = ask("run-1", held);
  auto const why   = first ? std::string{} : first.error();
  INFO(why);
  REQUIRE(first.has_value());
  REQUIRE(first->has_value());
  CHECK((*first)->prompt_ == grants::gate_prompt);
  CHECK_FALSE((*first)->time_limit_.has_value());
  auto database = centurion::store::open_writer(store, "identity");
  REQUIRE(database.has_value());
  auto const gate = centurion::store::get_gate(*database, "run-1", "run-1", grants::gate_key);
  REQUIRE(gate.has_value());
  REQUIRE(gate->has_value());
  CHECK((*gate)->content_.summary_.starts_with("flow@3 (digest "));
  CHECK((*gate)->content_.answers_ == std::vector<std::string>{"approve", "reject"});

  // Asked again for the same run, after half was listed: still a question, and the text a person saw stays.
  auto const started = grants::workflow_of("flow", 3, digest, {});
  REQUIRE(grants::add(at.config(), started, std::vector{asked(held)[0]}, patient).has_value());
  auto const again = ask("run-1", held);
  REQUIRE(again.has_value());
  CHECK(again->has_value());
  CHECK(centurion::store::get_gate(*database, "run-1", "run-1", grants::gate_key)->value().content_.summary_ ==
        (*gate)->content_.summary_);
  REQUIRE(grants::add(at.config(), started, asked(held), patient).has_value());
  auto const listed = ask("run-1", held);
  REQUIRE(listed.has_value());
  CHECK_FALSE(listed->has_value());
}

TEST_CASE("the home folder, the disk and what holds home are asked about in plain words", "[grant_list]") {
  auto const* set = std::getenv("HOME");
  REQUIRE(set != nullptr);
  fs::create_directories(set);
  auto const home = fs::canonical(set);
  auto const held = [](fs::path const& folder) { return std::vector{read_grant(folder.string())}; };
  auto const said = [&](fs::path const& folder) {
    auto const at = place{};
    return grants::question(flow(), asked(held(folder)), held(folder), at.config());
  };

  auto const in_home = std::string{"This gives everything in your home folder"};
  auto const on_disk = std::string{"This gives everything on the whole disk"};
  CHECK(said(home).contains(in_home));
  CHECK_FALSE(said(home).contains(on_disk));
  CHECK(said(home.parent_path()).contains(in_home));
  // No grant can name `/` itself, so no start asks for it; the words are there for a disk reached by another path.
  CHECK_FALSE(grants::asks(held("/")).has_value());
  auto const root = std::vector{grants::item{.kind_ = grants::kind::folder, .path_ = "/", .asked_ = "/"}};
  CHECK(grants::question(flow(), root, held("/"), place{}.config()).contains(on_disk));
  CHECK_FALSE(said(sources_of_this_test()).contains("This gives everything"));

  // The same folders by the path of the data volume, which no comparison of text would know.
  if (auto const data = fs::path{"/System/Volumes/Data"}; fs::is_directory(data)) {
    CHECK(said(data).contains(on_disk));
    if (auto const also = data / home.relative_path(); fs::exists(also)) {
      CHECK(said(also).contains(in_home));
    }
  }

  // Asked, approved and listed, like any folder.
  auto const at          = place{};
  auto const check       = grants::start_check(at.config(), at.root() / "store.db", "identity");
  auto const above       = held(home.parent_path());
  auto const asked_start = check({.run_id_         = "r",
                                  .principal_      = "local",
                                  .bundle_name_    = "flow",
                                  .bundle_version_ = 1,
                                  .grants_         = above,
                                  .content_sha256_ = sample_digest});
  auto const why         = asked_start ? std::string{} : asked_start.error();
  INFO(why);
  REQUIRE(asked_start.has_value());
  CHECK(asked_start->has_value());
  REQUIRE(grants::add(at.config(), flow(), asked(above), patient).has_value());
  CHECK(grants::missing(asked(held(home)), grants::load(at.config()).value(), flow()).empty());
}

TEST_CASE("the programs an agent grant's prefixes name are programs of the start", "[grant_list]") {
  auto const at    = place{};
  auto const tool  = (at.root() / "tool").string();
  auto const agent = [&](std::string_view commands) {
    return std::vector<st::capability_grant>{
        {"agent.run", std::format(R"({{"repository":{},"vendors":["claude","codex"],"models":{{"claude":["m"],"codex":["n"]}},)"
                                  R"("efforts":{{"claude":["low"],"codex":["low"]}},"tools":["Read"],"max_budget_usd":1,)"
                                  R"("max_deadline_ms":1000{}}})",
                                  quoted(std::string_view{at.work()}), commands)}};
  };
  auto const prefixed = agent(
      std::format(R"(,"commands":{{"claude":{{"prefixes":[[{},"x"],["sh","-c"],["sh"]]}}}})", quoted(std::string_view{tool})));
  auto const found = asked(prefixed);
  auto const shell = fs::canonical("/bin/sh").string();
  REQUIRE(found.size() == 3);
  CHECK(found[0].path_ == at.work());
  CHECK(std::ranges::contains(paths(found), tool));
  CHECK(std::ranges::contains(paths(found), shell));

  auto const text = grants::question(flow(), found, prefixed, at.config());
  CHECK(text.contains("to run the program     " + shell));
  CHECK(text.contains("(the grant names it sh)"));
  CHECK(text.contains("claude, codex"));
  CHECK_FALSE(text.contains("any command"));
  // The whole of each prefix, so that what a program is given is not hidden behind its name.
  CHECK(text.contains("for commands that begin: sh -c"));
  CHECK(text.contains("for commands that begin: " + tool + " x"));
  auto const wrapped = agent(R"(,"commands":{"claude":{"prefixes":[["env","python3","x.py"]]}})");
  CHECK(grants::question(flow(), asked(wrapped), wrapped, at.config()).contains("for commands that begin: env python3 x.py"));
  CHECK(text.contains("The codex agent can run commands in a read-only sandbox with no network."));

  auto const open      = agent(R"(,"commands":{"codex":{"any_in_sandbox":true}})");
  auto const open_text = grants::question(flow(), asked(open), open, at.config());
  CHECK(open_text.contains("claude, codex"));
  CHECK(open_text.contains("any command inside its sandbox"));
  CHECK_FALSE(open_text.contains("This fixes which program runs"));
  CHECK_FALSE(open_text.contains("read-only sandbox"));

  // A folder the agent may only read, written as a link that leads to the disk.
  auto const disk = at.root() / "disk";
  fs::create_directory_symlink("/", disk);
  auto const reading = agent(std::format(R"(,"read_dirs":[{}])", quoted(std::string_view{disk.string()})));
  auto const nothing = grants::asks(reading);
  REQUIRE_FALSE(nothing.has_value());
  CHECK(nothing.error().contains("is the whole disk"));
  CHECK_FALSE(grants::asks(std::vector{read_grant(disk.string())}).has_value());

  // A word that names no program on the path an agent's commands have, and one that is not absolute, stop the start.
  for (auto const* word : {"no-such-program-here", "./tool"}) {
    auto const refused = grants::asks(agent(std::format(R"(,"commands":{{"claude":{{"prefixes":[["{}"]]}}}})", word)));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().contains(word));
  }

  // Listing the folder alone leaves the programs to be asked about.
  REQUIRE(grants::add(at.config(), flow(), std::vector{found[0]}, patient).has_value());
  CHECK(grants::missing(found, grants::load(at.config()).value(), flow()).size() == 2);
}

TEST_CASE("a broken list stops what needs it", "[grant_list]") {
  auto const at    = place{};
  auto const check = grants::start_check(at.config(), at.root() / "store.db", "identity");
  auto const ask   = [&](std::vector<st::capability_grant> const& what) {
    return check({.run_id_         = "r",
                  .principal_      = "local",
                  .bundle_name_    = "flow",
                  .bundle_version_ = 1,
                  .grants_         = what,
                  .content_sha256_ = sample_digest});
  };
  std::ofstream{at.config()} << "[grant_folder.\"x\"\n";
  auto const broken = ask({read_grant(at.work())});
  REQUIRE_FALSE(broken.has_value());
  CHECK(broken.error().contains(at.config().string() + ":1"));
  CHECK(broken.error().contains("until it is corrected"));
}

// Nothing starts a run without the check: a runtime's options are built in two places, the host's, which sets it, and the
// rehearsal's, which runs no model and no program; and nothing clears it.
TEST_CASE("every process of Centurion that starts runs sets the start check", "[grant_list]") {
  auto executor = centurion::engine::async::thread_executor{};
  auto registry = centurion::host::make_extensions(executor);
  REQUIRE(registry.has_value());
  auto const memory = centurion::host::runtime_options(":memory:", *registry).start_check_;
  REQUIRE(static_cast<bool>(memory));
  // A database in memory has no store to put a question in: what is not listed is refused.
  auto const asked = memory({.run_id_         = "run",
                             .principal_      = "local",
                             .bundle_name_    = "b",
                             .bundle_version_ = 1,
                             .grants_         = std::vector{read_grant(sources_of_this_test().string())},
                             .content_sha256_ = sample_digest});
  REQUIRE_FALSE(asked.has_value());
  CHECK(asked.error().contains("could not be recorded"));
  auto const sources = fs::path{__FILE__}.parent_path().parent_path();
  auto       builds  = std::set<std::string>{};
  auto       touches = std::set<std::string>{};
  for (auto const& each : fs::recursive_directory_iterator{sources}) {
    auto const name = each.path().filename().string();
    if (!each.is_regular_file() || name.ends_with(".t.cpp") || (!name.ends_with(".cpp") && !name.ends_with(".cppm"))) {
      continue;
    }
    auto const text = text_of(each.path());
    if (text.contains("runtime_options{") && !text.contains("serve_runtime_options")) {
      builds.insert(name);
    }
    if (text.contains("start_check_")) {
      touches.insert(name);
    }
  }
  CHECK(builds == std::set<std::string>{"host.cpp", "rehearsal.cpp"});
  // `centurion eval` puts the check of what its command allows in place of the list's; `centurion workflow check` only
  // calls it, of runtimes that start no run.
  CHECK(touches == std::set<std::string>{"eval.cpp", "host.cpp", "workflow_check.cpp"});
}

TEST_CASE("an approval holds for one workflow in exactly the form it has", "[grant_list]") {
  auto const at     = place{};
  auto const held   = std::vector{exec_grant(at.work(), (at.root() / "tool").string())};
  auto const needed = asked(held);
  auto       mine   = flow();
  mine.children_    = {{.name_ = "team/step", .version_ = 1, .digest_ = std::string(64, 'b')}};
  REQUIRE(grants::add(at.config(), mine, needed, patient).has_value());
  auto const listed = grants::load(at.config()).value();
  REQUIRE(listed.size() == 2);
  CHECK(listed[0].workflow_ == "team/flow@3");
  CHECK(listed[0].digest_ == mine.digest_);
  CHECK(listed[0].children_ == grants::children_digest(mine.children_));
  CHECK(listed[0].children_.size() == 64);
  CHECK(grants::missing(needed, listed, mine).empty());

  auto other_digest                = mine;
  other_digest.digest_             = std::string(64, 'c');
  auto other_name                  = mine;
  other_name.name_                 = "other/flow";
  auto other_version               = mine;
  other_version.version_           = 4;
  auto other_child                 = mine;
  other_child.children_[0].digest_ = std::string(64, 'd');
  auto more_children               = mine;
  more_children.children_.push_back({.name_ = "team/more", .version_ = 1, .digest_ = std::string(64, 'e')});
  auto no_children = mine;
  no_children.children_.clear();
  for (auto const& each : {other_digest, other_name, other_version, other_child, more_children, no_children}) {
    INFO(each.qualified() << ' ' << each.digest_ << ' ' << each.children_.size());
    CHECK(grants::missing(needed, listed, each).size() == 2);
  }

  // The order the children come in makes no difference.
  auto two    = more_children;
  auto turned = more_children;
  std::ranges::reverse(turned.children_);
  CHECK(grants::children_digest(two.children_) == grants::children_digest(turned.children_));
}

TEST_CASE("an entry that does not say which workflow it is for holds for nothing", "[grant_list]") {
  auto const at     = place{};
  auto const held   = std::vector{read_grant(at.work())};
  auto const needed = asked(held);
  auto const digest = std::string(64, 'a');
  auto const path   = std::format("path = {}\n", quoted(std::string_view{at.work()}));
  auto const owner  = std::string{"workflow = \"team/flow@3\"\n"};
  auto const whole  = std::format("digest = \"{}\"\n", digest);
  auto const read   = [&](std::string const& keys) {
    std::ofstream{at.config()} << "[grant_folder.\"x\"]\n" << path << keys;
    auto listed = grants::load(at.config());
    REQUIRE(listed.has_value());
    REQUIRE(listed->size() == 1);
    return *listed;
  };
  CHECK(grants::missing(needed, read(owner + whole), flow()).empty());
  for (auto const& [keys, why] : std::vector<std::pair<std::string, std::string>>{
           {"", "names no workflow"},
           {whole, "names no workflow"},
           {"workflow = \"team/flow\"\n" + whole, "names no workflow"},
           {owner, "no digest of 64"},
           {owner + std::format("digest = \"{}\"\n", digest.substr(0, 12)), "no digest of 64"},
           {owner + "digest = 3\n", "no digest of 64"},
           {owner + whole + "children = \"x\"\n", "children is not a digest"},
           {owner + whole + "project = \"p\"\n", "does not know: project"}}) {
    auto const listed = read(keys);
    INFO(keys);
    CHECK(listed.front().unusable_.contains(why));
    CHECK(grants::missing(needed, listed, flow()).size() == 1);
  }
}

TEST_CASE("a workflow with a child that is not installed gets no approval", "[grant_list]") {
  auto mine        = flow();
  mine.children_   = {{.name_ = "team/step", .version_ = 2, .digest_ = ""}};
  auto const whole = grants::complete(mine);
  REQUIRE_FALSE(whole.has_value());
  CHECK(whole.error().contains("team/step@2"));
  auto const at = place{};
  CHECK_FALSE(grants::add(at.config(), mine, asked({read_grant(at.work())}), patient).has_value());
  CHECK_FALSE(fs::exists(at.config()));
  CHECK_FALSE(grants::complete(flow("")).has_value());
  CHECK(grants::complete(flow()).has_value());
}

TEST_CASE("the question names the workflow, what it starts and what changed", "[grant_list]") {
  auto const at     = place{};
  auto const held   = std::vector{exec_grant(at.work(), (at.root() / "tool").string())};
  auto const needed = asked(held);
  auto       mine   = flow("0123456789abcdef" + std::string(48, '0'));
  for (auto number = 10; number < 33; ++number) {
    mine.children_.push_back({.name_ = std::format("team/step{}", number), .version_ = 1, .digest_ = std::string(64, 'b')});
  }
  auto const text = grants::question(mine, needed, held, at.config());
  CHECK(text.starts_with("team/flow@3 (digest 0123456789ab) asks"));
  CHECK(text.contains("With those it starts (digest " + grants::children_digest(mine.children_).substr(0, 12) +
                      "): team/step10@1, "));
  CHECK(text.contains("team/step29@1, and 3 more."));
  CHECK_FALSE(text.contains("team/step30"));
  CHECK(text.contains("hold for this workflow exactly as it is now, with those it starts. Changed, it asks again."));
  CHECK_FALSE(text.contains("every workflow"));
  CHECK_FALSE(text.contains("another"));

  REQUIRE(grants::add(at.config(), mine, needed, patient).has_value());
  auto const listed = grants::load(at.config()).value();
  auto       edited = mine;
  edited.digest_    = std::string(64, 'c');
  CHECK(grants::question(edited, needed, held, at.config(), listed).contains("team/flow was approved in another form."));
  auto below                 = mine;
  below.children_[0].digest_ = std::string(64, 'd');
  CHECK(grants::question(below, needed, held, at.config(), listed).contains("a workflow it starts is another one"));
  auto stranger  = mine;
  stranger.name_ = "other/flow";
  CHECK_FALSE(grants::question(stranger, needed, held, at.config(), listed).contains("another"));

  // An approval of a text shown for one form adds nothing for another.
  std::ofstream{at.config()} << "";
  auto const stale = grants::approvable(text, held, at.config(), below);
  REQUIRE(stale.has_value() == false);
  CHECK(stale.error().contains("no longer matches"));
  CHECK(grants::approvable(text, held, at.config(), mine).value().size() == 2);
}

TEST_CASE("two approvals of one path at once make one entry for each workflow", "[grant_list]") {
  auto const at     = place{};
  auto const needed = asked({read_grant(at.work())});
  auto       other  = flow();
  other.name_       = "other/flow";
  {
    auto const write = [&](grants::workflow const& who) { CHECK(grants::add(at.config(), who, needed, patient).has_value()); };
    auto       first = std::jthread{write, flow()};
    auto       again = std::jthread{write, flow()};
    auto       third = std::jthread{write, other};
  }
  auto const listed = grants::load(at.config()).value();
  REQUIRE(listed.size() == 2);
  CHECK(grants::missing(needed, listed, flow()).empty());
  CHECK(grants::missing(needed, listed, other).empty());
}

TEST_CASE("an entry's state says whether the workflows of some folders have it, and one workflow's entries go together",
          "[grant_list]") {
  auto const at     = place{};
  auto const needed = asked({exec_grant(at.work(), (at.root() / "tool").string())});
  auto       next   = flow(std::string(64, 'c'));
  next.version_     = 4;
  auto other        = flow();
  other.name_       = "other/flow";
  for (auto const& who : {flow(), next, other}) {
    REQUIRE(grants::add(at.config(), who, needed, patient).has_value());
  }
  auto const listed = grants::load(at.config()).value();
  REQUIRE(listed.size() == 6);
  auto const mine = *std::ranges::find(listed, "team/flow@3", &grants::entry::workflow_);
  CHECK(grants::state_of(mine, std::vector{flow()}) == grants::state::holds);
  CHECK(grants::state_of(mine, std::vector{next}) == grants::state::other_form);
  CHECK(grants::state_of(mine, std::vector{other}) == grants::state::unlisted);
  auto nothing      = mine;
  nothing.unusable_ = "no";
  CHECK(grants::state_of(nothing, std::vector{flow()}) == grants::state::nothing);

  CHECK(grants::remove_workflow(at.config(), "team/flow@4", patient).value().size() == 2);
  CHECK(grants::remove_workflow(at.config(), "team/flow", patient).value().size() == 2);
  CHECK(grants::remove_workflow(at.config(), "team", patient).value().empty());
  CHECK(grants::load(at.config()).value().size() == 2);
}

TEST_CASE("what a command allows covers what it names and no more, and is never stored", "[grant_list]") {
  auto const at     = place{};
  auto const tool   = (at.root() / "tool").string();
  auto const needed = asked({exec_grant(at.work(), tool)});
  auto const item   = [](grants::kind what, std::string const& path) { return grants::allowed_item(what, path).value(); };

  CHECK(grants::not_allowed(needed, {}).size() == 2);
  CHECK(grants::not_allowed(needed, std::vector{item(grants::kind::folder, at.root().string())}).size() == 1);
  CHECK(
      grants::not_allowed(needed, std::vector{item(grants::kind::folder, at.work()), item(grants::kind::program, tool)}).empty());
  // A folder does not cover a program in it, and a program covers that one file.
  CHECK(grants::not_allowed(needed, std::vector{item(grants::kind::program, at.program("second"))}).size() == 2);

  fs::create_directory_symlink(at.work(), at.root() / "link");
  CHECK(item(grants::kind::folder, (at.root() / "link").string()).path_ == at.work());
  CHECK_FALSE(grants::allowed_item(grants::kind::folder, "/").has_value());
  CHECK_FALSE(grants::allowed_item(grants::kind::folder, tool).has_value());
  CHECK_FALSE(grants::allowed_item(grants::kind::program, at.work()).has_value());
  CHECK_FALSE(grants::allowed_item(grants::kind::program, "").has_value());
  CHECK_FALSE(grants::allowed_item(grants::kind::folder, "no-such-folder").has_value());

  auto const held  = std::vector{exec_grant(at.work(), tool)};
  auto const check = grants::allowance_check(std::vector{item(grants::kind::folder, at.work())});
  auto const ask   = [&](grants::workflow const&) {
    return check({.run_id_         = "r",
                  .principal_      = "local",
                  .bundle_name_    = "flow",
                  .bundle_version_ = 1,
                  .grants_         = held,
                  .content_sha256_ = sample_digest});
  };
  auto const refused = ask(flow());
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().contains(tool));
  CHECK(refused.error().contains("not allowed for this command"));
  auto const whole = grants::allowance_check(needed)({.run_id_         = "r",
                                                      .principal_      = "local",
                                                      .bundle_name_    = "flow",
                                                      .bundle_version_ = 1,
                                                      .grants_         = held,
                                                      .content_sha256_ = sample_digest});
  REQUIRE(whole.has_value());
  CHECK_FALSE(whole->has_value());

  auto const by   = std::vector<std::string>{"the eval a", "the eval b"};
  auto const text = grants::eval_question(needed, held, by);
  CHECK(text.starts_with("centurion eval asks to be allowed, on this machine, for this command only:\n"));
  CHECK(text.contains("needed by the eval b"));
  CHECK(text.contains("stored nowhere"));
  CHECK_FALSE(text.contains("config.toml"));
  CHECK_FALSE(text.contains("grant remove"));
}

TEST_CASE("a start whose child is missing, or that has no digest, is refused when it needs a folder", "[grant_list]") {
  namespace rt       = centurion::engine::runtime;
  auto const at      = place{};
  auto const check   = grants::start_check(at.config(), at.root() / "store.db", "identity");
  auto const needs   = std::vector{read_grant(at.work())};
  auto const nothing = std::vector<st::capability_grant>{{"store.put", R"({"records":["gate"]})"}};
  auto       children =
      std::vector<rt::child_content>{{.name_ = "team/step", .version_ = 2, .installed_ = false, .content_sha256_ = ""}};
  auto const ask = [&](std::vector<st::capability_grant> const& what, std::string_view digest) {
    return check({.run_id_         = "r",
                  .principal_      = "local",
                  .bundle_name_    = "flow",
                  .bundle_version_ = 1,
                  .grants_         = what,
                  .content_sha256_ = digest,
                  .children_       = children});
  };
  auto const absent = ask(needs, sample_digest);
  REQUIRE_FALSE(absent.has_value());
  CHECK(absent.error().contains("team/step@2, which is not installed"));
  CHECK(ask(nothing, sample_digest).has_value()); // It has no approval to protect.

  children[0].installed_ = true;
  auto const old_child   = ask(needs, sample_digest);
  REQUIRE_FALSE(old_child.has_value());
  CHECK(old_child.error().contains("team/step@2 has no content digest, so no approval holds for it"));
  children.clear();
  auto const old = ask(needs, "");
  REQUIRE_FALSE(old.has_value());
  CHECK(old.error().contains("flow@1 has no content digest"));
  CHECK_FALSE(fs::exists(at.config()));
}

TEST_CASE("a digest that is not 64 lowercase hex characters matches nothing and takes no approval", "[grant_list]") {
  auto const at     = place{};
  auto const config = at.config();
  auto const needed = std::vector{grants::allowed_item(grants::kind::folder, at.work()).value()};
  auto const good   = std::string(64, 'a');
  for (auto const& bad : {std::string{}, std::string(64, 'A'), std::string{"zz\x1b[2J"}, std::string(63, 'a')}) {
    auto const itself = grants::workflow{.name_ = "flow", .version_ = 1, .digest_ = bad, .children_ = {}};
    auto const below  = grants::workflow{
        .name_ = "flow", .version_ = 1, .digest_ = good, .children_ = {{.name_ = "step", .version_ = 1, .digest_ = bad}}};
    for (auto const& asking : {itself, below}) {
      // What someone could write by hand to fit that form.
      auto const entries = std::vector{grants::entry{.label_    = "by hand",
                                                     .kind_     = needed[0].kind_,
                                                     .path_     = needed[0].path_,
                                                     .line_     = 1,
                                                     .workflow_ = "flow@1",
                                                     .digest_   = asking.digest_,
                                                     .children_ = grants::children_digest(asking.children_),
                                                     .unusable_ = {}}};
      CHECK(grants::missing(needed, entries, asking).size() == 1);
      CHECK_FALSE(grants::complete(asking).has_value());
      CHECK_FALSE(grants::add(config, asking, needed, std::chrono::seconds{5}).has_value());
    }
  }
  CHECK_FALSE(fs::exists(config));
}

TEST_CASE("the question says which workflow runs with an older copy of Centurion's modules", "[grant_list]") {
  namespace rt        = centurion::engine::runtime;
  auto const at       = place{};
  auto const digest   = std::string(64, 'a');
  auto const children = std::vector<rt::child_content>{
      {.name_ = "step", .version_ = 2, .installed_ = true, .content_sha256_ = digest, .kept_host_modules_ = true}};
  auto const items = std::vector{grants::allowed_item(grants::kind::folder, at.work()).value()};
  auto const needs = std::vector{read_grant(at.work())};
  auto const old   = grants::question(grants::workflow_of("flow", 1, digest, children, true), items, needs, at.config());
  CHECK(old.contains("flow@1 runs with an older copy of Centurion's modules; a new version of it takes the current ones."));
  CHECK(old.contains("step@2 runs with an older copy of Centurion's modules"));
  auto const current = grants::question(grants::workflow_of("flow", 1, digest, {}), items, needs, at.config());
  CHECK_FALSE(current.contains("older copy"));
}

TEST_CASE("an approval a person takes out while a carry waits for the file does not come back", "[grant_list]") {
  auto const at     = place{};
  auto const config = at.config();
  auto const item   = grants::allowed_item(grants::kind::folder, at.work()).value();
  auto const old    = grants::workflow{.name_ = "flow", .version_ = 1, .digest_ = std::string(64, 'a'), .children_ = {}};
  auto const next   = grants::workflow{.name_ = "flow", .version_ = 2, .digest_ = std::string(64, 'b'), .children_ = {}};
  REQUIRE(grants::add(config, old, std::vector{item}, std::chrono::seconds{5}).has_value());
  auto const before = grants::load(config);
  REQUIRE(before.has_value());
  REQUIRE(before->size() == 1);

  // The removal holds the file while the carry is begun; it is taken out before the carry gets the file.
  auto       carrier = std::thread{};
  auto       carried = false;
  auto const removal =
      [&](centurion::config::document const&) -> std::expected<std::vector<centurion::config::change>, std::string> {
    if (!carrier.joinable()) {
      carrier = std::thread{[&] {
        auto const from = std::vector{old};
        auto const to   = std::vector{next};
        carried         = grants::carry(config, from, to, to, std::chrono::seconds{20}).has_value();
      }};
      std::this_thread::sleep_for(std::chrono::milliseconds{500});
    }
    return std::vector<centurion::config::change>{{.kind_  = centurion::config::change_kind::remove_table,
                                                   .table_ = {.bare_ = "grant_folder", .quoted_ = before->front().label_}}};
  };
  REQUIRE(centurion::config::edit(config, removal, {}, std::chrono::seconds{5}).has_value());
  carrier.join();
  CHECK(carried);
  CHECK(grants::load(config).value().empty());
}

TEST_CASE("a script of the folder is asked about by its entry, and listed with its label", "[grant_list][script]") {
  auto const at    = place{};
  auto const entry = std::string{"PRJ-1/web:./scripts/check"};
  auto const held  = std::vector{exec_grant(at.work(), entry)};
  CHECK(paths(asked(held)) == std::vector<std::string>{at.work(), entry});

  auto const text = grants::question(flow(), asked(held), held, at.config());
  CHECK(text.contains("  to run the program     " + entry +
                      "\n      (a script: its path and the label PRJ-1/web are approved, not a file. It is looked up at each\n"
                      "      call in the folder the command runs in, and its content can change with each run.)\n"));
  CHECK(text.contains("Paths are checked when a run starts, a script's at each call."));
  CHECK(text.contains("A script is fixed by its path and label, not by what it holds."));
  CHECK_FALSE(text.contains("this fixes which program runs"));
  CHECK_FALSE(text.contains("This fixes which program runs and where it starts."));
  CHECK_FALSE(text.contains("each build"));
  auto const adds = grants::approvable(text, held, at.config(), flow());
  auto const why  = adds ? std::string{} : adds.error();
  INFO(why);
  REQUIRE(adds.has_value());
  REQUIRE(grants::add(at.config(), flow(), *adds, patient).has_value());
  CHECK(text_of(at.config()).contains("path = \"" + entry + "\""));

  auto const listed = grants::load(at.config());
  REQUIRE(listed.has_value());
  CHECK(grants::missing(asked(held), *listed, flow()).empty());
  // Another project has another file at that path.
  auto const other = std::vector{exec_grant(at.work(), "PRJ-2/web:./scripts/check")};
  CHECK(paths(grants::missing(asked(other), *listed, flow())) == std::vector<std::string>{"PRJ-2/web:./scripts/check"});
}

TEST_CASE("a script entry stands only where a grant of process.exec or the program list names it", "[grant_list][script]") {
  auto const at    = place{};
  auto const entry = std::string{"PRJ-1/web:./scripts/check"};
  auto const given = grants::allowed_item(grants::kind::program, entry);
  REQUIRE(given.has_value());
  CHECK(given->path_ == entry);
  CHECK_FALSE(grants::allowed_item(grants::kind::folder, entry).has_value());
  CHECK_FALSE(grants::asks(std::vector{read_grant(entry)}).has_value());
  CHECK_FALSE(grants::asks(std::vector{exec_grant(at.work(), "PRJ-1/web:./../check")}).has_value());

  auto const digest = std::string(64, 'a');
  std::ofstream{at.config()} << "[grant_folder.\"x\"]\npath = \"" << entry << "\"\nworkflow = \"team/flow@3\"\ndigest = \""
                             << digest << "\"\n";
  CHECK_FALSE(grants::load(at.config()).has_value());
}
