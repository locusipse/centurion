// The grant rules of process.exec and clock: every refusal of ADR-0060 section 5 and ADR-0087 sections 2 and 4.
#include <catch2/catch_test_macros.hpp>

#include <sys/stat.h>
#include <unistd.h>

import std;
import centurion.engine.json;
import centurion.engine.store;
import centurion.process.grants;

namespace {

namespace fs     = std::filesystem;
namespace grants = centurion::process::grants;
namespace json   = centurion::engine::json;

/// A directory tree that exists for one test.
class tree {
  fs::path _root;

public:
  tree() {
    auto pattern = (fs::temp_directory_path() / "centurion-process-grants-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
  }
  tree(tree const&)                    = delete;
  auto operator=(tree const&) -> tree& = delete;
  ~tree() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  [[nodiscard]] auto root() const -> fs::path const& {
    return _root;
  }
  /// Writes a file with `mode`, making its directories.
  auto file(fs::path const& relative, ::mode_t mode = 0755) const -> fs::path {
    auto const path = _root / relative;
    fs::create_directories(path.parent_path());
    std::ofstream{path} << "#!/bin/sh\n";
    ::chmod(path.c_str(), mode);
    return path;
  }
  auto directory(fs::path const& relative) const -> fs::path {
    auto const path = _root / relative;
    fs::create_directories(path);
    return path;
  }
  auto link(fs::path const& relative, fs::path const& target) const -> fs::path {
    auto const path = _root / relative;
    fs::create_directories(path.parent_path());
    fs::create_symlink(target, path);
    return path;
  }
};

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

auto list(std::initializer_list<std::string> items) -> std::string {
  auto result = std::string{"["};
  for (auto const& item : items) {
    result += (result.size() > 1 ? "," : "") + quote(item);
  }
  return result + ']';
}

/// A complete grant over `worktree` and `programs`, with `extra` members spliced in.
auto grant(fs::path const& worktree, std::initializer_list<std::string> programs, std::string_view extra = {}) -> std::string {
  return std::format(R"({{"worktree":{},"programs":{},"max_deadline_ms":600000,"max_output_bytes":1048576{}{}}})",
                     quote(worktree.string()), list(programs), extra.empty() ? "" : ",", extra);
}

auto parse(std::string const& text) -> std::expected<grants::exec_limits, std::string> {
  auto const document = json::document::parse(text);
  REQUIRE(document.has_value());
  return grants::parse_exec_limits(document->root());
}

auto refused(std::string const& text, std::string_view reason) -> void {
  auto const result = parse(text);
  INFO(text);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().contains(reason));
}

} // namespace

TEST_CASE("a complete grant is parsed with every path resolved", "[process][grants]") {
  auto const dir = tree{};
  auto const wt  = dir.directory("wt");
  auto const bin = dir.file("bin/make");
  dir.link("wtlink", wt);
  dir.link("bin/gmake", bin);

  auto const result = parse(grant(dir.root() / "wtlink", {(dir.root() / "bin/gmake").string()},
                                  R"("env":{"allow":["CC"],"pass":["PATH","HOME"],"secret":["NPM_TOKEN"]})"));
  // NPM_TOKEN is not in pass: refused. Fix the grant and try again.
  CHECK_FALSE(result.has_value());

  auto const good = parse(grant(dir.root() / "wtlink", {(dir.root() / "bin/gmake").string()},
                                R"("env":{"allow":["CC"],"pass":["PATH","HOME","NPM_TOKEN"],"secret":["NPM_TOKEN"]})"));
  REQUIRE(good.has_value());
  CHECK(good->worktree_ == wt);
  REQUIRE(good->programs_.size() == 1);
  CHECK(good->programs_[0].entry_ == (dir.root() / "bin/gmake").string());
  CHECK(good->programs_[0].real_ == bin);
  CHECK(good->env_.allow_ == std::vector<std::string>{"CC"});
  CHECK(good->env_.pass_ == std::vector<std::string>{"PATH", "HOME", "NPM_TOKEN"});
  CHECK(good->env_.secret_ == std::vector<std::string>{"NPM_TOKEN"});
  CHECK(good->max_deadline_ == std::chrono::milliseconds{600000});
  CHECK(good->max_output_bytes_ == 1048576);

  auto const minimal = parse(grant(wt, {bin.string()}));
  REQUIRE(minimal.has_value());
  CHECK(minimal->env_.pass_.empty());
}

