// The process.exec capability against the supervisor's fixture tool and temporary worktrees. No shell, network or vendor
// binary. Timing-dependent cases use deadlines of a few hundred milliseconds and the default 5 s grace only where SIGTERM
// ends the command at once.
#include <catch2/catch_test_macros.hpp>

#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <csignal>
#include <fcntl.h>
#include <unistd.h>

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.store;
import centurion.process.exec;

namespace {

namespace async = centurion::engine::async;
namespace cap   = centurion::engine::capability;
namespace fs    = std::filesystem;
namespace json  = centurion::engine::json;
using namespace std::chrono_literals;

constexpr auto fixture = std::string_view{CENTURION_SUPERVISOR_FIXTURE};

/// A worktree and its surroundings, for one test.
class tree {
  fs::path _root;

public:
  tree() {
    auto pattern = (fs::temp_directory_path() / "centurion-process-exec-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    fs::create_directories(_root / "wt/sub");
    fs::create_directories(_root / "wt2");
  }
  tree(tree const&)                    = delete;
  auto operator=(tree const&) -> tree& = delete;
  ~tree() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  [[nodiscard]] auto root() const -> fs::path {
    return _root;
  }
  [[nodiscard]] auto worktree() const -> fs::path {
    return _root / "wt";
  }
};

constexpr auto default_run = std::string_view{"00000000-0000-4000-8000-000000000000"};
constexpr auto first_run   = std::string_view{"11111111-1111-4111-8111-111111111111"};
constexpr auto second_run  = std::string_view{"22222222-2222-4222-8222-222222222222"};

/// The place a test's root runs have their directories: `<root>/state/<root run id>`, where the worktree of a run would be and
/// beside which its `HOME` is made.
auto state_resolver(fs::path root) -> std::function<std::optional<fs::path>(std::string_view)> {
  return [root = std::move(root)](std::string_view id) -> std::optional<fs::path> {
    if (id.empty()) {
      return std::nullopt;
    }
    return root / "state" / std::string{id};
  };
}

/// One directory for the tests that do not look at where a run's home is, removed when the tests end.
auto shared_state() -> fs::path {
  static auto const dir = tree{};
  return dir.root();
}

/// A `process.exec` whose root runs have their directories under @p root.
auto exec_in(fs::path root, centurion::process::exec::options settings = {}) -> std::shared_ptr<cap::capability> {
  settings.worktree_for_root_run_ = state_resolver(std::move(root));
  return centurion::process::exec::make_capability(std::move(settings));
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

auto list(std::vector<std::string> const& items) -> std::string {
  auto result = std::string{"["};
  for (auto const& item : items) {
    result += (result.size() > 1 ? "," : "") + quote(item);
  }
  return result + ']';
}

/// A grant of the fixture in `worktree`, with `extra` members spliced in. Defaults: 600 s, 1 MiB.
auto grant(fs::path const& worktree, std::string_view extra = {}, std::string_view deadline = "600000",
           std::string_view output = "1048576", std::vector<std::string> programs = {std::string{fixture}}) -> std::string {
  return std::format(R"({{"worktree":{},"programs":{},"max_deadline_ms":{},"max_output_bytes":{}{}{}}})",
                     quote(worktree.string()), list(programs), deadline, output, extra.empty() ? "" : ",", extra);
}

/// The fixture's input, with `extra` members spliced in.
auto input(std::vector<std::string> const& flags, std::string_view extra = {}) -> std::string {
  auto argv = std::vector<std::string>{std::string{fixture}};
  argv.insert(argv.end(), flags.begin(), flags.end());
  return std::format(R"({{"argv":{}{}{}}})", list(argv), extra.empty() ? "" : ",", extra);
}

/// What one call did, and where it ran.
struct observed {
  std::optional<cap::call_outcome> outcome_;
  std::thread::id                  before_;
  std::thread::id                  after_;
};

/// A call from an installed bundle: the capability admits nothing else.
auto installed_context() -> cap::capability_context {
  auto context                = cap::capability_context{};
  context.caller_.origin_     = centurion::engine::store::workflow_origin::file;
  context.granted_by_.origin_ = centurion::engine::store::workflow_origin::file;
  context.root_run_id_        = std::string{default_run};
  context.activity_id_        = "activity-1";
  return context;
}

auto invoke(cap::capability& capability, std::string const& call_input, std::string const& limits, std::stop_token stop = {},
            std::optional<std::chrono::steady_clock::time_point> deadline = {}, std::string root_run = {}) -> observed {
  auto const data         = json::document::parse(call_input);
  auto const grant_limits = json::document::parse(limits);
  INFO(call_input);
  INFO(limits);
  REQUIRE(data.has_value());
  REQUIRE(grant_limits.has_value());
  auto caller  = async::thread_executor{};
  auto scope   = async::task_scope{caller};
  auto seen    = observed{};
  auto consume = [&]() -> async::task<void> {
    auto context          = installed_context();
    context.cancellation_ = stop;
    context.deadline_     = deadline;
    context.root_run_id_  = root_run.empty() ? std::string{default_run} : root_run;
    seen.before_          = std::this_thread::get_id();
    seen.outcome_         = co_await capability.call(std::move(context), data->root(), grant_limits->root());
    seen.after_           = std::this_thread::get_id();
  };
  REQUIRE(scope.spawn(consume()));
  REQUIRE(scope.join().failures_.empty());
  REQUIRE(seen.outcome_.has_value());
  return seen;
}

auto run(std::string const& call_input, std::string const& limits, std::shared_ptr<cap::capability> capability = nullptr)
    -> cap::call_outcome {
  if (!capability) {
    capability = exec_in(shared_state());
  }
  return std::move(*invoke(*capability, call_input, limits).outcome_);
}

auto text(cap::capability_result const& result, std::string_view stream) -> std::string {
  return std::string{result.value_.at_pointer("/" + std::string{stream} + "/text")->get<std::string_view>().value()};
}

auto number(cap::capability_result const& result, std::string_view pointer) -> std::int64_t {
  return result.value_.at_pointer(pointer)->get<std::int64_t>().value();
}

auto flag(cap::capability_result const& result, std::string_view pointer) -> bool {
  return result.value_.at_pointer(pointer)->get<bool>().value();
}

auto is_null(cap::capability_result const& result, std::string_view pointer) -> bool {
  return result.value_.at_pointer(pointer)->type() == json::value_type::null;
}

/// Checks a refusal: its code, and that no refusal may be retried.
auto refused(cap::call_outcome const& outcome, std::string_view code) -> void {
  REQUIRE_FALSE(outcome.has_value());
  CHECK(outcome.error().code_ == code);
  CHECK_FALSE(outcome.error().retryable_);
  CHECK_FALSE(outcome.error().message_.empty());
}

/// Sets an environment variable of this process for one test.
class host_variable {
  std::string _name;

public:
  host_variable(std::string name, std::string_view value) : _name(std::move(name)) {
    ::setenv(_name.c_str(), std::string{value}.c_str(), 1);
  }
  host_variable(host_variable const&)                    = delete;
  auto operator=(host_variable const&) -> host_variable& = delete;
  ~host_variable() {
    ::unsetenv(_name.c_str());
  }
};

auto lines(std::string const& output) -> std::set<std::string> {
  auto result = std::set<std::string>{};
  auto begin  = std::size_t{};
  while (begin < output.size()) {
    auto const end = output.find('\n', begin);
    result.insert(output.substr(begin, end == std::string::npos ? std::string::npos : end - begin));
    begin = end == std::string::npos ? output.size() : end + 1;
  }
  return result;
}

/// The lines of @p output, without `HOME` and `GIT_CONFIG_NOSYSTEM`, which every call has and which are checked on their own.
auto lines_without_run_owned(std::string const& output) -> std::set<std::string> {
  auto result = lines(output);
  CHECK(std::ranges::count_if(result, [](std::string const& line) { return line.starts_with("HOME="); }) == 1);
  CHECK(result.contains("GIT_CONFIG_NOSYSTEM=1"));
  std::erase_if(result,
                [](std::string const& line) { return line.starts_with("HOME=") || line.starts_with("GIT_CONFIG_NOSYSTEM="); });
  return result;
}

} // namespace

TEST_CASE("process.exec describes itself", "[process][exec]") {
  auto const  capability = centurion::process::exec::make_capability();
  auto const& d          = capability->descriptor();
  CHECK(d.name_ == "process.exec");
  CHECK(d.version_ == 1);
  CHECK(d.default_ == cap::call_default::once);
  CHECK(d.implementation_ == "real");
  CHECK_FALSE(d.input_schema_digest_.empty());
  CHECK_FALSE(d.output_schema_digest_.empty());
  CHECK_FALSE(d.limits_schema_digest_.empty());
}

TEST_CASE("a call from a generated workflow is refused before its grant is read", "[process][exec]") {
  auto const dir        = tree{};
  auto const capability = centurion::process::exec::make_capability();
  auto const data       = json::document::parse(input({"--out", "never"}));
  auto const limits     = json::document::parse(grant(dir.worktree()));
  REQUIRE(data.has_value());
  REQUIRE(limits.has_value());
  auto outcome = std::optional<cap::call_outcome>{};
  auto caller  = async::thread_executor{};
  auto scope   = async::task_scope{caller};
  // Code or grants proposed in a script are each refused, as is a context nobody filled.
  auto const origin_of = [](bool code_installed, bool grants_installed) {
    auto context = installed_context();
    context.caller_.origin_ =
        code_installed ? centurion::engine::store::workflow_origin::file : centurion::engine::store::workflow_origin::generated;
    context.granted_by_.origin_ =
        grants_installed ? centurion::engine::store::workflow_origin::file : centurion::engine::store::workflow_origin::generated;
    return context;
  };
  for (auto const& context :
       {origin_of(false, false), origin_of(false, true), origin_of(true, false), cap::capability_context{}}) {
    auto consume = [&]() -> async::task<void> { outcome = co_await capability->call(context, data->root(), limits->root()); };
    REQUIRE(scope.spawn(consume()));
    REQUIRE(scope.join().failures_.empty());
    REQUIRE(outcome.has_value());
    REQUIRE_FALSE(outcome->has_value());
    CHECK(outcome->error().code_ == "exec_admission_refused");
    CHECK(outcome->error().message_ == "only an installed bundle may run granted commands");
    CHECK_FALSE(outcome->error().retryable_);
  }
}

TEST_CASE("a granted command runs and its result is the value and the record", "[process][exec]") {
  auto const dir    = tree{};
  auto const result = run(input({"--out", "hello", "--err", "warn"}), grant(dir.worktree()));
  REQUIRE(result.has_value());
  CHECK(number(*result, "/exit_status") == 0);
  CHECK(is_null(*result, "/signal"));
  CHECK_FALSE(flag(*result, "/timed_out"));
  CHECK(text(*result, "stdout") == "hello");
  CHECK(text(*result, "stderr") == "warn");
  CHECK(number(*result, "/stdout/bytes") == 5);
  CHECK_FALSE(flag(*result, "/stdout/truncated"));
  CHECK_FALSE(flag(*result, "/stdout/lossy"));
  CHECK(json::minify(result->value_.root()).value() == json::minify(result->recorded_.root()).value());
}

TEST_CASE("a nonzero exit is a value, and a signal ends the leader with a null status", "[process][exec]") {
  auto const dir    = tree{};
  auto const exited = run(input({"--err", "fail", "--exit", "3"}), grant(dir.worktree()));
  REQUIRE(exited.has_value());
  CHECK(number(*exited, "/exit_status") == 3);
  CHECK(text(*exited, "stderr") == "fail");
  CHECK_FALSE(flag(*exited, "/timed_out"));

  auto const killed = run(input({"--kill-self", "9"}), grant(dir.worktree()));
  REQUIRE(killed.has_value());
  CHECK(is_null(*killed, "/exit_status"));
  CHECK(number(*killed, "/signal") == 9);
}

TEST_CASE("argv[0] is an exact entry or a unique basename, never PATH", "[process][exec]") {
  auto const dir  = tree{};
  auto const base = fs::path{fixture}.filename().string();
  auto const bare = run(R"({"argv":[")" + base + R"(","--out","x"]})", grant(dir.worktree()));
  REQUIRE(bare.has_value());
  CHECK(text(*bare, "stdout") == "x");

  refused(run(R"({"argv":["nothing"]})", grant(dir.worktree())), "program_not_granted");
  refused(run(R"({"argv":["/bin/echo","x"]})", grant(dir.worktree())), "program_not_granted");
  refused(run(R"({"argv":["./)" + base + R"("]})", grant(dir.worktree())), "program_not_granted");

  // Two entries with the same basename: a bare name is refused, a full path is not.
  auto const copy = dir.root() / "other" / base;
  fs::create_directories(copy.parent_path());
  fs::copy_file(fixture, copy);
  auto const both      = grant(dir.worktree(), {}, "600000", "1048576", {std::string{fixture}, copy.string()});
  auto const ambiguous = run(R"({"argv":[")" + base + R"("]})", both);
  refused(ambiguous, "program_not_granted");
  CHECK(ambiguous.error().message_.contains("2 granted programs"));
  auto const exact = run(R"({"argv":[")" + copy.string() + R"(","--out","copy"]})", both);
  REQUIRE(exact.has_value());
  CHECK(text(*exact, "stdout") == "copy");
}

TEST_CASE("a grant naming a vendor agent or a credential is refused on every call", "[process][exec]") {
  auto const dir    = tree{};
  auto const vendor = dir.root() / "claude";
  std::ofstream{vendor} << "#!/bin/sh\n";
  ::chmod(vendor.c_str(), 0755);
  refused(run(input({}), grant(dir.worktree(), {}, "600000", "1048576", {vendor.string()})), "invalid_grant");
  refused(run(input({}), grant(dir.worktree(), {}, "600000", "1048576", {"/x/codex"})), "invalid_grant");
  refused(run(input({}), grant(dir.worktree(), R"("env":{"pass":["ANTHROPIC_API_KEY"]})")), "invalid_grant");
  refused(run(input({}), grant(dir.worktree(), R"("env":{"allow":["OPENAI_API_KEY"]})")), "invalid_grant");
  refused(run(input({}), grant(dir.worktree(), R"("env":{"allow":["CC"],"pass":["CC"]})")), "invalid_grant");
  refused(run(input({}), grant(dir.root() / "missing")), "invalid_grant");
  refused(run(input({}), "[]"), "invalid_grant");
  refused(run(input({}),
              R"({"worktree":"/","programs":[")" + std::string{fixture} + R"("],"max_deadline_ms":1,"max_output_bytes":1})"),
          "invalid_grant");
  refused(run(input({}), grant(dir.worktree(), R"("sandbox":true)")), "invalid_grant");
}

TEST_CASE("the input is checked against its schema and bounds", "[process][exec]") {
  auto const dir    = tree{};
  auto const limits = grant(dir.worktree(), R"("env":{"allow":["CC"]})");
  auto const bad    = [&](std::string const& body) {
    INFO(body.substr(0, 120));
    refused(run(body, limits), "invalid_input");
  };
  auto const quoted = quote(std::string{fixture});
  bad("[]");
  bad("{}");
  bad(R"({"argv":[]})");
  bad(R"({"argv":"make"})");
  bad(R"({"argv":[5]})");
  bad(R"({"argv":[)" + quoted + R"(],"shell":true})");
  bad(R"({"argv":[)" + quoted + R"(],"cwd":5})");
  bad(R"({"argv":[)" + quoted + R"(],"cwd":""})");
  bad(R"({"argv":[)" + quoted + R"(],"env":[]})");
  bad(R"({"argv":[)" + quoted + R"(],"env":{"CC":5}})");
  bad(R"({"argv":[)" + quoted + R"(],"env":{"A-B":"x"}})");
  bad(R"({"argv":[)" + quoted + R"(],"stdin":5})");
  bad(R"({"argv":[)" + quoted + R"(],"deadline_ms":0})");
  bad(R"({"argv":[)" + quoted + R"(],"deadline_ms":"5"})");
  bad(R"({"argv":[)" + quoted + R"(],"deadline_ms":1.5})");
  bad(R"({"argv":[)" + quoted + R"(,"a\u0000b"]})");
  bad(R"({"argv":[)" + quoted + R"(],"env":{"CC":"a\u0000b"}})");
  bad(R"({"argv":[)" + quoted + R"(],"cwd":"a\u0000b"})");

  SECTION("argv holds at most 256 strings and 256 KiB") {
    auto many = std::string{R"({"argv":[)"} + quoted;
    for (auto index = 0; index < 255; ++index) {
      many += R"(,"x")";
    }
    auto const at_limit = run(many + "]}", limits);
    REQUIRE(at_limit.has_value());
    bad(many + R"(,"x"]})");
    auto const large = std::string(100 * 1024, 'a');
    bad(R"({"argv":[)" + quoted + R"(,")" + large + R"(",")" + large + R"(",")" + large + R"("]})");
  }
  SECTION("stdin holds at most 1 MiB") {
    auto const exact =
        run(input({"--read-stdin"}, R"("stdin":")" + std::string(1024 * 1024, 'a') + R"(")"), grant(dir.worktree()));
    REQUIRE(exact.has_value());
    CHECK(number(*exact, "/stdout/bytes") == 1024 * 1024);
    bad(input({"--read-stdin"}, R"("stdin":")" + std::string(1024 * 1024 + 1, 'a') + R"(")"));
  }
  SECTION("the input's env holds at most 64 KiB") {
    bad(input({}, R"("env":{"CC":")" + std::string(64 * 1024, 'a') + R"("})"));
  }
}

TEST_CASE("stdin reaches the command, and a command that never reads it is not an error", "[process][exec]") {
  auto const dir  = tree{};
  auto const read = run(input({"--read-stdin"}, R"("stdin":"ping")"), grant(dir.worktree()));
  REQUIRE(read.has_value());
  CHECK(text(*read, "stdout") == "ping");

  auto const unread =
      run(input({"--exit-before-stdin"}, R"("stdin":")" + std::string(512 * 1024, 'z') + R"(")"), grant(dir.worktree()));
  REQUIRE(unread.has_value());
  CHECK(number(*unread, "/exit_status") == 0);

  auto const none = run(input({"--read-stdin"}), grant(dir.worktree()));
  REQUIRE(none.has_value());
  CHECK(text(*none, "stdout").empty());
}

TEST_CASE("the command's working directory is inside the worktree", "[process][exec]") {
  auto const dir    = tree{};
  auto const limits = grant(dir.worktree());

  SECTION("the default is the worktree and a subdirectory is allowed") {
    auto const top = run(input({"--print-cwd"}), limits);
    REQUIRE(top.has_value());
    CHECK(text(*top, "stdout") == dir.worktree().string() + "\n");
    auto const sub = run(input({"--print-cwd"}, R"("cwd":"sub")"), limits);
    REQUIRE(sub.has_value());
    CHECK(text(*sub, "stdout") == (dir.worktree() / "sub").string() + "\n");
    auto const dotted = run(input({"--print-cwd"}, R"("cwd":"sub/../sub/.")"), limits);
    REQUIRE(dotted.has_value());
    CHECK(text(*dotted, "stdout") == (dir.worktree() / "sub").string() + "\n");
  }
  SECTION("the worktree may be given by a symlink") {
    fs::create_symlink(dir.worktree(), dir.root() / "alias");
    auto const result = run(input({"--print-cwd"}), grant(dir.root() / "alias"));
    REQUIRE(result.has_value());
    CHECK(text(*result, "stdout") == dir.worktree().string() + "\n");
  }
  SECTION("an absolute path, even one inside the worktree") {
    refused(run(input({}, R"("cwd":"/")"), limits), "cwd_outside_worktree");
    refused(run(input({}, R"("cwd":"/etc")"), limits), "cwd_outside_worktree");
    refused(run(input({}, R"("cwd":)" + quote((dir.worktree() / "sub").string())), limits), "cwd_outside_worktree");
  }
  SECTION("dot-dot") {
    refused(run(input({}, R"("cwd":"..")"), limits), "cwd_outside_worktree");
    refused(run(input({}, R"("cwd":"../wt2")"), limits), "cwd_outside_worktree");
    refused(run(input({}, R"("cwd":"sub/../..")"), limits), "cwd_outside_worktree");
    refused(run(input({}, R"("cwd":"../nothing")"), limits), "cwd_outside_worktree");
  }
  SECTION("a symlink that leaves the worktree, including to a sibling that shares its prefix") {
    fs::create_symlink("..", dir.worktree() / "up");
    fs::create_symlink(dir.root() / "wt2", dir.worktree() / "sibling");
    fs::create_symlink("/", dir.worktree() / "rootlink");
    refused(run(input({}, R"("cwd":"up")"), limits), "cwd_outside_worktree");
    refused(run(input({}, R"("cwd":"sibling")"), limits), "cwd_outside_worktree");
    refused(run(input({}, R"("cwd":"rootlink/etc")"), limits), "cwd_outside_worktree");
    fs::create_symlink("sub", dir.worktree() / "inside");
    auto const inside = run(input({"--print-cwd"}, R"("cwd":"inside")"), limits);
    REQUIRE(inside.has_value());
    CHECK(text(*inside, "stdout") == (dir.worktree() / "sub").string() + "\n");
  }
  SECTION("a path that is missing or not a directory") {
    refused(run(input({}, R"("cwd":"nothing")"), limits), "invalid_input");
    std::ofstream{dir.worktree() / "file"} << "x";
    refused(run(input({}, R"("cwd":"file")"), limits), "invalid_input");
  }
}

TEST_CASE("the environment is exactly what the grant passes and allows", "[process][exec]") {
  auto const dir    = tree{};
  auto const marker = host_variable{"CENTURION_PROCESS_TEST_PASS", "from-host"};
  auto const other  = host_variable{"CENTURION_PROCESS_TEST_OTHER", "not-granted"};

  SECTION("no variable by default but the run's own HOME and GIT_CONFIG_NOSYSTEM") {
    auto const result = run(input({"--print-env"}), grant(dir.worktree()));
    REQUIRE(result.has_value());
    CHECK(lines_without_run_owned(text(*result, "stdout")).empty());
  }
  SECTION("passed names are copied when set, and the input sets the allowed ones") {
    auto const result =
        run(input({"--print-env"}, R"("env":{"CC":"clang"})"),
            grant(dir.worktree(), R"("env":{"allow":["CC"],"pass":["CENTURION_PROCESS_TEST_PASS","CENTURION_UNSET"]})"));
    REQUIRE(result.has_value());
    CHECK(lines_without_run_owned(text(*result, "stdout")) ==
          std::set<std::string>{"CENTURION_PROCESS_TEST_PASS=from-host", "CC=clang"});
  }
  SECTION("the input may not set a name that is not allowed, nor one that is passed") {
    auto const limits = grant(dir.worktree(), R"("env":{"allow":["CC"],"pass":["CENTURION_PROCESS_TEST_PASS"]})");
    refused(run(input({}, R"("env":{"CXX":"clang++"})"), limits), "env_not_granted");
    refused(run(input({}, R"("env":{"CENTURION_PROCESS_TEST_PASS":"other"})"), limits), "env_not_granted");
    refused(run(input({}, R"("env":{"CC":"ok","CENTURION_PROCESS_TEST_OTHER":"x"})"), limits), "env_not_granted");
    refused(run(input({}, R"("env":{"PATH":"/tmp"})"), grant(dir.worktree())), "env_not_granted");
  }
  SECTION("HOME and GIT_CONFIG_NOSYSTEM are the run's own: no grant names them, in any list") {
    for (auto const* name : {"HOME", "GIT_CONFIG_NOSYSTEM"}) {
      refused(run(input({}), grant(dir.worktree(), std::format(R"("env":{{"pass":["{}"]}})", name))), "invalid_grant");
      refused(run(input({}), grant(dir.worktree(), std::format(R"("env":{{"allow":["{}"]}})", name))), "invalid_grant");
      refused(run(input({}), grant(dir.worktree(), std::format(R"("env":{{"pass":["{0}"],"secret":["{0}"]}})", name))),
              "invalid_grant");
      refused(run(input({}), grant(dir.worktree(), std::format(R"("env":{{"secret":["{}"]}})", name))), "invalid_grant");
    }
  }
  SECTION("the input may not set them either") {
    refused(run(input({}, R"("env":{"HOME":"/tmp"})"), grant(dir.worktree())), "env_not_granted");
    refused(run(input({}, R"("env":{"GIT_CONFIG_NOSYSTEM":"0"})"), grant(dir.worktree())), "env_not_granted");
  }
}

TEST_CASE("each root run has its own private HOME, kept between its calls", "[process][exec][home]") {
  auto const dir        = tree{};
  auto const capability = exec_in(dir.root());
  auto const limits     = grant(dir.worktree());
  auto const call       = [&](std::string_view root_run, std::vector<std::string> const& flags) {
    return std::move(*invoke(*capability, input(flags), limits, {}, {}, std::string{root_run}).outcome_);
  };
  auto const home_of = [&](cap::call_outcome const& outcome) {
    REQUIRE(outcome.has_value());
    for (auto const& line : lines(text(*outcome, "stdout"))) {
      if (line.starts_with("HOME=")) {
        return fs::path{line.substr(5)};
      }
    }
    FAIL("the command saw no HOME");
    return fs::path{};
  };
  auto const first_home  = dir.root() / "state" / (std::string{first_run} + ".home");
  auto const second_home = dir.root() / "state" / (std::string{second_run} + ".home");
  REQUIRE_FALSE(fs::exists(first_home));

  SECTION("HOME is the run's directory, empty and mode 0700 at the first call, and never the host's") {
    auto const seen = call(first_run, {"--print-env"});
    CHECK(home_of(seen) == first_home);
    if (auto const* host = std::getenv("HOME")) {
      CHECK(home_of(seen) != fs::path{host});
    }
    CHECK(lines(text(*seen, "stdout")).contains("GIT_CONFIG_NOSYSTEM=1"));
    REQUIRE(fs::is_directory(first_home));
    CHECK(fs::is_empty(first_home));
    struct stat info{};
    REQUIRE(::lstat(first_home.c_str(), &info) == 0);
    CHECK((info.st_mode & 07777) == 0700);
  }
  SECTION("two root runs get two directories, and one run's files are not the other's") {
    REQUIRE(call(first_run, {"--write-home", "note", "from the first run"}).has_value());
    auto const second = call(second_run, {"--print-env", "--read-home", "note"});
    CHECK(home_of(second) == second_home);
    CHECK(home_of(second) != first_home);
    CHECK(fs::is_directory(second_home));
    CHECK_FALSE(fs::exists(second_home / "note"));
    CHECK(fs::exists(first_home / "note"));
  }
  SECTION("a later call of the run sees what an earlier one wrote") {
    REQUIRE(call(first_run, {"--write-home", "note", "kept"}).has_value());
    auto const again = call(first_run, {"--read-home", "note"});
    REQUIRE(again.has_value());
    CHECK(text(*again, "stdout") == "kept");
  }
  SECTION("a home that was left open to others is made private again") {
    fs::create_directories(first_home);
    ::chmod(first_home.c_str(), 0755);
    REQUIRE(call(first_run, {}).has_value());
    struct stat info{};
    REQUIRE(::lstat(first_home.c_str(), &info) == 0);
    CHECK((info.st_mode & 07777) == 0700);
  }
  SECTION("a link in the home's place is refused, and nothing runs") {
    auto const elsewhere = dir.root() / "elsewhere";
    fs::create_directories(elsewhere);
    fs::create_directories(first_home.parent_path());
    fs::create_directory_symlink(elsewhere, first_home);
    refused(call(first_run, {"--write-home", "note", "x"}), "home_unavailable");
    CHECK_FALSE(fs::exists(elsewhere / "note"));
  }
  SECTION("a run whose directory cannot be named has no home, so the command does not run") {
    auto const bare = centurion::process::exec::make_capability();
    refused(std::move(*invoke(*bare, input({"--out", "never"}), limits, {}, {}, std::string{first_run}).outcome_),
            "home_unavailable");
  }
}

TEST_CASE("git run by a command reads no configuration of the host", "[process][exec][home]") {
  auto const git = fs::path{"/usr/bin/git"};
  if (!fs::exists(git)) {
    SKIP("no /usr/bin/git on this machine");
  }
  auto const dir    = tree{};
  auto const result = run(R"({"argv":[)" + quote(git.string()) + R"(,"config","--show-origin","--list"]})",
                          grant(dir.worktree(), {}, "600000", "1048576", {git.string()}));
  REQUIRE(result.has_value());
  INFO(text(*result, "stderr"));
  CHECK(number(*result, "/exit_status") == 0);
  // No system, global or user file: the system file is ignored and the user's are looked for in the run's empty home.
  CHECK(text(*result, "stdout").empty());
}

TEST_CASE("a secret is scrubbed from both streams, in the value and in the record", "[process][exec]") {
  auto const dir    = tree{};
  auto const secret = host_variable{"CENTURION_PROCESS_TEST_TOKEN", "hunter2-hunter2"};
  auto const limits =
      grant(dir.worktree(), R"("env":{"pass":["CENTURION_PROCESS_TEST_TOKEN"],"secret":["CENTURION_PROCESS_TEST_TOKEN"]})");

  auto const result = run(input({"--print-env", "--err", "leak hunter2-hunter2 here"}), limits);
  REQUIRE(result.has_value());
  CHECK(lines_without_run_owned(text(*result, "stdout")) ==
        std::set<std::string>{"CENTURION_PROCESS_TEST_TOKEN=[redacted:CENTURION_PROCESS_TEST_TOKEN]"});
  CHECK(text(*result, "stderr") == "leak [redacted:CENTURION_PROCESS_TEST_TOKEN] here");
  for (auto const* document : {&result->value_, &result->recorded_}) {
    auto const written = json::minify(document->root()).value();
    CHECK_FALSE(written.contains("hunter2"));
    CHECK(written.contains("[redacted:CENTURION_PROCESS_TEST_TOKEN]"));
  }
  CHECK(json::minify(result->value_.root()).value() == json::minify(result->recorded_.root()).value());

  SECTION("a secret that is not set in the host is not passed and nothing is scrubbed") {
    auto const absent =
        run(input({"--print-env"}),
            grant(dir.worktree(), R"("env":{"pass":["CENTURION_PROCESS_TEST_NONE"],"secret":["CENTURION_PROCESS_TEST_NONE"]})"));
    REQUIRE(absent.has_value());
    CHECK(lines_without_run_owned(text(*absent, "stdout")).empty());
  }
}

TEST_CASE("a secret shorter than 8 bytes fails the call", "[process][exec]") {
  auto const dir = tree{};
  auto const limits =
      grant(dir.worktree(), R"("env":{"pass":["CENTURION_PROCESS_TEST_SHORT"],"secret":["CENTURION_PROCESS_TEST_SHORT"]})");
  {
    auto const seven  = host_variable{"CENTURION_PROCESS_TEST_SHORT", "1234567"};
    auto const result = run(input({"--print-env"}), limits);
    refused(result, "invalid_grant");
    CHECK(result.error().message_.contains("shorter than 8"));
  }
  {
    auto const empty = host_variable{"CENTURION_PROCESS_TEST_SHORT", ""};
    refused(run(input({}), limits), "invalid_grant");
  }
  {
    auto const eight = host_variable{"CENTURION_PROCESS_TEST_SHORT", "12345678"};
    CHECK(run(input({}), limits).has_value());
  }
}

TEST_CASE("output is bounded by the grant, and the count includes what was dropped", "[process][exec]") {
  auto const dir    = tree{};
  auto const result = run(input({"--bytes", "100"}), grant(dir.worktree(), {}, "600000", "10"));
  REQUIRE(result.has_value());
  CHECK(text(*result, "stdout") == "aaaaaaaaaa");
  CHECK(flag(*result, "/stdout/truncated"));
  CHECK(number(*result, "/stdout/bytes") == 100);
  CHECK_FALSE(flag(*result, "/stderr/truncated"));

  auto const lossy = run(input({"--invalid-utf8"}), grant(dir.worktree()));
  REQUIRE(lossy.has_value());
  CHECK(flag(*lossy, "/stdout/lossy"));
  CHECK(text(*lossy, "stdout").contains("\xEF\xBF\xBD"));

  auto const big = run(input({"--bytes", "3000000"}), grant(dir.worktree(), {}, "600000", "4194304"));
  REQUIRE(big.has_value());
  CHECK(number(*big, "/stdout/bytes") == 3000000);
  CHECK_FALSE(flag(*big, "/stdout/truncated"));
}

TEST_CASE("the deadline is the shortest of the input's, the grant's and the attempt's", "[process][exec]") {
  auto const dir = tree{};

  SECTION("the input's") {
    auto const result = run(input({"--sleep", "20000"}, R"("deadline_ms":200)"), grant(dir.worktree()));
    REQUIRE(result.has_value());
    CHECK(flag(*result, "/timed_out"));
    CHECK(number(*result, "/signal") == 15);
  }
  SECTION("the grant's ceiling when the input gives none") {
    auto const result = run(input({"--sleep", "20000"}), grant(dir.worktree(), {}, "200"));
    REQUIRE(result.has_value());
    CHECK(flag(*result, "/timed_out"));
  }
  SECTION("the attempt's own deadline") {
    auto const capability = exec_in(dir.root());
    auto const seen =
        invoke(*capability, input({"--sleep", "20000"}), grant(dir.worktree()), {}, std::chrono::steady_clock::now() + 300ms);
    REQUIRE(seen.outcome_->has_value());
    CHECK(flag(**seen.outcome_, "/timed_out"));
  }
  SECTION("an attempt deadline that has passed fails the call") {
    auto const capability = exec_in(dir.root());
    auto const seen       = invoke(*capability, input({}), grant(dir.worktree()), {}, std::chrono::steady_clock::now() - 1s);
    refused(*seen.outcome_, "deadline_over_ceiling");
  }
  SECTION("a deadline over the ceiling is refused") {
    refused(run(input({}, R"("deadline_ms":601)"), grant(dir.worktree(), {}, "600")), "deadline_over_ceiling");
    CHECK(run(input({}, R"("deadline_ms":600)"), grant(dir.worktree(), {}, "600")).has_value());
  }
  SECTION("a command that ignores SIGTERM ends by SIGKILL after the grace") {
    auto const capability = exec_in(dir.root(), {.grace_ = 200ms});
    auto const result =
        run(input({"--ignore-term", "--sleep", "20000"}, R"("deadline_ms":200)"), grant(dir.worktree()), capability);
    REQUIRE(result.has_value());
    CHECK(flag(*result, "/timed_out"));
    CHECK(number(*result, "/signal") == 9);
  }
}

TEST_CASE("a command that cannot be started is spawn_failed", "[process][exec]") {
  auto const dir    = tree{};
  auto const broken = dir.root() / "broken";
  std::ofstream{broken} << "";
  ::chmod(broken.c_str(), 0755);
  auto const result =
      run(R"({"argv":[)" + quote(broken.string()) + "]}", grant(dir.worktree(), {}, "600000", "1048576", {broken.string()}));
  refused(result, "spawn_failed");
}

TEST_CASE("a cancelled call fails with cancelled, which is not retryable", "[process][exec]") {
  auto const dir        = tree{};
  auto const capability = exec_in(dir.root());

  SECTION("before it starts") {
    auto source = std::stop_source{};
    source.request_stop();
    auto const seen = invoke(*capability, input({"--out", "no"}), grant(dir.worktree()), source.get_token());
    refused(*seen.outcome_, "cancelled");
  }
  SECTION("while the command runs") {
    auto       source    = std::stop_source{};
    auto       canceller = std::jthread{[&] {
      std::this_thread::sleep_for(300ms);
      source.request_stop();
    }};
    auto const started   = std::chrono::steady_clock::now();
    auto const seen      = invoke(*capability, input({"--sleep", "20000"}), grant(dir.worktree()), source.get_token());
    refused(*seen.outcome_, "cancelled");
    CHECK(std::chrono::steady_clock::now() - started < 10s);
  }
}

TEST_CASE("the call resumes on the caller's executor, and the supervisor runs off it", "[process][exec]") {
  auto const dir        = tree{};
  auto const capability = exec_in(dir.root());
  auto const seen       = invoke(*capability, input({"--sleep", "100"}), grant(dir.worktree()));
  REQUIRE(seen.outcome_->has_value());
  CHECK(seen.before_ == seen.after_);
  CHECK(seen.before_ != std::this_thread::get_id());

  // A slow command does not hold the caller: a second task on the same executor makes progress while it runs.
  auto const data   = json::document::parse(input({"--sleep", "500"}));
  auto const limits = json::document::parse(grant(dir.worktree()));
  REQUIRE(data.has_value());
  REQUIRE(limits.has_value());
  auto caller  = async::thread_executor{};
  auto scope   = async::task_scope{caller};
  auto ticks   = std::atomic<int>{};
  auto running = std::atomic<bool>{true};
  auto slow    = [&]() -> async::task<void> {
    auto const result = co_await capability->call(installed_context(), data->root(), limits->root());
    CHECK(result.has_value());
    running = false;
  };
  auto tick = [&]() -> async::task<void> {
    while (running) {
      ++ticks;
      co_await async::sleep_for(20ms);
    }
  };
  REQUIRE(scope.spawn(slow()));
  REQUIRE(scope.spawn(tick()));
  REQUIRE(scope.join().failures_.empty());
  CHECK(ticks.load() >= 5);
}

// ---------------------------------------------------------------------------------------------------------------------
// The root run's own worktree, `worktree: {"root_run": true, "repository": ...}`.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

/// A repository and the linked work trees of it that tests lay out the way `git worktree add` does, without git.
class linked_repository {
  fs::path _repository;

public:
  explicit linked_repository(fs::path const& repository) : _repository(repository) {
    fs::create_directories(_repository / ".git/worktrees");
  }
  [[nodiscard]] auto repository() const -> fs::path const& {
    return _repository;
  }
  /// Makes the work tree @p top with its admin directory @p name: the `.git` file, `commondir` and the back pointer.
  auto add(fs::path const& top, std::string const& name) const -> void {
    auto const admin = _repository / ".git/worktrees" / name;
    fs::create_directories(admin);
    fs::create_directories(top);
    std::ofstream{top / ".git"} << "gitdir: " << admin.string() << '\n';
    std::ofstream{admin / "commondir"} << "../..\n";
    std::ofstream{admin / "gitdir"} << (top / ".git").string() << '\n';
  }
};

/// A grant of the fixture in the root run's own worktree of @p repository.
auto root_run_grant(fs::path const& repository) -> std::string {
  return std::format(
      R"({{"worktree":{{"root_run":true,"repository":{}}},"programs":{},"max_deadline_ms":600000,"max_output_bytes":1048576}})",
      quote(repository.string()), list({std::string{fixture}}));
}

/// A capability whose resolver is a table from root run to path, and the ids it was asked for.
struct resolving {
  std::map<std::string, fs::path, std::less<>> paths_;
  std::vector<std::string>                     asked_;
  std::shared_ptr<cap::capability>             capability_ = centurion::process::exec::make_capability(
      {.worktree_for_root_run_ = [this](std::string_view id) -> std::optional<fs::path> {
        asked_.emplace_back(id);
        auto const found = paths_.find(id);
        return found == paths_.end() ? std::nullopt : std::optional{found->second};
      }});
  resolving()                                    = default;
  resolving(resolving const&)                    = delete;
  auto operator=(resolving const&) -> resolving& = delete;