TEST_CASE("a grant must be an object that gives its four required limits and no other key", "[process][grants]") {
  auto const dir = tree{};
  auto const wt  = dir.directory("wt").string();
  auto const bin = dir.file("bin/make").string();
  refused("[]", "must be an object");
  refused("{}", "must give worktree");
  refused(std::format(R"({{"programs":["{}"],"max_deadline_ms":1,"max_output_bytes":1}})", bin), "must give worktree");
  refused(std::format(R"({{"worktree":"{}","max_deadline_ms":1,"max_output_bytes":1}})", wt), "must give worktree");
  refused(std::format(R"({{"worktree":"{}","programs":["{}"],"max_output_bytes":1}})", wt, bin), "must give worktree");
  refused(std::format(R"({{"worktree":"{}","programs":["{}"],"max_deadline_ms":1}})", wt, bin), "must give worktree");
  refused(grant(wt, {bin}, R"("network":true)"), "unknown key 'network'");
  refused(grant(wt, {bin}, R"("env":{"allow":[],"extra":[]})"), "unknown key 'extra'");
  refused(grant(wt, {bin}, R"("env":[])"), "env must be an object");
}

TEST_CASE("the deadline and the output ceiling are bounded integers", "[process][grants]") {
  auto const dir  = tree{};
  auto const wt   = dir.directory("wt").string();
  auto const bin  = dir.file("bin/make").string();
  auto const with = [&](std::string_view deadline, std::string_view output) {
    return std::format(R"({{"worktree":"{}","programs":["{}"],"max_deadline_ms":{},"max_output_bytes":{}}})", wt, bin, deadline,
                       output);
  };
  CHECK(parse(with("1", "1")).has_value());
  CHECK(parse(with("86400000", "4194304")).has_value());
  refused(with("0", "1"), "max_deadline_ms must be an integer from 1 to 86400000");
  refused(with("86400001", "1"), "max_deadline_ms");
  refused(with("-5", "1"), "max_deadline_ms");
  refused(with("1.5", "1"), "max_deadline_ms");
  refused(with(R"("600")", "1"), "max_deadline_ms");
  refused(with("1", "0"), "max_output_bytes must be an integer from 1 to 4194304");
  refused(with("1", "4194305"), "max_output_bytes");
  refused(with("1", "1e3"), "max_output_bytes");
}

TEST_CASE("the worktree is an absolute existing directory that is not a root", "[process][grants]") {
  auto const dir   = tree{};
  auto const bin   = dir.file("bin/make").string();
  auto const plain = dir.file("plain").string();
  refused(grant("relative/wt", {bin}), "absolute path");
  refused(grant("", {bin}), "absolute path");
  refused(grant(dir.root() / "missing", {bin}), "not an existing directory");
  refused(grant(plain, {bin}), "not an existing directory");
  refused(grant("/", {bin}), "filesystem root");
  dir.link("rootlink", "/");
  refused(grant(dir.root() / "rootlink", {bin}), "filesystem root");
  refused(std::format(R"({{"worktree":{{"per_run":true}},"programs":["{}"],"max_deadline_ms":1,"max_output_bytes":1}})", bin),
          "reserved");
  refused(std::format(R"({{"worktree":5,"programs":["{}"],"max_deadline_ms":1,"max_output_bytes":1}})", bin), "absolute path");
}

TEST_CASE("the programs are one to 64 distinct absolute executable files", "[process][grants]") {
  auto const dir  = tree{};
  auto const wt   = dir.directory("wt");
  auto const bin  = dir.file("bin/make").string();
  auto const text = dir.file("bin/readme", 0644).string();
  refused(grant(wt, {}), "1 to 64");
  refused(grant(wt, {"make"}), "not an absolute path");
  refused(grant(wt, {"bin/make"}), "not an absolute path");
  refused(grant(wt, {(dir.root() / "bin/nothing").string()}), "does not exist");
  refused(grant(wt, {text}), "not an executable file");
  refused(grant(wt, {dir.directory("bin/sub").string()}), "not an executable file");
  refused(grant(wt, {bin, bin}), "listed twice");
  refused(std::format(R"({{"worktree":"{}","programs":"{}","max_deadline_ms":1,"max_output_bytes":1}})", wt.string(), bin),
          "list of absolute paths");
  refused(std::format(R"({{"worktree":"{}","programs":[5],"max_deadline_ms":1,"max_output_bytes":1}})", wt.string()),
          "list of absolute paths");

  auto many = std::string{};
  for (auto index = 0; index < 64; ++index) {
    many += (index == 0 ? "" : ",") + quote(dir.file(std::format("many/p{}", index)).string());
  }
  auto const limit = [&](std::string const& programs) {
    return std::format(R"({{"worktree":"{}","programs":[{}],"max_deadline_ms":1,"max_output_bytes":1}})", wt.string(), programs);
  };
  CHECK(parse(limit(many)).has_value());
  refused(limit(many + "," + quote(dir.file("many/p64").string())), "1 to 64");
}

TEST_CASE("a vendor agent is refused by any path component of the entry or of its realpath", "[process][grants]") {
  auto const dir = tree{};
  auto const wt  = dir.directory("wt");
  dir.file("bin/make");

  SECTION("the path as written, whether or not it exists") {
    refused(grant(wt, {"/x/claude"}), "vendor agent");
    refused(grant(wt, {"/x/codex"}), "vendor agent");
    refused(grant(wt, {"/x/Claude"}), "vendor agent");
    refused(grant(wt, {"/x/claude-code"}), "vendor agent");
    refused(grant(wt, {"/x/codex-aarch64-apple-darwin"}), "vendor agent");
    refused(grant(wt, {"/home/me/.local/share/claude/versions/2.1.0"}), "vendor agent");
    refused(grant(wt, {"/x/node_modules/@anthropic-ai/claude-code/cli.js"}), "vendor agent");
    refused(grant(wt, {"/x/node_modules/@openai/codex/bin/run"}), "vendor agent");
  }
  SECTION("a file that exists") {
    refused(grant(wt, {dir.file("claude").string()}), "vendor agent");
    refused(grant(wt, {dir.file("tools/codex").string()}), "vendor agent");
    refused(grant(wt, {dir.file(".local/share/claude/versions/2.1.0").string()}), "vendor agent");
    refused(grant(wt, {dir.file("codex-aarch64-apple-darwin").string()}), "vendor agent");
    refused(grant(wt, {dir.file("@openai/tool").string()}), "vendor agent");
  }
  SECTION("a symlink named claude, or one that points into a vendor tree") {
    dir.link("bin/claude", dir.root() / "bin/make");
    refused(grant(wt, {(dir.root() / "bin/claude").string()}), "vendor agent");
    auto const version = dir.file("home/.local/share/claude/versions/2.1.0");
    dir.link("bin/build", version);
    refused(grant(wt, {(dir.root() / "bin/build").string()}), "resolves to");
    dir.link("bin/helper", dir.file("elsewhere/codex-linux-x64"));
    refused(grant(wt, {(dir.root() / "bin/helper").string()}), "resolves to");
  }
  SECTION("a name that merely contains the word is allowed") {
    CHECK(parse(grant(wt, {dir.file("bin/claudette").string()})).has_value());
    CHECK(parse(grant(wt, {dir.file("bin/make-claude").string()})).has_value());
    CHECK(parse(grant(wt, {dir.file("bin/codexify").string()})).has_value());
  }
}