  auto call(std::string_view root_run, std::string const& limits, std::vector<std::string> const& flags = {"--print-cwd"}) const
      -> cap::call_outcome {
    return std::move(*invoke(*capability_, input(flags), limits, {}, {}, std::string{root_run}).outcome_);
  }
};

} // namespace

TEST_CASE("a root-run worktree is resolved for each call by the calling root run", "[process][exec][worktree]") {
  auto const dir  = tree{};
  auto const repo = linked_repository{dir.root() / "repo"};
  auto       host = resolving{};
  auto const wt1  = dir.root() / "state/one";
  auto const wt2  = dir.root() / "state/two";
  repo.add(wt1, "one");
  repo.add(wt2, "two");
  host.paths_[std::string{first_run}]  = wt1;
  host.paths_[std::string{second_run}] = wt2;
  auto const limits                    = root_run_grant(repo.repository());

  // One grant, two root runs: each command runs in the worktree of the run that asked, and in a subdirectory of it.
  fs::create_directories(wt2 / "sub");
  auto const one = host.call(first_run, limits);
  REQUIRE(one.has_value());
  CHECK(text(*one, "stdout") == wt1.string() + "\n");
  auto const two = host.call(second_run, limits);
  REQUIRE(two.has_value());
  CHECK(text(*two, "stdout") == wt2.string() + "\n");
  auto const sub = std::move(
      *invoke(*host.capability_, input({"--print-cwd"}, R"("cwd":"sub")"), limits, {}, {}, std::string{second_run}).outcome_);
  REQUIRE(sub.has_value());
  CHECK(text(*sub, "stdout") == (wt2 / "sub").string() + "\n");
  CHECK(host.asked_ == std::vector<std::string>{std::string{first_run}, std::string{second_run}, std::string{second_run}});

  // The cwd rules still hold inside it.
  refused(
      std::move(
          *invoke(*host.capability_, input({"--print-cwd"}, R"("cwd":"..")"), limits, {}, {}, std::string{first_run}).outcome_),
      "cwd_outside_worktree");
}

TEST_CASE("a root-run worktree that does not exist yet is worktree_missing, and then is found once made",
          "[process][exec][worktree]") {
  auto const dir    = tree{};
  auto const repo   = linked_repository{dir.root() / "repo"};
  auto       host   = resolving{};
  auto const limits = root_run_grant(repo.repository());
  auto const wt     = dir.root() / "state/one";

  // No resolver entry (a runtime that cannot name one), then a name for a directory the first agent call has not made.
  refused(host.call(first_run, limits), "worktree_missing");
  host.paths_[std::string{first_run}] = wt;
  refused(host.call(first_run, limits), "worktree_missing");
  repo.add(wt, "one");
  auto const found = host.call(first_run, limits);
  REQUIRE(found.has_value());
  CHECK(text(*found, "stdout") == wt.string() + "\n");

  // A capability built without a resolver never finds one.
  auto const bare = centurion::process::exec::make_capability();
  refused(std::move(*invoke(*bare, input({"--print-cwd"}), limits, {}, {}, std::string{first_run}).outcome_), "worktree_missing");
}

TEST_CASE("a root-run worktree that is not a work tree of the repository is worktree_mismatch", "[process][exec][worktree]") {
  auto const dir    = tree{};
  auto const repo   = linked_repository{dir.root() / "repo"};
  auto const other  = linked_repository{dir.root() / "other"};
  auto       host   = resolving{};
  auto const limits = root_run_grant(repo.repository());
  auto const wt     = dir.root() / "state/one";
  repo.add(wt, "one");
  host.paths_[std::string{first_run}] = wt;
  REQUIRE(host.call(first_run, limits).has_value());

  SECTION("a symlink to a filesystem root") {
    fs::remove_all(wt);
    fs::create_symlink("/", wt);
    refused(host.call(first_run, limits), "worktree_mismatch");
  }
  SECTION("a symlink to another real directory, even a work tree of the repository") {
    auto const real = dir.root() / "state/real";
    repo.add(real, "real");
    fs::remove_all(wt);
    fs::create_symlink(real, wt);
    refused(host.call(first_run, limits), "worktree_mismatch");
  }
  SECTION("a .git file rewritten to another repository's gitdir") {
    other.add(dir.root() / "state/elsewhere", "one");
    std::ofstream{wt / ".git", std::ios::trunc} << "gitdir: " << (other.repository() / ".git/worktrees/one").string() << '\n';
    refused(host.call(first_run, limits), "worktree_mismatch");
  }
  SECTION("a .git file rewritten to the admin directory of another work tree of the same repository") {
    repo.add(dir.root() / "state/two", "two");
    std::ofstream{wt / ".git", std::ios::trunc} << "gitdir: " << (repo.repository() / ".git/worktrees/two").string() << '\n';
    refused(host.call(first_run, limits), "worktree_mismatch");
  }
  SECTION("a .git file whose admin directory points elsewhere in its commondir") {
    std::ofstream{repo.repository() / ".git/worktrees/one/commondir", std::ios::trunc} << other.repository().string() + "/.git\n";
    refused(host.call(first_run, limits), "worktree_mismatch");
  }
  SECTION("a .git file that is not a gitdir pointer, and a .git directory of its own") {
    std::ofstream{wt / ".git", std::ios::trunc} << "not a pointer\n";
    refused(host.call(first_run, limits), "worktree_mismatch");
    fs::remove(wt / ".git");
    fs::create_directories(wt / ".git");
    refused(host.call(first_run, limits), "worktree_mismatch");
  }
  SECTION("a directory that was never a work tree") {
    host.paths_[std::string{second_run}] = dir.root() / "wt";
    refused(host.call(second_run, limits), "worktree_mismatch");
  }
}

TEST_CASE("a root-run grant gives each run its own HOME beside its worktree", "[process][exec][worktree][home]") {
  auto const dir  = tree{};
  auto const repo = linked_repository{dir.root() / "repo"};
  auto       host = resolving{};
  auto const wt1  = dir.root() / "state/one";
  auto const wt2  = dir.root() / "state/two";
  repo.add(wt1, "one");
  repo.add(wt2, "two");
  host.paths_[std::string{first_run}]  = wt1;
  host.paths_[std::string{second_run}] = wt2;
  auto const limits                    = root_run_grant(repo.repository());
  auto const home_line                 = [](cap::call_outcome const& outcome) {
    REQUIRE(outcome.has_value());
    auto const seen = lines(text(*outcome, "stdout"));
    auto const home = std::ranges::find_if(seen, [](std::string const& line) { return line.starts_with("HOME="); });
    REQUIRE(home != seen.end());
    CHECK(seen.contains("GIT_CONFIG_NOSYSTEM=1"));
    return *home;
  };

  auto const one = host.call(first_run, limits, {"--print-env", "--write-home", "note", "one"});
  CHECK(home_line(one) == "HOME=" + wt1.string() + ".home");
  auto const two = host.call(second_run, limits, {"--print-env", "--read-home", "note"});
  CHECK(home_line(two) == "HOME=" + wt2.string() + ".home");
  CHECK_FALSE(fs::exists(wt2.string() + ".home/note"));
  auto const again = host.call(first_run, limits, {"--read-home", "note"});
  REQUIRE(again.has_value());
  CHECK(text(*again, "stdout") == "one");
  struct stat info{};
  REQUIRE(::lstat((wt1.string() + ".home").c_str(), &info) == 0);
  CHECK((info.st_mode & 07777) == 0700);

  // A run whose worktree is not made yet has no home made either.
  auto const third                                    = dir.root() / "state/three";
  host.paths_["33333333-3333-4333-8333-333333333333"] = third;
  refused(host.call("33333333-3333-4333-8333-333333333333", limits), "worktree_missing");
  CHECK_FALSE(fs::exists(third.string() + ".home"));
}

namespace {

/// Writes an executable script of `/bin/sh` at @p file.
auto script(fs::path const& file, std::string_view body) -> void {
  fs::create_directories(file.parent_path());
  std::ofstream{file, std::ios::trunc} << "#!/bin/sh\n" << body << "\n";
  fs::permissions(file, fs::perms::owner_all);
}

constexpr auto checking = std::string_view{"PRJ-1/web:./scripts/check"};

/// A grant of one script entry in `worktree`.
auto script_grant(fs::path const& worktree, std::string entry = std::string{checking}) -> std::string {
  return grant(worktree, {}, "600000", "1048576", {std::move(entry)});
}

/// A call whose `argv[0]` is @p entry, with `extra` members spliced in.
auto script_input(std::string_view entry = checking, std::string_view extra = {}) -> std::string {
  return std::format(R"({{"argv":[{}]{}{}}})", quote(entry), extra.empty() ? "" : ",", extra);
}

/// Whether someone else could take the folder for themselves now: what a caller asks before it removes it.
auto folder_is_free(fs::path const& folder) -> bool {
  auto const descriptor = ::open(folder.c_str(), O_RDONLY | O_CLOEXEC);
  REQUIRE(descriptor >= 0);
  auto const taken = ::flock(descriptor, LOCK_EX | LOCK_NB) == 0;
  ::close(descriptor);
  return taken;
}

/// The number the file holds, waiting for a command to write it.
auto awaited_pid(fs::path const& file) -> pid_t {
  auto const until = std::chrono::steady_clock::now() + 30s;
  while (std::chrono::steady_clock::now() < until) {
    auto pid = long{};
    if (auto in = std::ifstream{file}; in >> pid) {
      return static_cast<pid_t>(pid);
    }
    std::this_thread::sleep_for(10ms);
  }
  return 0;
}

auto comes_free(fs::path const& folder) -> bool {
  auto const until = std::chrono::steady_clock::now() + 10s;
  while (std::chrono::steady_clock::now() < until) {
    if (folder_is_free(folder)) {
      return true;
    }
    std::this_thread::sleep_for(10ms);
  }
  return false;
}

} // namespace

TEST_CASE("a script of the folder is run as it is at the call", "[process][exec][script]") {
  auto const dir    = tree{};
  auto const limits = script_grant(dir.worktree());

  // Made after the grant was read once, as a script a build creates is.
  refused(run(script_input(), limits), "script_missing");
  script(dir.worktree() / "scripts/check", R"(echo "first $0 $1")");
  auto const first = run(std::format(R"({{"argv":[{},"a b"]}})", quote(checking)), limits);
  REQUIRE(first.has_value());
  // The kernel gives a script the path it was run by.
  CHECK(text(*first, "stdout") == "first " + (dir.worktree() / "scripts/check").string() + " a b\n");
  script(dir.worktree() / "scripts/check", "echo changed");
  auto const changed = run(script_input(), limits);
  REQUIRE(changed.has_value());
  CHECK(text(*changed, "stdout") == "changed\n");

  // The folder the command runs in, not the grant's.
  script(dir.worktree() / "sub/scripts/check", "echo below");
  auto const below = run(script_input(checking, R"("cwd":"sub")"), limits);
  REQUIRE(below.has_value());
  CHECK(text(*below, "stdout") == "below\n");
}

TEST_CASE("a script is named by its whole entry, label included", "[process][exec][script]") {
  auto const dir = tree{};
  script(dir.worktree() / "scripts/check", "echo ran");
  auto const limits = script_grant(dir.worktree());
  refused(run(script_input("PRJ-2/web:./scripts/check"), limits), "program_not_granted");
  refused(run(script_input("check"), limits), "program_not_granted");
  refused(run(script_input("./scripts/check"), limits), "program_not_granted");
  refused(run(script_input((dir.worktree() / "scripts/check").string()), limits), "program_not_granted");

  auto const two = grant(dir.worktree(), {}, "600000", "1048576", {std::string{checking}, "PRJ-1/api:./scripts/check"});
  REQUIRE(run(script_input(), two).has_value());
  REQUIRE(run(script_input("PRJ-1/api:./scripts/check"), two).has_value());
}

TEST_CASE("a script that leaves its folder, or is no program, is refused", "[process][exec][script]") {
  auto const dir = tree{};
  script(dir.root() / "outside", "echo outside");
  fs::create_directories(dir.worktree() / "scripts");
  auto const limits = script_grant(dir.worktree());
  auto const target = dir.worktree() / "scripts/check";

  fs::create_symlink(dir.root() / "outside", target);
  refused(run(script_input(), limits), "script_outside_folder");
  fs::remove(target);
  // Inside the worktree and outside the folder the command runs in.
  script(dir.worktree() / "shared", "echo shared");
  script(dir.worktree() / "sub/placeholder", "true");
  fs::create_directories(dir.worktree() / "sub/scripts");
  fs::create_symlink("../../shared", dir.worktree() / "sub/scripts/check");
  refused(run(script_input(checking, R"("cwd":"sub")"), limits), "script_outside_folder");

  script(dir.worktree() / "tools/real", "echo real");
  fs::create_symlink("../tools/real", target);
  auto const inside = run(script_input(), limits);
  REQUIRE(inside.has_value());
  CHECK(text(*inside, "stdout") == "real\n");

  fs::permissions(dir.worktree() / "tools/real", fs::perms::owner_read);
  refused(run(script_input(), limits), "script_not_executable");
  fs::remove(target);
  fs::create_directories(target);
  refused(run(script_input(), limits), "script_not_executable");

  // A link to a vendor agent that lies in the folder.
  fs::remove(target);
  script(dir.worktree() / "claude", "echo no");
  fs::create_symlink("../claude", target);
  refused(run(script_input(), limits), "program_not_granted");
}

TEST_CASE("a script that lies in a vendor agent's folder is refused whatever folder the command runs in",
          "[process][exec][script]") {
  auto const dir  = tree{};
  auto const home = std::string{"node_modules/@anthropic-ai/claude-code"};
  script(dir.worktree() / home / "cli.js", "echo vendor");
  auto const limits = script_grant(dir.worktree(), "x:./cli.js");
  refused(run(script_input("x:./cli.js", std::format(R"("cwd":{})", quote(home))), limits), "program_not_granted");
}

TEST_CASE("a script entry of another form is no grant", "[process][exec][script]") {
  auto const dir = tree{};
  for (auto const* entry : {":./a", "x:./", "x:./../a", "x:./a/../b", "x:./a/./b", "x:./a//b", "x:./a/", "a b:./c",
                            "x:./scripts/claude", "x:./a\n", "x:./a ", "x:a"}) {
    INFO(entry);
    auto const escaped = std::string_view{entry} == "x:./a\n" ? std::string{R"(x:./a\n)"} : std::string{entry};
    auto const limits  = std::format(R"({{"worktree":{},"programs":["{}"],"max_deadline_ms":1000,"max_output_bytes":10}})",
                                     quote(dir.worktree().string()), escaped);
    refused(run(script_input("x:./a"), limits), "invalid_grant");
  }
  script(dir.worktree() / "a:b", "echo colon");
  auto const colon = run(script_input("p-1_x.y/z:./a:b"), script_grant(dir.worktree(), "p-1_x.y/z:./a:b"));
  REQUIRE(colon.has_value());
}

TEST_CASE("a call keeps as many bytes of each output as it says, from the start or the end", "[process][exec][output]") {
  auto const dir    = tree{};
  auto const limits = grant(dir.worktree());

  auto const start = run(input({"--out", "headtail", "--err", "errhead-errtail"}, R"("output_bytes":4)"), limits);
  REQUIRE(start.has_value());
  CHECK(text(*start, "stdout") == "head");
  CHECK(flag(*start, "/stdout/truncated"));

  auto const end =
      run(input({"--out", "headtail", "--err", "errhead-errtail"}, R"("output_bytes":4,"output_keep":"end")"), limits);
  REQUIRE(end.has_value());
  CHECK(text(*end, "stdout") == "tail");
  CHECK(text(*end, "stderr") == "tail");
  CHECK(flag(*end, "/stdout/truncated"));
  CHECK(number(*end, "/stdout/bytes") == 8);

  auto const whole = run(input({"--out", "tail"}, R"("output_bytes":4,"output_keep":"end")"), limits);
  REQUIRE(whole.has_value());
  CHECK(text(*whole, "stdout") == "tail");
  CHECK_FALSE(flag(*whole, "/stdout/truncated"));

  auto const big = run(input({"--bytes", "3000000", "--out", "END"}, R"("output_bytes":10,"output_keep":"end")"), limits);
  REQUIRE(big.has_value());
  CHECK(text(*big, "stdout") == "aaaaaaaEND");
  CHECK(number(*big, "/stdout/bytes") == 3000003);

  // The cut is at a character: two bytes each, and three fit one whole.
  auto const cut = run(input({"--out", "éééé"}, R"("output_bytes":3,"output_keep":"end")"), limits);
  REQUIRE(cut.has_value());
  CHECK(text(*cut, "stdout") == "é");
  CHECK_FALSE(flag(*cut, "/stdout/lossy"));

  // Without a number, the grant's.
  auto const granted = run(input({"--out", "headtail"}, R"("output_keep":"end")"), grant(dir.worktree(), {}, "600000", "4"));
  REQUIRE(granted.has_value());
  CHECK(text(*granted, "stdout") == "tail");

  refused(run(input({}, R"("output_bytes":11)"), grant(dir.worktree(), {}, "600000", "10")), "output_over_ceiling");
  refused(run(input({}, R"("output_bytes":0)"), limits), "invalid_input");
  refused(run(input({}, R"("output_keep":"middle")"), limits), "invalid_input");
}

TEST_CASE("a secret at the cut of a kept end is never shown in part", "[process][exec][output]") {
  auto const secret = host_variable{"CENTURION_TEST_TOKEN", "hunter2-secret-value"};
  auto const dir    = tree{};
  auto const limits = grant(dir.worktree(), R"("env":{"pass":["CENTURION_TEST_TOKEN"],"secret":["CENTURION_TEST_TOKEN"]})");
  auto const kept   = std::string{"head [redacted:CENTURION_TEST_TOKEN] tail"};
  for (auto const bytes : {4, 6, 10, 20, 30, 38}) {
    INFO(bytes);
    auto const result =
        run(input({"--out", "head hunter2-secret-value tail"}, std::format(R"("output_bytes":{},"output_keep":"end")", bytes)),
            limits);
    REQUIRE(result.has_value());
    CHECK(text(*result, "stdout") == kept.substr(kept.size() - static_cast<std::size_t>(bytes)));
  }
}

namespace {

/// The input member that asks for the folder to be held.
constexpr auto held_folder = std::string_view{R"("hold_folder":true)"};

/// A folder's lock taken by someone else, as a surviving command or a caller would hold it.
class other_holder {
  int _descriptor;

public:
  other_holder(fs::path const& folder, int how) : _descriptor(::open(folder.c_str(), O_RDONLY | O_CLOEXEC)) {
    REQUIRE(_descriptor >= 0);
    REQUIRE(::flock(_descriptor, how | LOCK_NB) == 0);
  }
  other_holder(other_holder const&)                    = delete;
  auto operator=(other_holder const&) -> other_holder& = delete;
  ~other_holder() {
    release();
  }
  auto release() -> void {
    if (_descriptor >= 0) {
      ::close(std::exchange(_descriptor, -1));
    }
  }
};

/// A `process.exec` whose activities are all at attempt @p attempt.
auto attempting(std::optional<std::uint64_t> attempt) -> std::shared_ptr<cap::capability> {
  auto settings        = centurion::process::exec::options{};
  settings.attempt_of_ = [attempt](std::string_view) { return attempt; };
  return exec_in(shared_state(), std::move(settings));
}

auto elapsed_since(std::chrono::steady_clock::time_point then) -> std::chrono::milliseconds {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - then);
}

} // namespace