TEST_CASE("the vendor path rule on its own", "[process][grants]") {
  CHECK(grants::is_vendor_agent_path("/usr/bin/claude"));
  CHECK(grants::is_vendor_agent_path("/opt/CODEX/bin/tool"));
  CHECK(grants::is_vendor_agent_path("/a/@anthropic-ai/b"));
  CHECK(grants::is_vendor_agent_path("/a/claude-3"));
  CHECK_FALSE(grants::is_vendor_agent_path("/usr/bin/make"));
  CHECK_FALSE(grants::is_vendor_agent_path("/a/claude-x/make"));
  CHECK_FALSE(grants::is_vendor_agent_path("/a/claudex"));
}

TEST_CASE("credential names are refused in allow, pass and secret", "[process][grants]") {
  auto const dir = tree{};
  auto const wt  = dir.directory("wt");
  auto const bin = dir.file("bin/make").string();
  for (auto const* name :
       {"ANTHROPIC_API_KEY", "CLAUDE_CODE_OAUTH_TOKEN", "OPENAI_API_KEY", "CODEX_HOME", "anthropic_base_url"}) {
    INFO(name);
    CHECK(grants::is_credential_name(name));
    refused(grant(wt, {bin}, std::format(R"("env":{{"pass":["PATH","{}"]}})", name)), "vendor credential");
    refused(grant(wt, {bin}, std::format(R"("env":{{"allow":["{}"]}})", name)), "vendor credential");
    refused(grant(wt, {bin}, std::format(R"("env":{{"pass":["{0}"],"secret":["{0}"]}})", name)), "vendor credential");
  }
  CHECK_FALSE(grants::is_credential_name("PATH"));
  CHECK_FALSE(grants::is_credential_name("CLAUDE"));
  CHECK_FALSE(grants::is_credential_name("MY_CLAUDE_KEY"));
}

TEST_CASE("allow, pass and secret follow the overlap rules", "[process][grants]") {
  auto const dir = tree{};
  auto const wt  = dir.directory("wt");
  auto const bin = dir.file("bin/make").string();
  auto const env = [&](std::string_view body) { return grant(wt, {bin}, std::format(R"("env":{{{}}})", body)); };
  CHECK(parse(env(R"("allow":["CC"],"pass":["PATH"],"secret":["PATH"])")).has_value());
  refused(env(R"("allow":["CC"],"pass":["CC"])"), "both env.allow and env.pass");
  refused(env(R"("allow":["CC"],"secret":["CC"])"), "not in env.pass");
  refused(env(R"("pass":["PATH"],"secret":["TOKEN"])"), "not in env.pass");
  refused(env(R"("pass":["PATH","PATH"])"), "twice");
  refused(env(R"("allow":["A-B"])"), "not an environment variable name");
  refused(env(R"("pass":["A=B"])"), "not an environment variable name");
  refused(env(R"("pass":[""])"), "not an environment variable name");
  refused(env(R"("pass":[5])"), "not an environment variable name");
  refused(env(R"("pass":"PATH")"), "must be an array");
}