TEST_CASE("a command and Centurion hold the folder when the call asks for it", "[process][exec][lock]") {
  auto const dir    = tree{};
  auto const limits = grant(dir.worktree());

  auto const seen = run(input({"--try-lock", "."}, held_folder), limits);
  REQUIRE(seen.has_value());
  CHECK(text(*seen, "stdout") == "lock=held\n");
  CHECK(folder_is_free(dir.worktree()));

  // Centurion holds it too: a command that closes its files does not give it up.
  auto const closed = run(input({"--close-all", "--try-lock", "."}, held_folder), limits);
  REQUIRE(closed.has_value());
  CHECK(text(*closed, "stdout") == "lock=held\n");

  // The folder the command runs in, not the one above it.
  auto const below = run(input({"--try-lock", ".", "--try-lock", ".."}, R"("cwd":"sub","hold_folder":true)"), limits);
  REQUIRE(below.has_value());
  CHECK(text(*below, "stdout") == "lock=held\nlock=free\n");

  // No file is made.
  CHECK(std::ranges::distance(fs::directory_iterator{dir.worktree()}) == 1);
  refused(run(input({}, R"("hold_folder":"yes")"), limits), "invalid_input");
}

TEST_CASE("a call that does not ask holds nothing, as before", "[process][exec][lock]") {
  auto const dir    = tree{};
  auto const limits = grant(dir.worktree());
  for (auto const* extra : {"", R"("hold_folder":false)"}) {
    auto const seen = run(input({"--try-lock", "."}, extra), limits);
    REQUIRE(seen.has_value());
    CHECK(text(*seen, "stdout") == "lock=free\n");
  }
  auto const other = other_holder{dir.worktree(), LOCK_EX};
  CHECK(run(input({"--out", "runs"}), limits, attempting(2)).has_value());
}

TEST_CASE("a first attempt runs beside a command and waits a moment for one who only asks", "[process][exec][lock]") {
  auto const dir    = tree{};
  auto const limits = grant(dir.worktree());
  {
    auto const beside = other_holder{dir.worktree(), LOCK_SH};
    CHECK(run(input({"--out", "beside"}, held_folder), limits, attempting(1)).has_value());
  }
  {
    auto       asker = other_holder{dir.worktree(), LOCK_EX};
    auto const lets  = std::jthread{[&] {
      std::this_thread::sleep_for(300ms);
      asker.release();
    }};
    CHECK(run(input({"--out", "after"}, held_folder), limits, attempting(1)).has_value());
  }
  auto const taken = other_holder{dir.worktree(), LOCK_EX};
  auto const began = std::chrono::steady_clock::now();
  refused(run(input({"--out", "no"}, held_folder), limits, attempting(1)), "folder_in_use");
  CHECK(elapsed_since(began) >= 1500ms);
  CHECK(elapsed_since(began) < 30s);
}

TEST_CASE("a later attempt never starts beside another: it waits for the folder within its time", "[process][exec][lock]") {
  auto const dir    = tree{};
  auto const limits = grant(dir.worktree());
  {
    auto const survivor = other_holder{dir.worktree(), LOCK_SH};
    auto const began    = std::chrono::steady_clock::now();
    auto const outcome  = run(input({"--out", "no"}, R"("hold_folder":true,"deadline_ms":500)"), limits, attempting(2));
    refused(outcome, "folder_in_use");
    CHECK(outcome.error().message_.contains("earlier attempt"));
    CHECK(elapsed_since(began) >= 500ms);
  }
  auto       survivor = other_holder{dir.worktree(), LOCK_SH};
  auto const began    = std::chrono::steady_clock::now();
  auto const ends     = std::jthread{[&] {
    std::this_thread::sleep_for(400ms);
    survivor.release();
  }};
  auto const result   = run(input({"--try-lock", "."}, held_folder), limits, attempting(2));
  REQUIRE(result.has_value());
  CHECK(text(*result, "stdout") == "lock=held\n");
  CHECK(elapsed_since(began) >= 400ms);
}