TEST_CASE("argv[0] is an exact entry or a bare name matching exactly one basename, never PATH", "[process][grants]") {
  auto const dir  = tree{};
  auto const wt   = dir.directory("wt");
  auto const make = dir.file("a/make");
  auto const gcc  = dir.file("a/gcc");
  auto const dup  = dir.file("b/make");
  auto const one  = parse(grant(wt, {make.string(), gcc.string()}));
  auto const two  = parse(grant(wt, {make.string(), gcc.string(), dup.string()}));
  REQUIRE(one.has_value());
  REQUIRE(two.has_value());

  CHECK(grants::resolve_program(*one, make.string()).value() == make);
  CHECK(grants::resolve_program(*one, "make").value() == make);
  CHECK(grants::resolve_program(*one, "gcc").value() == gcc);
  CHECK(grants::resolve_program(*two, dup.string()).value() == dup);
  CHECK(grants::resolve_program(*two, "gcc").value() == gcc);

  auto const none = grants::resolve_program(*one, "ninja");
  REQUIRE_FALSE(none.has_value());
  CHECK(none.error().contains("not a granted program"));
  auto const several = grants::resolve_program(*two, "make");
  REQUIRE_FALSE(several.has_value());
  CHECK(several.error().contains("2 granted programs"));
  CHECK_FALSE(grants::resolve_program(*one, "").has_value());
  CHECK_FALSE(grants::resolve_program(*one, "/usr/bin/make").has_value());
  CHECK_FALSE(grants::resolve_program(*one, "a/make").has_value());
  CHECK_FALSE(grants::resolve_program(*one, "./make").has_value());
  CHECK_FALSE(grants::resolve_program(*one, "../a/make").has_value());
  CHECK_FALSE(grants::resolve_program(*one, "mak").has_value());
}

TEST_CASE("the program that runs is the realpath at the time the limits are parsed", "[process][grants]") {
  auto const dir  = tree{};
  auto const wt   = dir.directory("wt");
  auto const old  = dir.file("old/tool");
  auto const now  = dir.file("new/tool");
  auto const via  = dir.link("bin/tool", old);
  auto const text = grant(wt, {via.string()});
  CHECK(parse(text)->programs_[0].real_ == old);
  fs::remove(via);
  fs::create_symlink(now, via);
  CHECK(parse(text)->programs_[0].real_ == now);
  // A link that is retargeted at a vendor agent is refused at the next call.
  fs::remove(via);
  fs::create_symlink(dir.file("v/claude/tool"), via);
  refused(text, "vendor agent");
}

TEST_CASE("clock grants take no limits", "[process][grants]") {
  auto const check = [](std::string_view text) {
    auto const document = json::document::parse(text);
    REQUIRE(document.has_value());
    return grants::validate_clock_limits(document->root());
  };
  CHECK(check("{}").has_value());
  CHECK_FALSE(check(R"({"a":1})").has_value());
  CHECK_FALSE(check("[]").has_value());
  CHECK_FALSE(check("null").has_value());
}

TEST_CASE("the root grant check covers process.exec and clock and ignores other grants", "[process][grants]") {
  using centurion::engine::store::capability_grant;
  auto const dir  = tree{};
  auto const wt   = dir.directory("wt");
  auto const bin  = dir.file("bin/make").string();
  auto const good = capability_grant{.capability_ = "process.exec", .limits_json_ = grant(wt, {bin})};

  CHECK(grants::check_grants({}).has_value());
  CHECK(grants::check_grants(std::array{good, capability_grant{.capability_ = "clock", .limits_json_ = "{}"}}).has_value());
  CHECK(grants::check_grants(std::array{capability_grant{.capability_ = "other", .limits_json_ = "not json"}}).has_value());

  auto const bad_exec = grants::check_grants(
      std::array{good, capability_grant{.capability_ = "process.exec", .limits_json_ = grant(wt, {"/x/claude"})}});
  REQUIRE_FALSE(bad_exec.has_value());
  CHECK(bad_exec.error().starts_with("process.exec: "));
  CHECK(bad_exec.error().contains("vendor agent"));

  auto const bad_clock = grants::check_grants(std::array{capability_grant{.capability_ = "clock", .limits_json_ = R"({"x":1})"}});
  REQUIRE_FALSE(bad_clock.has_value());
  CHECK(bad_clock.error().starts_with("clock: "));

  auto const not_json = grants::check_grants(std::array{capability_grant{.capability_ = "process.exec", .limits_json_ = "{"}});
  REQUIRE_FALSE(not_json.has_value());
  CHECK(not_json.error().contains("not JSON"));
}