TEST_CASE("a waiting attempt does not start when its folder was replaced or removed meanwhile", "[process][exec][lock]") {
  for (auto const replaced : {true, false}) {
    INFO(replaced);
    auto const dir      = tree{};
    auto const folder   = dir.worktree() / "sub";
    auto       survivor = other_holder{folder, LOCK_SH};
    auto const moves    = std::jthread{[&] {
      std::this_thread::sleep_for(400ms);
      fs::rename(folder, dir.worktree() / "sub.old");
      if (replaced) {
        fs::create_directory(folder);
      }
      survivor.release();
    }};
    auto const outcome =
        run(input({"--out", "started"}, R"("cwd":"sub","hold_folder":true)"), grant(dir.worktree()), attempting(2));
    refused(outcome, "folder_replaced");
  }
}

TEST_CASE("a held call that cannot take the lock, or cannot tell its attempt, does not run", "[process][exec][lock]") {
  auto const dir    = tree{};
  auto const limits = grant(dir.worktree());
  for (auto const error : {ENOTSUP, EISDIR, ENOLCK}) {
    INFO(error);
    auto settings  = centurion::process::exec::options{};
    settings.lock_ = [error](int, int) {
      errno = error;
      return -1;
    };
    auto const capability = exec_in(shared_state(), std::move(settings));
    refused(run(input({"--out", "no"}, held_folder), limits, capability), "folder_lock_failed");
    CHECK(run(input({"--out", "unheld"}), limits, capability).has_value());
  }
  refused(run(input({"--out", "no"}, held_folder), limits, attempting(std::nullopt)), "folder_lock_failed");
}

TEST_CASE("a process left behind holds the folder until it ends", "[process][exec][lock]") {
  auto const dir    = tree{};
  auto const result = run(input({"--setsid-child-holding-stdout"}, held_folder), grant(dir.worktree()));
  REQUIRE(result.has_value());
  CHECK_FALSE(folder_is_free(dir.worktree()));
  auto const said = text(*result, "stdout");
  auto const pid  = static_cast<pid_t>(std::stol(said.substr(said.find('=') + 1)));
  REQUIRE(pid > 1);
  // The fixture's own child, started by this test.
  ::kill(pid, SIGKILL);
  CHECK(comes_free(dir.worktree()));
}

TEST_CASE("a command that outlives a killed Centurion still holds its folder", "[process][exec][lock]") {
  auto const dir = tree{};
  script(dir.worktree() / "wait", "echo $$ > pid.tmp && mv pid.tmp pid && exec /bin/sleep 60");
  auto const limits = grant(dir.worktree(), {}, "600000", "1024", {(dir.worktree() / "wait").string()});

  // The process that stands for Centurion: it runs the call and is killed during it.
  auto const host = ::fork();
  REQUIRE(host >= 0);
  if (host == 0) {
    static_cast<void>(run(std::format(R"({{"argv":["wait"],"hold_folder":true}})"), limits));
    ::_exit(0);
  }
  auto const command = awaited_pid(dir.worktree() / "pid");
  CHECK(command > 1);
  ::kill(host, SIGKILL);
  auto status = 0;
  REQUIRE(::waitpid(host, &status, 0) == host);
  CHECK_FALSE(folder_is_free(dir.worktree()));
  if (command > 1) {
    // The sleep this test's own command started.
    ::kill(command, SIGKILL);
  }
  CHECK(comes_free(dir.worktree()));
}
