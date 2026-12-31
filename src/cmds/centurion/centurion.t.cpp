// The `centurion` command tree: the engine's command families run Lua workflows that call activities on Centurion's
// registry, and `version` prints both versions.
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <sqlite3.h>
#include <stdlib.h>

import std;
import centurion.cmd.centurion.application;
import centurion.daemon;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.capability;
import etcli;
import etcli.run;
import centurion.engine.commands;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.transport;
import centurion.engine.version;
import centurion.host;
import centurion.capabilities.agent_capability;
import centurion.capabilities.agent_run;
import centurion.capabilities.call_processes;
import centurion.capabilities.colours_fixture;
import centurion.capabilities.live_terminal;
import centurion.capabilities.live_terminal_socket;
import centurion.store;

namespace {

// These tests are about something else, so no start is held for the list of folders and programs.
auto ungated(centurion::engine::runtime::runtime_options options) -> centurion::engine::runtime::runtime_options {
  options.start_check_ = {};
  return options;
}

// The command surface a tree declares, one line for each command path, positional and option, in the format of
// command-surface.txt.
template <auto& Tree> auto surface_of_tree() -> std::vector<std::string> {
  auto lines   = std::vector<std::string>{};
  auto path_of = [](std::size_t node) {
    auto words = std::vector<std::string_view>{};
    for (auto current = node; current != etcli::npos && current != 0; current = Tree.nodes_[current].parent_) {
      words.push_back(Tree.nodes_[current].name_.view());
    }
    std::ranges::reverse(words);
    auto path = std::string{};
    for (auto const word : words) {
      path += (path.empty() ? "" : " ");
      path += word;
    }
    return path;
  };
  for (std::size_t node = 0; node < Tree.size(); ++node) {
    auto const& command = Tree.nodes_[node];
    auto const  path    = node == 0 ? std::string{"(global)"} : path_of(node);
    if (node != 0) {
      lines.push_back("command " + path);
    }
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_[index];
      auto        line   = std::format("option {} {}", path, option.long_name_.view());
      if (!option.environment_.empty()) {
        line += std::format(" env {}", option.environment_.view());
      }
      lines.push_back(std::move(line));
    }
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      lines.push_back(std::format("positional {} <{}>", path, command.positionals_[index].name_.view()));
    }
  }
  std::ranges::sort(lines);
  return lines;
}

// The lines of a surface file: comments and blank lines dropped, a `[session]` line kept only when @p session is true, and a
// `[retired]` line never (the tree must not have it).
auto surface_of_file(std::string const& path, bool session, std::vector<std::string>* retired = nullptr)
    -> std::vector<std::string> {
  auto lines = std::vector<std::string>{};
  auto input = std::ifstream{path};
  REQUIRE(input.good());
  for (auto line = std::string{}; std::getline(input, line);) {
    if (line.empty() || line.front() == '#') {
      continue;
    }
    if (line.starts_with("[session] ")) {
      if (session) {
        lines.push_back(line.substr(10));
      }
    } else if (line.starts_with("[retired] ")) {
      if (retired != nullptr) {
        retired->push_back(line.substr(10));
      }
    } else {
      lines.push_back(line);
    }
  }
  std::ranges::sort(lines);
  return lines;
}

} // namespace

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace files  = centurion::capabilities::colours_fixture;
namespace store  = centurion::store;

constexpr std::string_view echo_schema = R"({"type":"object","required":["text"],"properties":{"text":{"type":"string"}}})";

// A stand-in for a Centurion activity, `test.echo@1`: returns its input's `text`.
class echo_handler final : public engine::extension::activity_handler {
public:
  auto execute(engine::async::task_scope& /*owned_work*/, engine::activity::activity_context context)
      -> engine::async::task<engine::activity::execution_result> override {
    auto const input = engine::json::document::parse(context.claim_.activity_.input_json_);
    auto       text  = std::string{};
    if (input) {
      if (auto found = input->at_key("text").and_then([](engine::json::value value) { return value.get<std::string>(); })) {
        text = std::move(*found);
      }
    }
    auto reply = engine::json::writer{}.begin_object().key("text").value(text).end_object().finish();
    co_return engine::activity::execution_result{.status_        = engine::activity::execution_status::succeeded,
                                                 .result_json_   = reply ? std::optional{std::move(*reply)} : std::nullopt,
                                                 .error_class_   = {},
                                                 .error_message_ = {},
                                                 .error_json_    = std::nullopt,
                                                 .retry_after_   = std::nullopt};
  }
};

// Centurion's registry, with `test.echo@1` added, as the binary's runtime options.
struct echo_host {
  engine::async::thread_executor               executor_{};
  std::shared_ptr<engine::extension::registry> registry_;

  echo_host() {
    auto made = centurion::host::make_extensions(executor_);
    REQUIRE(made.has_value());
    registry_ = std::move(*made);
    auto const descriptor =
        engine::extension::activity_descriptor{.namespace_               = "test",
                                               .name_                    = "echo",
                                               .contract_version_        = 1,
                                               .input_schema_digest_     = engine::crypto::sha256_hex(echo_schema),
                                               .result_schema_digest_    = engine::crypto::sha256_hex(echo_schema),
                                               .result_nullable_         = false,
                                               .effect_                  = engine::store::activity_effect::pure,
                                               .required_capabilities_   = {},
                                               .max_concurrent_attempts_ = 1};
    REQUIRE(registry_->register_extension(descriptor, [] { return std::make_unique<echo_handler>(); }, executor_).has_value());
    REQUIRE(registry_->authorize(descriptor.qualified_name(), {}).has_value());
  }
};

// A temporary directory removed when the test ends.
struct scratch {
  std::filesystem::path path_ = std::filesystem::temp_directory_path() /
                                std::format("centurion-cli-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  scratch() {
    std::filesystem::create_directories(path_);
  }
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;
  ~scratch() {
    auto ignored = std::error_code{};
    std::filesystem::remove_all(path_, ignored);
  }
};

// Sets or unsets one environment variable for one scope and restores it.
class environment_variable {
  std::string                _name;
  std::optional<std::string> _previous;

public:
  environment_variable(std::string name, std::optional<std::string> const& value) : _name(std::move(name)) {
    if (auto const* current = std::getenv(_name.c_str())) {
      _previous = current;
    }
    assign(value);
  }
  environment_variable(environment_variable const&)                    = delete;
  auto operator=(environment_variable const&) -> environment_variable& = delete;
  ~environment_variable() {
    assign(_previous);
  }

private:
  void assign(std::optional<std::string> const& value) const {
    if (value) {
      ::setenv(_name.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
};

// The Colours workflow drives actual scratch-file effects through this test-only activity.
struct colours_fixture {
  std::filesystem::path    root_;
  std::mutex               mutex_;
  std::vector<std::string> calls_;

  auto calls() -> std::vector<std::string> {
    auto const lock = std::lock_guard{mutex_};
    return calls_;
  }
};

class colour_handler final : public engine::extension::activity_handler {
  colours_fixture& _fixture;

  static auto fail(std::string why) -> engine::activity::execution_result {
    return {.status_        = engine::activity::execution_status::failed,
            .result_json_   = std::nullopt,
            .error_class_   = "invalid_colour_task",
            .error_message_ = std::move(why),
            .error_json_    = std::nullopt,
            .retry_after_   = std::nullopt};
  }

public:
  explicit colour_handler(colours_fixture& fixture) : _fixture(fixture) {
  }

  auto execute(engine::async::task_scope& /*owned_work*/, engine::activity::activity_context context)
      -> engine::async::task<engine::activity::execution_result> override {
    auto const input = engine::json::document::parse(context.claim_.activity_.input_json_);
    auto const task  = input ? input->at_key("task").and_then([](engine::json::value v) { return v.get<std::string>(); })
                             : std::unexpected(input.error());
    if (!task || (*task != "T-001" && *task != "T-002" && *task != "T-003")) {
      co_return fail("expected a Colours task ID");
    }

    auto const lock = std::lock_guard{_fixture.mutex_};
    _fixture.calls_.push_back(*task);
    auto const notes    = _fixture.root_ / "NOTES.md";
    auto const add_blue = *task == "T-002";
    if (add_blue && !files::verify(_fixture.root_, files::notes::red, files::count::absent) &&
        !files::verify(_fixture.root_, files::notes::red, files::count::written)) {
      co_return fail("blue requires the completed red task");
    }
    auto const count = *task == "T-003";
    auto       file  = std::ofstream{count ? _fixture.root_ / "COLOURS.md" : notes,
                                     std::ios::binary | (add_blue ? std::ios::app : std::ios::trunc)};
    file << (count ? "2\n" : add_blue ? "blue\n" : "red\n");
    file.close();
    if (!file) {
      co_return fail("cannot write the Colours fixture");
    }
    co_return engine::activity::execution_result{.status_        = engine::activity::execution_status::succeeded,
                                                 .result_json_   = std::move(context.claim_.activity_.input_json_),
                                                 .error_class_   = {},
                                                 .error_message_ = {},
                                                 .error_json_    = std::nullopt,
                                                 .retry_after_   = std::nullopt};
  }
};

auto register_colours(engine::extension::registry& registry, engine::async::executor& executor, colours_fixture& fixture)
    -> void {
  auto const digest =
      engine::crypto::sha256_hex(R"({"type":"object","required":["task"],"properties":{"task":{"type":"string"}}})");
  auto const descriptor = engine::extension::activity_descriptor{.namespace_            = "test",
                                                                 .name_                 = "write_colour",
                                                                 .contract_version_     = 1,
                                                                 .input_schema_digest_  = digest,
                                                                 .result_schema_digest_ = digest,
                                                                 .result_nullable_      = false,
                                                                 .effect_ = engine::store::activity_effect::at_most_once,
                                                                 .required_capabilities_   = {},
                                                                 .max_concurrent_attempts_ = 2};
  REQUIRE(registry.register_extension(
                      descriptor, [&fixture] { return std::make_unique<colour_handler>(fixture); }, executor)
              .has_value());
  REQUIRE(registry.authorize(descriptor.qualified_name(), {}).has_value());
}

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

// Runs `centurion` over @p base with @p words after the program name.
auto run_app(centurion::engine::runtime::runtime_options const& base, std::vector<std::string> words) -> outcome {
  auto application = app::make_application(base, centurion::engine::commands::daemon_mode::join);
  REQUIRE(application.has_value());
  words.insert(words.begin(), "centurion");
  auto pointers = std::vector<char const*>{};
  for (auto const& word : words) {
    pointers.push_back(word.c_str());
  }
  auto out  = std::ostringstream{};
  auto err  = std::ostringstream{};
  auto code = application->run(pointers, out, err);
  return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
}

struct colours_bench {
  scratch                          space_;
  colours_fixture                  fixture_{.root_ = space_.path_ / "fixture", .mutex_ = {}, .calls_ = {}};
  engine::async::thread_executor   executor_;
  engine::runtime::runtime_options base_;

  colours_bench() {
    REQUIRE(std::filesystem::create_directory(fixture_.root_));
    auto extensions = centurion::host::make_extensions(executor_);
    REQUIRE(extensions.has_value());
    register_colours(**extensions, executor_, fixture_);
    base_                = ungated(centurion::host::runtime_options(space_.path_ / "centurion.db", std::move(*extensions)));
    auto const bundles   = std::filesystem::path{CENTURION_TEST_BUNDLES} / "colours";
    auto const installed = cli({"bundle", "install", bundles.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
  }

  auto cli(std::vector<std::string> words) const -> outcome {
    words.insert(words.begin(), {"--database", base_.database_.path_});
    return run_app(base_, std::move(words));
  }

  auto start(int expected_exit) const -> engine::json::document {
    auto const ran = cli({"--json", "run", "start", "colours", "--wait", "--timeout", "30", "--local"});
    INFO(ran.out_ << ran.err_);
    REQUIRE(ran.code_ == expected_exit);
    auto result = engine::json::document::parse(ran.out_);
    REQUIRE(result.has_value());
    return std::move(*result);
  }
};

auto text_field(engine::json::document const& result, std::string_view pointer) -> std::string {
  CAPTURE(pointer);
  auto field = result.root().at_pointer(pointer).and_then([](engine::json::value v) { return v.get<std::string>(); });
  REQUIRE(field.has_value());
  return *field;
}

auto owned_child(engine::store::workflow_repository const& store, std::string_view parent, std::string_view group,
                 std::string_view key, std::string_view status = "completed") -> std::string {
  CAPTURE(group, key);
  auto const items = store.child_items(parent, group);
  REQUIRE(items.has_value());
  auto const item = std::ranges::find(*items, key, &engine::store::child_item::item_key_);
  REQUIRE(item != items->end());
  REQUIRE(item->terminal_status_ == status);
  REQUIRE(item->child_run_id_.has_value());
  return *item->child_run_id_;
}

} // namespace

TEST_CASE("centurion runs a bundle that calls a Centurion activity", "[centurion][commands]") {
  auto const space    = scratch{};
  auto       host     = echo_host{};
  auto const base     = ungated(centurion::host::runtime_options(space.path_ / "unused.db", host.registry_));
  auto const database = (space.path_ / "centurion.db").string();

  auto const installed = run_app(base, {"--database", database, "bundle", "install", CENTURION_TEST_BUNDLES});
  INFO(installed.out_ << installed.err_);
  REQUIRE(installed.code_ == 0);
  auto const started =
      run_app(base, {"--database", database, "run", "start", "echo", "--input", R"({"text":"hi"})", "--wait", "--timeout", "30"});
  INFO(started.out_ << started.err_);
  CHECK(started.code_ == 0);
  CHECK(started.out_.contains(R"({"echoed":"hi"})"));
}

TEST_CASE("centurion runs a script that calls a Centurion activity", "[centurion][commands]") {
  auto const space  = scratch{};
  auto       host   = echo_host{};
  auto const base   = ungated(centurion::host::runtime_options(space.path_ / "unused.db", host.registry_));
  auto const script = std::filesystem::path(CENTURION_TEST_BUNDLES) / "echo" / "main.lua";
  auto const ran =
      run_app(base, {"--database", (space.path_ / "centurion.db").string(), "script", "run", script.string(), "--engine-version",
                     "lua-5.5-v5", "--input", R"({"text":"there"})", "--wait", "--timeout", "30"});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ == 0);
  CHECK(ran.out_.contains(R"({"echoed":"there"})"));
}

TEST_CASE("centurion runs and replays the Colours fixture with owned children", "[centurion][commands][colours]") {
  auto       bench  = colours_bench{};
  auto const result = bench.start(0);
  auto const id     = text_field(result, "/id");
  CHECK(text_field(result, "/status") == "completed");
  CHECK(text_field(result, "/result/red") == "T-001");
  CHECK(text_field(result, "/result/blue") == "T-002");
  CHECK(text_field(result, "/result/count") == "T-003");
  CHECK(files::verify(bench.fixture_.root_, files::notes::red_blue, files::count::written).has_value());

  auto const calls = bench.fixture_.calls();
  REQUIRE(calls.size() == 3);
  CHECK(std::ranges::count(calls, "T-001") == 1);
  CHECK(std::ranges::count(calls, "T-002") == 1);
  CHECK(std::ranges::count(calls, "T-003") == 1);
  CHECK(std::ranges::find(calls, "T-001") < std::ranges::find(calls, "T-002"));

  auto host = engine::runtime::runtime::open(bench.base_);
  REQUIRE(host.has_value());
  auto const& store = host->workflows();
  auto const  group = store.child_group(id, "independent");
  REQUIRE(group.has_value());
  REQUIRE(group->has_value());
  CHECK((*group)->concurrency_ == 2);
  CHECK((*group)->item_count_ == 2);
  auto const notes = owned_child(store, id, "independent", "notes");
  auto const count = owned_child(store, id, "independent", "T-003");
  auto const red   = owned_child(store, notes, "T-001", "child");
  auto const blue  = owned_child(store, notes, "T-002", "child");
  for (auto const& run : std::array{id, notes, red, blue, count}) {
    CAPTURE(run);
    auto const replayed = bench.cli({"--json", "run", "replay", run});
    INFO(replayed.out_ << replayed.err_);
    REQUIRE(replayed.code_ == 0);
    CHECK(replayed.out_.contains(R"("verdict":"consistent")"));
  }
  CHECK(bench.fixture_.calls() == calls);
  CHECK(files::verify(bench.fixture_.root_, files::notes::red_blue, files::count::written).has_value());
}

TEST_CASE("Colours does not schedule blue when red fails", "[centurion][commands][colours]") {
  auto       bench      = colours_bench{};
  auto const notes_path = bench.fixture_.root_ / "NOTES.md";
  REQUIRE(std::filesystem::create_directory(notes_path));

  auto const result = bench.start(3);
  CHECK(text_field(result, "/status") == "failed");
  auto const id   = text_field(result, "/id");
  auto       host = engine::runtime::runtime::open(bench.base_);
  REQUIRE(host.has_value());
  auto const& store = host->workflows();
  auto const  notes = owned_child(store, id, "independent", "notes", "failed");
  static_cast<void>(owned_child(store, notes, "T-001", "child", "failed"));
  auto const blue = store.child_group(notes, "T-002");
  REQUIRE(blue.has_value());
  CHECK_FALSE(blue->has_value());
  auto const calls = bench.fixture_.calls();
  CHECK(std::ranges::count(calls, "T-001") == 1);
  CHECK(std::ranges::count(calls, "T-002") == 0);
  CHECK(std::filesystem::is_directory(notes_path));
  CHECK(std::filesystem::is_empty(notes_path));
}

TEST_CASE("the database defaults to <home>/data/centurion.db", "[centurion]") {
  auto const home     = scratch{};
  auto const variable = environment_variable{"CENTURION_HOME", home.path_.string()};
  auto const defaults = centurion::daemon::global_defaults();
  CHECK(defaults.database_variable_ == "CENTURION_DATABASE");
  CHECK(app::defaults.database_variable_.view() == defaults.database_variable_);
  CHECK(defaults.database_file_ == (home.path_ / "data" / "centurion.db").string());
  // A daemon started on demand is centuriond, with the composition and server name `centurion serve` has.
  CHECK(defaults.daemon_command_.size() == 1);
  CHECK(defaults.daemon_idle_exit_ == std::chrono::minutes{5});
  CHECK(defaults.server_ == std::format("centurion {}", app::version()));
}

TEST_CASE("the terminal CLI lists and attaches to the local socket read-only", "[centurion][terminal]") {
  using namespace std::chrono_literals;
  namespace live = centurion::capabilities::live_terminal;
  auto directory = scratch{};
  std::filesystem::permissions(directory.path_, std::filesystem::perms::owner_all);
  auto const path          = directory.path_ / "t.sock";
  auto       request_count = std::atomic<unsigned>{0};
  auto const registry      = std::make_shared<live::registry>([&](std::string_view principal, std::string_view) {
    ++request_count;
    return principal == "owner" ? live::access::screen : live::access::denied;
  });
  auto       session       = registry->activate({"run", "activity", "attempt"}, true);
  REQUIRE(session);
  REQUIRE(session->publish({80, 24, "visible terminal frame"}));
  auto endpoint = centurion::capabilities::live_terminal_socket::server::start(path, registry, "owner");
  REQUIRE(endpoint);
  auto const base = ungated(centurion::host::runtime_options(":memory:", nullptr));
  auto const list = run_app(base, {"terminal", "list", path.string()});
  REQUIRE(list.code_ == 0);
  CHECK(list.out_.contains("attempt"));
  CHECK_FALSE(list.out_.contains("visible terminal frame"));

  auto const id      = std::string(session->id());
  auto       remover = std::jthread([&] {
    auto const until = std::chrono::steady_clock::now() + 3s;
    while (request_count.load() < 3 && std::chrono::steady_clock::now() < until) {
      std::this_thread::sleep_for(5ms);
    }
    session.reset();
  });
  auto const attach  = run_app(base, {"terminal", "attach", path.string(), id});
  REQUIRE(attach.code_ == 0);
  CHECK(attach.out_.contains("visible terminal frame"));
  CHECK(attach.out_.contains("Terminal ended or became unavailable"));
}

TEST_CASE("the terminal CLI discovers two private runtimes and attaches by session ID", "[centurion][terminal]") {
  using namespace std::chrono_literals;
  namespace live  = centurion::capabilities::live_terminal;
  auto const root = scratch{};
  std::filesystem::permissions(root.path_, std::filesystem::perms::owner_all);
  auto const one = root.path_ / "one";
  auto const two = root.path_ / "two";
  for (auto const& path : {one, two}) {
    REQUIRE(std::filesystem::create_directory(path));
    std::filesystem::permissions(path, std::filesystem::perms::owner_all);
  }
  std::filesystem::create_directory_symlink(two, root.path_ / "alias");
  auto requests = std::atomic<unsigned>{0};
  auto left     = std::make_shared<live::registry>([&](std::string_view, std::string_view) {
    ++requests;
    return live::access::screen;
  });
  auto right    = std::make_shared<live::registry>([](std::string_view, std::string_view) { return live::access::screen; });
  auto first    = left->activate({"run-1", "activity-1", "attempt-1"}, true);
  auto second   = right->activate({"run-2", "activity-2", "attempt-2"}, true);
  REQUIRE(first);
  REQUIRE(second);
  REQUIRE(first->publish({80, 24, "first screen"}));
  REQUIRE(second->publish({80, 24, "second screen"}));
  auto first_host  = centurion::capabilities::live_terminal_socket::server::start(one / "terminals.sock", left, "owner");
  auto second_host = centurion::capabilities::live_terminal_socket::server::start(two / "terminals.sock", right, "owner");
  REQUIRE(first_host);
  REQUIRE(second_host);

  auto const base   = ungated(centurion::host::runtime_options(":memory:", nullptr));
  auto       listed = run_app(base, {"--json", "terminal", "list", root.path_.string()});
  REQUIRE(listed.code_ == 0);
  auto parsed = engine::json::document::parse(listed.out_);
  REQUIRE(parsed);
  auto rows = parsed->at_key("terminals").and_then([](engine::json::value value) { return value.get_array(); });
  REQUIRE(rows);
  CHECK(rows->size() == 2);
  CHECK(listed.out_.contains("run-1"));
  CHECK(listed.out_.contains("run-2"));
  CHECK_FALSE(listed.out_.contains("screen"));

  auto const id       = std::string(first->id());
  auto       closer   = std::jthread([&] {
    auto const until = std::chrono::steady_clock::now() + 3s;
    while (requests.load() < 4 && std::chrono::steady_clock::now() < until) {
      std::this_thread::sleep_for(5ms);
    }
    first.reset();
  });
  auto const attached = run_app(base, {"terminal", "attach", root.path_.string(), id});
  CHECK(attached.code_ == 0);
  CHECK(attached.out_.contains("first screen"));
  CHECK_FALSE(attached.out_.contains("second screen"));
  closer.join();
  listed = run_app(base, {"terminal", "list", root.path_.string()});
  CHECK(listed.code_ == 0);
  CHECK_FALSE(listed.out_.contains("run-1"));
  CHECK(listed.out_.contains("run-2"));
}

#ifdef CENTURION_IMPULSOR_SESSION
TEST_CASE("Colours refuses an unattested guest before creating evidence", "[centurion][colours]") {
  auto const directory = scratch{};
  auto const socket    = directory.path_ / "missing.sock";
  auto const evidence  = directory.path_ / "evidence";
  auto const result    = run_app(ungated(centurion::host::runtime_options(":memory:", nullptr)),
                                 {"colours", "claude-print", socket.string(), std::string(64, 'a'), evidence.string()});
  CHECK(result.code_ == 1);
  CHECK(result.err_.contains("could not be verified"));
  CHECK_FALSE(std::filesystem::exists(evidence));
}
#endif

TEST_CASE("version prints Centurion's version and the engine's", "[centurion][version]") {
  auto const [code, out, err] = run_app(centurion::engine::runtime::runtime_options{}, {"version"});
  CHECK(code == 0);
  CHECK(out.contains(std::format("centurion {}\n", app::version())));
  CHECK(out.contains(std::format("centurion-engine {}\n", engine::version::to_string(engine::version::current))));
}

TEST_CASE("an unknown command is a usage error", "[centurion]") {
  CHECK(run_app(centurion::engine::runtime::runtime_options{}, {"no-such-command"}).code_ == 2);
}

TEST_CASE("run watch needs a daemon and never opens the database directly") {
  scratch    space;
  auto const path   = space.path_ / "absent.db";
  auto       result = run_app(engine::runtime::runtime_options{}, {"--database", path.string(), "run", "watch", "missing"});
  CHECK(result.code_ == 1);
  CHECK(result.out_.empty());
  CHECK_FALSE(result.err_.empty());
  CHECK_FALSE(std::filesystem::exists(path));
}

TEST_CASE("Colours inspection requires retained history before opening a socket", "[centurion][colours]") {
  auto const directory = scratch{};
  auto const result =
      run_app(ungated(centurion::host::runtime_options(":memory:", nullptr)), {"colours", "inspect", directory.path_.string()});
  CHECK(result.code_ == 1);
  CHECK(result.err_.contains("existing run.db"));
  CHECK_FALSE(std::filesystem::exists(directory.path_ / "run.db"));
  CHECK_FALSE(std::filesystem::exists(directory.path_ / "run.sock"));
}

TEST_CASE("Colours preflight grades approved submissions and preserves their replay evidence", "[centurion][colours]") {
  auto const directory      = scratch{};
  auto const candidate_path = directory.path_ / "candidate.json";
  auto const evidence       = directory.path_ / "preflight";
  auto const manifest       = [](std::string_view name, std::string_view required) {
    return std::format(R"({{
      "schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"options":{{}},"steps":[],"gates":[],"children":["colours-branch@1"],"effects":{{"writes":[],"never":[]}},"slots":[],"pools":{{}},"needs":[],"name":"{}","version":1,"entry":"main.lua","lua_version":"5.5","engine_version":"lua-5.5-v7",
      "input_contract":{{"schema_version":1,"additional_properties":false,"required":{}}}
    }})",
                       name, required);
  };
  constexpr std::string_view worker       = R"lua(
return workflow.complete(workflow.activity("task", "centurion.session_run@1", workflow.input()))
)lua";
  auto                       source       = std::string{R"lua(
local plan = json.decode(workflow.input())
workflow.children("lanes", {
  workflow = "colours-branch@1", concurrency = 3, on_failure = "collect_all",
  items = {
    { key = "red", input = json.encode(plan["T-001"]) },
    { key = "count", input = json.encode(plan["T-003"]) },
    { key = "green", input = json.encode(plan["T-004"]) },
  },
})
local tasks = {}
for _, lane in ipairs({ "red", "count", "green" }) do
  local _, body = workflow.child_result("lanes", lane)
  local receipt = json.decode(body)
  if receipt.outcome ~= "completed" then
    return workflow.fail(json.encode({ code = "failed_receipt", lane = lane }))
  end
  tasks[lane] = receipt.task
end
return workflow.complete(json.encode(tasks))
)lua"};
  auto                       variant      = std::string_view{"parallel"};
  auto                       failed_check = std::string_view{};
  auto                       corrupt      = false;
  auto                       profile      = std::string_view{"codex-interactive"};
#ifdef CENTURION_IMPULSOR_SESSION
  enum class launch_case { replay, reject_budget, reject_sha, reject_replay, reject_guest };
  auto launch = launch_case::replay;
#endif
  SECTION("parallel replay proves the positive join and the failed count control") {
  }
  SECTION("headless parallel replay exercises the same positive and negative controls") {
    profile = "codex-exec";
  }
  SECTION("ordered replay proves red finishes before blue and rejects the failed blue receipt") {
    variant = "ordered";
    source  = R"lua(
local plan = json.decode(workflow.input())
local tasks = {}
for _, entry in ipairs({ { "red", "T-001" }, { "blue", "T-002" } }) do
  local receipt = json.decode(workflow.child(entry[1], "colours-branch@1", json.encode(plan[entry[2]])))
  if receipt.outcome ~= "completed" then
    return workflow.fail(json.encode({ code = "failed_receipt", lane = entry[1] }))
  end
  tasks[entry[1]] = receipt.task
end
return workflow.complete(json.encode(tasks))
)lua";
  }
  SECTION("changed content cannot use the reviewed digest") {
    corrupt = true;
  }
  SECTION("a narrower group cannot stand in for the three-way join") {
    auto const width = source.find("concurrency = 3");
    REQUIRE(width != std::string::npos);
    source.replace(width, std::string_view{"concurrency = 3"}.size(), "concurrency = 2");
    failed_check = "did not join";
  }
  SECTION("successful workflow status cannot mask a failed receipt") {
    auto const check = source.find(R"(receipt.outcome ~= "completed")");
    REQUIRE(check != std::string::npos);
    source.replace(check, std::string_view{R"(receipt.outcome ~= "completed")"}.size(), "false");
    failed_check = "did not fail";
  }
#ifdef CENTURION_IMPULSOR_SESSION
  SECTION("live launch refuses an estimate above the approved budget before replay") {
    launch = launch_case::reject_budget;
  }
  SECTION("live launch refuses changed bytes before replay") {
    launch  = launch_case::reject_sha;
    corrupt = true;
  }
  SECTION("a failed replay check stops the live launch before guest contact") {
    launch           = launch_case::reject_replay;
    auto const check = source.find(R"(receipt.outcome ~= "completed")");
    REQUIRE(check != std::string::npos);
    source.replace(check, std::string_view{R"(receipt.outcome ~= "completed")"}.size(), "false");
  }
  SECTION("a passing replay retains the approval before refusing an unavailable live guest") {
    launch = launch_case::reject_guest;
  }
  SECTION("headless parallel launch retains its selected profile before contacting a guest") {
    launch  = launch_case::reject_guest;
    profile = "codex-exec";
  }
#endif
  auto const root_contract = variant == "parallel" ? R"({"T-001":"object","T-003":"object","T-004":"object"})"
                                                   : R"({"T-001":"object","T-002":"object"})";
  auto const approved =
      engine::json::writer{}
          .begin_object()
          .key("scenario")
          .value(variant)
          .key("root")
          .value("colours-entry")
          .key("root_version")
          .value(1)
          .key("worker")
          .value("colours-branch")
          .key("spec")
          .value("Colours spec")
          .key("acceptance")
          .value("Colours checks")
          .key("bundles")
          .begin_array()
          .begin_object()
          .key("manifest")
          .value(manifest("colours-entry", root_contract))
          .key("lua")
          .value(source)
          .end_object()
          .begin_object()
          .key("manifest")
          .value(manifest(
              "colours-branch",
              R"({"vendor":"string","mode":"string","fixture":"string","profile":"string","task":"string","task_sha256":"string","deadline_ms":"number"})"))
          .key("lua")
          .value(worker)
          .end_object()
          .end_array()
          .end_object()
          .finish();
  REQUIRE(approved.has_value());
  {
    auto file = std::ofstream{candidate_path};
    file << *approved;
    if (corrupt) {
      file << '\n';
    }
    REQUIRE(file.good());
  }
#ifdef CENTURION_IMPULSOR_SESSION
  if (launch != launch_case::replay) {
    auto const result = run_app(
        ungated(centurion::host::runtime_options(":memory:", nullptr)),
        {"colours", "run-reviewed", candidate_path.string(), (directory.path_ / "absent.sock").string(), std::string(64, 'a'),
         evidence.string(), "--parallel-count-guest", std::string(64, 'b'), "--parallel-green-guest", std::string(64, 'c'),
         "--sha256", engine::crypto::sha256_hex(*approved), "--estimated-cost-cents",
         launch == launch_case::reject_budget ? "30" : "10", "--approved-cost-cents", "20", "--profile", std::string{profile}});
    INFO(result.err_);
    CHECK_FALSE(std::filesystem::exists(evidence / "run.db"));
    if (launch == launch_case::reject_budget || launch == launch_case::reject_sha) {
      CHECK(result.code_ == 2);
      CHECK(result.err_.contains(launch == launch_case::reject_budget ? "approved USD-cent budget" : "approved SHA-256"));
      CHECK_FALSE(std::filesystem::exists(evidence));
    } else {
      CHECK(result.code_ == 1);
      CHECK(result.err_.contains("operator estimate 10 USD cents, approved ceiling 20 USD cents"));
      CHECK(std::filesystem::is_regular_file(evidence / "positive.db"));
      CHECK(std::filesystem::is_regular_file(evidence / "negative.db"));
      if (launch == launch_case::reject_replay) {
        CHECK(result.err_.contains("negative preflight"));
        CHECK_FALSE(std::filesystem::exists(evidence / "launch-approval.json"));
      } else {
        CHECK(result.err_.contains("could not be verified as idle"));
        auto preflight_file = std::ifstream{evidence / "preflight.json"};
        REQUIRE(preflight_file.good());
        auto const preflight_record =
            engine::json::document::parse(std::string{std::istreambuf_iterator<char>{preflight_file}, {}});
        REQUIRE(preflight_record);
        CHECK(preflight_record->at_key("profile")->get<std::string>().value() == profile);
        auto retained_submission = std::ifstream{evidence / "submission.json", std::ios::binary};
        REQUIRE(retained_submission.good());
        CHECK(std::string(std::istreambuf_iterator<char>{retained_submission}, {}) == *approved);
        auto approval_file = std::ifstream{evidence / "launch-approval.json"};
        REQUIRE(approval_file.good());
        auto const launch_record = engine::json::document::parse(std::string{std::istreambuf_iterator<char>{approval_file}, {}});
        REQUIRE(launch_record.has_value());
        CHECK(launch_record->at_key("approved_cost_usd_cents")->get<std::uint64_t>().value() == 20);
        CHECK(launch_record->at_key("submission_sha256")->get<std::string>().value() == engine::crypto::sha256_hex(*approved));
      }
    }
    return;
  }
#endif
  auto const result = run_app(ungated(centurion::host::runtime_options(":memory:", nullptr)),
                              {"colours", "preflight", candidate_path.string(), evidence.string(), "--sha256",
                               engine::crypto::sha256_hex(*approved), "--profile", std::string{profile}});
  INFO(result.err_);
  if (corrupt) {
    CHECK(result.code_ == 2);
    CHECK(result.err_.contains("approved SHA-256"));
    CHECK_FALSE(std::filesystem::exists(evidence));
  } else if (!failed_check.empty()) {
    CHECK(result.code_ == 1);
    CHECK(result.err_.contains(failed_check));
  } else {
    REQUIRE(result.code_ == 0);
    auto const report = engine::json::document::parse(result.out_);
    REQUIRE(report.has_value());
    CHECK(report->at_key("mode")->get<std::string>().value() == "replay");
    CHECK(report->at_key("status")->get<std::string>().value() == "passed");
    CHECK(report->at_key("positive_run_id")->get<std::string>().value() !=
          report->at_key("negative_run_id")->get<std::string>().value());
    CHECK(std::filesystem::is_regular_file(evidence / "positive.db"));
    CHECK(std::filesystem::is_regular_file(evidence / "negative.db"));
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// The agent activity `centurion.agent@1` over the `agent.run` capability, through the general command tree
// with a fake `claude`. No model is called.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

namespace cap = centurion::engine::capability;

auto write_file(std::filesystem::path const& path, std::string_view text) -> void {
  std::filesystem::create_directories(path.parent_path());
  auto out = std::ofstream{path, std::ios::binary};
  out << text;
  REQUIRE(out.good());
}

auto run_shell(std::string const& command) -> int {
  return std::system(command.c_str());
}

// How often `claude` was launched: the fake appends one `call` line to its log per launch.
auto launches(std::filesystem::path const& log) -> std::size_t {
  auto in    = std::ifstream{log};
  auto line  = std::string{};
  auto count = std::size_t{};
  while (std::getline(in, line)) {
    count += line == "call" ? 1U : 0U;
  }
  return count;
}

auto log_lines(std::filesystem::path const& log, std::string_view prefix) -> std::vector<std::string> {
  auto in   = std::ifstream{log};
  auto line = std::string{};
  auto out  = std::vector<std::string>{};
  while (std::getline(in, line)) {
    if (line.starts_with(prefix)) {
      out.push_back(line.substr(prefix.size()));
    }
  }
  return out;
}

// `test.flaky`: fails, retryable, on its first call, then answers `{}`.
class flaky_capability final : public cap::capability {
  cap::capability_descriptor _descriptor{.name_                 = "test.flaky",
                                         .version_              = 1,
                                         .input_schema_digest_  = "in",
                                         .output_schema_digest_ = "out",
                                         .limits_schema_digest_ = "limits",
                                         .default_              = cap::call_default::run_again,
                                         .implementation_       = "test"};
  std::atomic_int            _calls{};

public:
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }
  auto call(cap::capability_context, engine::json::value, engine::json::value)
      -> engine::async::task<cap::call_outcome> override {
    if (_calls++ == 0) {
      co_return std::unexpected(cap::capability_failure{.code_ = "busy", .message_ = "try again", .retryable_ = true});
    }
    co_return cap::capability_result{.value_    = engine::json::document::parse("{}").value(),
                                     .recorded_ = engine::json::document::parse("{}").value()};
  }
};

// `agent.run` that crashes after the real call finishes: its first call launches the fake and then throws, so the call
// is recorded `started` and never settled, as a process death between the launch and the record would leave it.
class crash_after_launch final : public cap::capability {
  std::shared_ptr<cap::capability> _real;
  std::atomic_int                  _calls{};

public:
  explicit crash_after_launch(std::shared_ptr<cap::capability> real) : _real(std::move(real)) {
  }
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _real->descriptor();
  }
  auto call(cap::capability_context context, engine::json::value input, engine::json::value limits)
      -> engine::async::task<cap::call_outcome> override {
    auto done = co_await _real->call(std::move(context), input, limits);
    if (_calls++ == 0) {
      throw std::runtime_error("the process died after the launch");
    }
    co_return done;
  }
};

// A repository, bundles, a fake claude and Centurion's registry with the agent activity, as the binary builds them.
struct agent_bench {
  scratch                                      space_;
  std::filesystem::path                        repository_;
  std::filesystem::path                        bundles_   = space_.path_ / "bundles";
  std::filesystem::path                        log_       = space_.path_ / "fake.log";
  std::filesystem::path                        codex_log_ = space_.path_ / "fake-codex.log";
  engine::async::thread_executor               executor_;
  std::shared_ptr<engine::extension::registry> registry_;
  engine::runtime::runtime_options             base_;

  agent_bench() {
    auto error  = std::error_code{};
    repository_ = std::filesystem::canonical(space_.path_, error) / "repo";
    REQUIRE(std::filesystem::create_directories(repository_));
    write_file(repository_ / "NOTES.md", "The colour of the sky in this repo is teal.\n");
    REQUIRE(run_shell("git init -q -b main '" + repository_.string() + "' && git -C '" + repository_.string() +
                      "' add -A && git -C '" + repository_.string() +
                      "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m init") == 0);
    auto made = centurion::host::make_extensions(executor_);
    REQUIRE(made.has_value());
    registry_ = std::move(*made);
    REQUIRE(centurion::host::add_agent_activity(*registry_).has_value());
    REQUIRE(centurion::host::add_workspace_activity(*registry_).has_value());
    REQUIRE(centurion::host::add_store_activity(*registry_).has_value());
    REQUIRE(centurion::host::add_store_read_activity(*registry_).has_value());
    REQUIRE(centurion::host::add_store_document_activity(*registry_).has_value());
    base_ = ungated(centurion::host::runtime_options(space_.path_ / "centurion.db", registry_, settings()));
  }

  auto settings() const -> centurion::capabilities::agent_run::options {
    auto out    = centurion::capabilities::agent_run::options{};
    out.claude_ = CENTURION_FAKE_CLAUDE;
    // A process the host selects when a call ends must be one the test recorded; any other fails the test.
    out.end_process_ = centurion::capabilities::call_processes::signal_only_recorded(
        space_.path_ / "pids", std::chrono::system_clock::now(),
        [](int pid) { FAIL_CHECK("the host selected a process the test did not record: " << pid); });
    out.codex_          = CENTURION_FAKE_CODEX;
    out.worktrees_root_ = space_.path_ / "state" / "worktrees";
    out.evidence_root_  = space_.path_ / "state" / "evidence";
    out.environment_    = {{"FAKE_CLAUDE_LOG", log_.string()},
                           {"FAKE_CODEX_LOG", codex_log_.string()},
                           {"FAKE_CODEX_STATE", (space_.path_ / "codex-state").string()}};
    return out;
  }

  auto limits(std::string_view models = R"(["haiku"])", std::string_view tools = R"(["Read","Grep","Glob"])") const
      -> std::string {
    return R"({"repository":")" + repository_.string() + R"(","vendors":["claude"],"models":)" + std::string{models} +
           R"(,"efforts":["low"],"tools":)" + std::string{tools} + R"(,"max_budget_usd":0.5,"max_deadline_ms":120000})";
  }

  auto grants(std::string_view extra = "") const -> std::string {
    return R"([{"capability":"agent.run","limits":)" + limits() + "}" + std::string{extra} + "]";
  }

  // Writes a bundle named `name`. `granted` is its manifest's `needs` array, or empty for none.
  auto bundle(std::string const& name, std::string_view main, std::string const& granted,
              std::string_view children =
                  R"("agent-ask@1","codex-call@1","mixed-call@1","centurion-agent-call@5","centurion-agent-call@6")") const
      -> void {
    write_file(
        bundles_ / name / "bundle.json",
        R"({"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{"required":{}},"options":{},"steps":[],"gates":[],"children":[)" +
            std::string{children} + R"(],"effects":{"writes":[],"never":[]},"slots":[],"pools":{},"name":")" + name +
            R"(","version":1,"entry":"main.lua","lua_version":"5.5","engine_version":"lua-5.5-v7",)"
            R"("input_contract":{"schema_version":1,"additional_properties":true,"required":{"prompt":"string"}},)"
            R"("authorized_principals":["local"])" +
            (R"(,"needs":)" + (granted.empty() ? std::string{"[]"} : granted)) + "}");
    write_file(bundles_ / name / "main.lua", main);
  }

  // One agent call from the input's prompt, optionally with a schema and another model; the workflow completes with the
  // activity's whole result.
  static constexpr std::string_view ask = R"lua(
local input = json.decode(workflow.input())
local request = { vendor = "claude", model = input.model or "haiku", effort = "low", max_budget_usd = 0.2,
                  deadline_ms = 120000, prompt = input.prompt }
if input.schema then
  request.schema = { type = "object", properties = { colour = { type = "string" } } }
end
local reply = workflow.activity("ask", "centurion.agent@1", json.encode(request),
  { attempt_timeout_ms = 180000, retry = { max_attempts = 3, initial_ms = 10, jitter = false } })
return workflow.complete(reply)
)lua";

  auto install() const -> void {
    auto const installed = cli({"bundle", "install", bundles_.string()});
    INFO(installed.out_ << installed.err_);
    REQUIRE(installed.code_ == 0);
  }

  auto cli(std::vector<std::string> words) const -> outcome {
    words.insert(words.begin(), {"--database", base_.database_.path_});
    return run_app(base_, std::move(words));
  }

  auto start(std::string const& name, std::string const& input) const -> outcome {
    return cli({"--json", "run", "start", name, "--input", input, "--wait", "--timeout", "60", "--local"});
  }

  auto script(std::string_view source, std::string const& grants) const -> outcome {
    auto const file = space_.path_ / "script.lua";
    write_file(file, source);
    return cli({"--json", "script", "run", file.string(), "--engine-version", "lua-5.5-v7", "--input", R"({"prompt":"ok-text"})",
                "--grants", grants, "--wait", "--timeout", "60", "--local"});
  }
};

auto parsed(outcome const& ran) -> engine::json::document {
  INFO(ran.out_ << ran.err_);
  auto result = engine::json::document::parse(ran.out_);
  REQUIRE(result.has_value());
  return std::move(*result);
}

} // namespace

TEST_CASE("an agent call from an installed bundle runs claude in a worktree and returns its schema answer to Lua",
          "[centurion][agent]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  bench.bundle("agent-ask", agent_bench::ask, bench.grants());
  bench.install();
  auto const ran = bench.start("agent-ask", R"({"prompt":"ok-schema","schema":true})");
  auto const doc = parsed(ran);
  REQUIRE(ran.code_ == 0);
  CHECK(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/outcome") == "completed");
  CHECK(text_field(doc, "/result/structured/colour") == "teal");
  CHECK(text_field(doc, "/result/implementation") == "agent.run/claude-headless@1");
  CHECK(text_field(doc, "/result/workspace/path").ends_with(text_field(doc, "/id")));
  CHECK(launches(bench.log_) == 1);

  // The structured answer is the same value after the trip through Lua: empty arrays and objects stay what they were.
  CHECK(ran.out_.contains(R"("tags":[])"));
  CHECK(ran.out_.contains(R"("nested":{})"));
  CHECK_FALSE(ran.out_.contains("credential_expires_at"));
  CHECK_FALSE(ran.out_.contains("raw result text"));

  // The effect log has one agent.run call, a once call.
  auto const effects = bench.cli({"--json", "run", "effects", text_field(doc, "/id")});
  INFO(effects.out_ << effects.err_);
  REQUIRE(effects.code_ == 0);
  CHECK(effects.out_.contains(R"("capability":"agent.run")"));
  CHECK(effects.out_.contains(R"("rule":"once")"));
  CHECK(effects.out_.contains(R"("implementation":"agent.run/claude-headless@1")"));
  CHECK(effects.out_.contains(R"("state":"finished")"));

  // Replay re-evaluates the workflow against its history and launches nothing.
  auto const replayed = bench.cli({"--json", "run", "replay", text_field(doc, "/id")});
  INFO(replayed.out_ << replayed.err_);
  REQUIRE(replayed.code_ == 0);
  CHECK(replayed.out_.contains(R"("verdict":"consistent")"));
  CHECK(launches(bench.log_) == 1);
#endif
}

// `centurion.agent@2` beside `@1` over the one capability: a version 1
// grant is normalized and admits a version 2 Claude call, which reports version 2's result; a version 2 grant names
// both vendors, and a Claude call asks for commands only under a grant that has them.
TEST_CASE("centurion.agent@2 runs a Claude call under a version 1 grant and reports version 2's result",
          "[centurion][agent][v2]") {
#ifdef CENTURION_IMPULSOR_SESSION
  static constexpr std::string_view ask_v2 = R"lua(
local input = json.decode(workflow.input())
local request = { vendor = input.vendor or "claude", model = input.model or "haiku", effort = "low",
                  deadline_ms = 120000, prompt = input.prompt }
if request.vendor == "claude" then request.max_budget_usd = 0.2 end
if input.commands then request.commands = true end
local reply = workflow.activity("ask", "centurion.agent@2", json.encode(request),
  { attempt_timeout_ms = 180000, retry = { max_attempts = 1 } })
return workflow.complete(reply)
)lua";
  auto                              bench  = agent_bench{};
  bench.bundle("agent-ask-v1", agent_bench::ask, bench.grants());
  bench.bundle("agent-ask-v2", ask_v2, bench.grants());
  auto const both =
      R"([{"capability":"agent.run","limits":{"repository":")" + bench.repository_.string() +
      R"(","vendors":["claude","codex"],"models":{"claude":["haiku"],"codex":["gpt-6.2-astra"]},)"
      R"("efforts":{"claude":["low"],"codex":["low"]},"tools":["Read","Grep","Glob"],"max_budget_usd":0.5,)"
      R"("max_deadline_ms":120000,"commands":{"claude":{"prefixes":[["make","test"]]},"codex":{"any_in_sandbox":true}}}}])";
  bench.bundle("agent-ask-both", ask_v2, both);
  bench.install();

  SECTION("a Claude call under a version 1 grant") {
    auto const ran = bench.start("agent-ask-v2", R"({"prompt":"ok-text"})");
    auto const doc = parsed(ran);
    REQUIRE(ran.code_ == 0);
    CHECK(text_field(doc, "/result/outcome") == "completed");
    CHECK(text_field(doc, "/result/vendor") == "claude");
    CHECK(text_field(doc, "/result/implementation") == "agent.run/claude-headless@2");
    CHECK(ran.out_.contains(R"("commands":[])"));
    CHECK(ran.out_.contains(R"("commands_truncated":false)"));
    CHECK(launches(bench.log_) == 1);
    // The fake saw version 1's argv: no Bash, and no `contract` reached the vendor.
    auto const args = log_lines(bench.log_, "arg=");
    CHECK(std::ranges::find(args, "--max-budget-usd") != args.end());
    for (auto const& arg : args) {
      CHECK_FALSE(arg.contains("Bash"));
      CHECK_FALSE(arg.contains("contract"));
    }
  }
  SECTION("a version 1 call in the same build keeps version 1's result") {
    auto const ran = bench.start("agent-ask-v1", R"({"prompt":"ok-text"})");
    auto const doc = parsed(ran);
    REQUIRE(ran.code_ == 0);
    CHECK(text_field(doc, "/result/implementation") == "agent.run/claude-headless@1");
    CHECK_FALSE(ran.out_.contains("commands"));
  }
  SECTION("a Claude call under a grant that names both vendors") {
    auto const ran = bench.start("agent-ask-both", R"({"prompt":"ok-text"})");
    auto const doc = parsed(ran);
    REQUIRE(ran.code_ == 0);
    CHECK(text_field(doc, "/result/implementation") == "agent.run/claude-headless@2");
  }
  SECTION("a Codex call under a version 1 grant is refused before launch") {
    auto const ran = bench.start("agent-ask-v2", R"({"prompt":"ok-text","vendor":"codex","model":"gpt-6.2-astra"})");
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ != 0);
    CHECK(ran.out_.contains("agent_input_refused"));
    CHECK_FALSE(std::filesystem::exists(bench.log_));
    CHECK_FALSE(std::filesystem::exists(bench.codex_log_));
  }
  SECTION("a Codex call under a grant that names both vendors runs the Codex runner") {
    auto const ran = bench.start("agent-ask-both", R"({"prompt":"ok-text","vendor":"codex","model":"gpt-6.2-astra"})");
    auto const doc = parsed(ran);
    REQUIRE(ran.code_ == 0);
    CHECK(text_field(doc, "/result/outcome") == "completed");
    CHECK(text_field(doc, "/result/vendor") == "codex");
    CHECK(text_field(doc, "/result/implementation") == "agent.run/codex-exec@1");
    CHECK(text_field(doc, "/result/answer") == "the answer");
    CHECK_FALSE(ran.out_.contains("cost_usd"));
    CHECK(launches(bench.codex_log_) == 1);
    CHECK_FALSE(std::filesystem::exists(bench.log_));
  }
  SECTION("a Claude call with commands runs the version 2 runner and records its commands") {
    auto const ran = bench.start("agent-ask-both", R"({"prompt":"stream-commands","commands":true})");
    auto const doc = parsed(ran);
    REQUIRE(ran.code_ == 0);
    CHECK(text_field(doc, "/result/outcome") == "completed");
    CHECK(text_field(doc, "/result/implementation") == "agent.run/claude-headless@2");
    CHECK(text_field(doc, "/result/commands/2/status") == "denied");
    CHECK(text_field(doc, "/result/stream").ends_with(".jsonl"));
    CHECK(launches(bench.log_) == 1);
    auto const args = log_lines(bench.log_, "arg=");
    CHECK(std::ranges::find(args, "stream-json") != args.end());
    CHECK(std::ranges::find(args, "Read,Grep,Glob,Bash") != args.end());
  }
  SECTION("a Claude call with commands under a grant without them is refused before launch") {
    auto const ran = bench.start("agent-ask-v2", R"({"prompt":"stream-commands","commands":true})");
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ != 0);
    CHECK(ran.out_.contains("agent_input_refused"));
    CHECK_FALSE(std::filesystem::exists(bench.log_));
  }
#endif
}

// A mixed run: in one run a Claude call with commands writes a file and runs `make test`, and a
// Codex call returns structured findings; the run's history names both vendors. A `parallel` of two items, one per
// vendor, completes with both. The same bundle under a grant that lists only Claude fails the Codex call
// `agent_input_refused`, and the fake codex records no launch.
TEST_CASE("one run calls Claude with commands and Codex for a review", "[centurion][agent][mixed]") {
#ifdef CENTURION_IMPULSOR_SESSION
  static constexpr std::string_view mixed = R"lua(
local build = json.decode(workflow.activity("build", "centurion.agent@2", json.encode({
  vendor = "claude", model = "haiku", effort = "low", max_budget_usd = 0.2, deadline_ms = 120000,
  tools = { "Read", "Edit" }, commands = true, prompt = "stream-build",
}), { attempt_timeout_ms = 180000, retry = { max_attempts = 1 } }))
local body, failure = workflow.try_activity("review", "centurion.agent@2", json.encode({
  vendor = "codex", model = "gpt-6.2-astra", effort = "low", deadline_ms = 120000, prompt = "ok-schema",
  schema = { type = "object", properties = { verdict = { type = "string" } }, required = { "verdict" },
             additionalProperties = false },
}), { attempt_timeout_ms = 180000, retry = { max_attempts = 1 } })
local review = body and json.decode(body) or { outcome = json.decode(failure).code }
return workflow.complete(json.encode({ build = build.outcome, vendor = build.vendor, commands = build.commands,
                                       review = review.outcome, review_vendor = review.vendor,
                                       verdict = review.structured and review.structured.verdict }))
)lua";
  static constexpr std::string_view child = R"lua(
local body, failure = workflow.try_activity("call", "centurion.agent@2", workflow.input(),
  { attempt_timeout_ms = 180000, retry = { max_attempts = 1 } })
if body == nil then
  return workflow.fail(failure)
end
return workflow.complete(body)
)lua";
  static constexpr std::string_view pair  = R"lua(
local claude = json.encode({ vendor = "claude", model = "haiku", effort = "low", max_budget_usd = 0.2,
                             deadline_ms = 120000, prompt = "ok-text" })
local codex = json.encode({ vendor = "codex", model = "gpt-6.2-astra", effort = "low", deadline_ms = 120000,
                            prompt = "ok-text" })
workflow.children("pair", {
  workflow = "mixed-call@1", concurrency = 2, on_failure = "collect_all", grants = { "agent.run" },
  items = { { key = "claude", input = claude }, { key = "codex", input = codex } },
})
local out = {}
for _, key in ipairs({ "claude", "codex" }) do
  local status, body = workflow.child_result("pair", key)
  out[key] = status == "completed" and json.decode(body).vendor or status
end
return workflow.complete(json.encode(out))
)lua";
  auto                              bench = agent_bench{};
  auto const                        grant = [&bench](std::string_view vendors, std::string_view models, std::string_view efforts,
                                                     std::string_view commands) {
    return R"([{"capability":"agent.run","limits":{"repository":")" + bench.repository_.string() + R"(","vendors":)" +
           std::string{vendors} + R"(,"models":)" + std::string{models} + R"(,"efforts":)" + std::string{efforts} +
           R"(,"tools":["Read","Grep","Glob","Edit"],"max_budget_usd":0.5,"max_deadline_ms":120000,"commands":)" +
           std::string{commands} + "}}]";
  };
  auto const both = grant(R"(["claude","codex"])", R"({"claude":["haiku"],"codex":["gpt-6.2-astra"]})",
                          R"({"claude":["low"],"codex":["low"]})", R"({"claude":{"prefixes":[["make","test"]]}})");
  auto const claude_only =
      grant(R"(["claude"])", R"({"claude":["haiku"]})", R"({"claude":["low"]})", R"({"claude":{"prefixes":[["make","test"]]}})");
  bench.bundle("mixed", mixed, both);
  bench.bundle("mixed-claude-only", mixed, claude_only);
  bench.bundle("mixed-call", child, both);
  bench.bundle("mixed-pair", pair, both);
  bench.install();

  SECTION("Claude builds and runs make test, Codex reviews, in one run") {
    auto const ran = bench.start("mixed", R"({"prompt":"x"})");
    auto const doc = parsed(ran);
    REQUIRE(ran.code_ == 0);
    CHECK(text_field(doc, "/status") == "completed");
    CHECK(ran.out_.contains(R"("build":"completed")"));
    CHECK(ran.out_.contains(R"("review":"completed")"));
    CHECK(ran.out_.contains(R"("verdict":"clean")"));
    CHECK(ran.out_.contains(R"("command":"make test")"));
    // The Claude call wrote its file in the run's worktree.
    auto const worktree = bench.space_.path_ / "state" / "worktrees" / text_field(doc, "/id");
    CHECK(std::filesystem::exists(worktree / "BUILT.txt"));
    CHECK(launches(bench.log_) == 1);
    CHECK(launches(bench.codex_log_) == 1);
    // Both calls are `model_calls` rows of the run, one for each vendor, and `run metrics` reports both.
    auto const metrics = bench.cli({"--json", "run", "metrics", text_field(doc, "/id")});
    INFO(metrics.out_ << metrics.err_);
    REQUIRE(metrics.code_ == 0);
    CHECK(metrics.out_.contains(R"("vendor":"claude")"));
    CHECK(metrics.out_.contains(R"("vendor":"codex")"));
    CHECK(metrics.out_.contains(R"("total":{"calls":2,)"));
    // The run's history shows both vendors on the two calls.
    auto const history = bench.cli({"--json", "run", "history", text_field(doc, "/id")});
    INFO(history.out_ << history.err_);
    REQUIRE(history.code_ == 0);
    auto const names = [&history](std::string_view vendor) {
      return history.out_.contains(std::format(R"("vendor":"{}")", vendor)) ||
             history.out_.contains(std::format(R"(\"vendor\":\"{}\")", vendor));
    };
    CHECK(names("claude"));
    CHECK(names("codex"));
  }
  SECTION("a parallel of two items, one per vendor, completes with both") {
    auto const ran = bench.start("mixed-pair", R"({"prompt":"x"})");
    auto const doc = parsed(ran);
    REQUIRE(ran.code_ == 0);
    CHECK(text_field(doc, "/status") == "completed");
    CHECK(ran.out_.contains(R"("claude":"claude")"));
    CHECK(ran.out_.contains(R"("codex":"codex")"));
    CHECK(launches(bench.log_) == 1);
    CHECK(launches(bench.codex_log_) == 1);
  }
  SECTION("under a grant that lists only Claude the Codex call is refused and codex never launches") {
    auto const ran = bench.start("mixed-claude-only", R"({"prompt":"x"})");
    auto const doc = parsed(ran);
    REQUIRE(ran.code_ == 0);
    CHECK(ran.out_.contains(R"("build":"completed")"));
    CHECK(ran.out_.contains(R"("review":"agent_input_refused")"));
    CHECK(launches(bench.log_) == 1);
    CHECK_FALSE(std::filesystem::exists(bench.codex_log_));
  }
#endif
}

// The per-run Codex token ceiling: the tokens of a root run's finished Codex calls
// are read from Centurion's store before each Codex launch, and a call is refused once they reach the grant's
// `max_run_tokens.codex`. Each fake call reports 600 tokens (500 input, 200 of them cached, and 100 output).
TEST_CASE("a run's Codex calls stop at the grant's token ceiling", "[centurion][agent][codex]") {
#ifdef CENTURION_IMPULSOR_SESSION
  static constexpr std::string_view three = R"lua(
local outcomes = {}
for index = 1, 3 do
  local request = { vendor = "codex", model = "gpt-6.2-astra", effort = "low", deadline_ms = 120000, prompt = "usage-600" }
  local body, failure = workflow.try_activity("ask-" .. index, "centurion.agent@2", json.encode(request),
    { attempt_timeout_ms = 180000, retry = { max_attempts = 1 } })
  outcomes[index] = body and json.decode(body).outcome or json.decode(failure).code
end
return workflow.complete(json.encode({ outcomes = outcomes }))
)lua";
  static constexpr std::string_view child = R"lua(
local body, failure = workflow.try_activity("call", "centurion.agent@2", workflow.input(),
  { attempt_timeout_ms = 180000, retry = { max_attempts = 1 } })
if body == nil then
  return workflow.fail(failure)
end
return workflow.complete(body)
)lua";
  static constexpr std::string_view pair  = R"lua(
local request = json.encode({ vendor = "codex", model = "gpt-6.2-astra", effort = "low", deadline_ms = 120000,
                              prompt = "pair" })
workflow.children("pair", {
  workflow = "codex-call@1", concurrency = 2, on_failure = "collect_all", grants = { "agent.run" },
  items = { { key = "one", input = request }, { key = "two", input = request } },
})
local outcomes = {}
for _, key in ipairs({ "one", "two" }) do
  local status, body = workflow.child_result("pair", key)
  outcomes[#outcomes + 1] = status == "completed" and json.decode(body).outcome or status
end
local after = json.encode({ vendor = "codex", model = "gpt-6.2-astra", effort = "low", deadline_ms = 120000,
                            prompt = "usage-600" })
local body, failure = workflow.try_activity("after", "centurion.agent@2", after,
  { attempt_timeout_ms = 180000, retry = { max_attempts = 1 } })
outcomes[#outcomes + 1] = body and json.decode(body).outcome or json.decode(failure).code
return workflow.complete(json.encode({ outcomes = outcomes }))
)lua";
  auto                              bench = agent_bench{};
  auto const                        grant = [&bench](std::string_view tokens) {
    return R"([{"capability":"agent.run","limits":{"repository":")" + bench.repository_.string() +
           R"(","vendors":["codex"],"models":{"codex":["gpt-6.2-astra"]},"efforts":{"codex":["low"]},)"
           R"("tools":["Read","Grep","Glob"],"max_deadline_ms":120000)" +
           std::string{tokens} + "}}]";
  };
  bench.bundle("codex-three", three, grant(R"(,"max_run_tokens":{"codex":1000})"));
  bench.bundle("codex-unbounded", three, grant(""));
  bench.bundle("codex-call", child, grant(R"(,"max_run_tokens":{"codex":1000})"));
  bench.bundle("codex-pair", pair, grant(R"(,"max_run_tokens":{"codex":1000})"));
  bench.install();

  SECTION("the second call launches at 600 tokens and the third is refused before launch") {
    auto const ran = bench.start("codex-three", R"({"prompt":"x"})");
    auto const doc = parsed(ran);
    REQUIRE(ran.code_ == 0);
    CHECK(ran.out_.contains(R"(["completed","completed","agent_input_refused"])"));
    CHECK(launches(bench.codex_log_) == 2);
    // The counts live in Centurion's store, beside the engine's database, never in engine history: a fresh connection,
    // as a restarted host would open, reads the two finished calls.
    auto store = centurion::store::open_reader(centurion::store::environment_location(bench.base_.database_.path_).value(),
                                               centurion::store::identity_of(bench.base_.database_.path_));
    REQUIRE(store.has_value());
    REQUIRE(store->has_value());
    CHECK(centurion::store::codex_tokens((*store)->connection_, text_field(doc, "/id")) == std::uint64_t{1200});
    // Each finished call is also a `model_calls` row; the third, refused before it launched, is none.
    auto rows = centurion::store::model_calls((*store)->connection_, text_field(doc, "/id"));
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 2);
    for (auto const& row : *rows) {
      CHECK(row.kind_ == "agent");
      CHECK(row.vendor_ == "codex");
      CHECK(row.outcome_ == "completed");
      CHECK(row.billing_ == "codex_list_price_estimate");
      // 300 uncached at 8.00, 200 cached at 0.40 and 100 output at 40.00 per million tokens.
      CHECK(row.cost_usd_.value_or(0.0) == Catch::Approx(0.00648));
      CHECK(row.input_tokens_ == 500);
      CHECK(row.output_tokens_ == 100);
    }
    CHECK((*rows)[0].attempt_id_ != (*rows)[1].attempt_id_);
  }
  SECTION("without a ceiling every call launches") {
    auto const ran = bench.start("codex-unbounded", R"({"prompt":"x"})");
    REQUIRE(ran.code_ == 0);
    CHECK(ran.out_.contains(R"(["completed","completed","completed"])"));
    CHECK(launches(bench.codex_log_) == 3);
  }
  SECTION("two calls launched while the sum is 0 both run, and the next is refused") {
    auto const ran = bench.start("codex-pair", R"({"prompt":"x"})");
    auto const doc = parsed(ran);
    REQUIRE(ran.code_ == 0);
    CHECK(ran.out_.contains(R"(["completed","completed","agent_input_refused"])"));
    CHECK(launches(bench.codex_log_) == 2);
  }
#endif
}

// The authoring plugin's example, with its repository placeholder replaced as its reader would: it installs and
// completes against the fake claude, so the guidance's commands are run, not only written.
TEST_CASE("the agent-answer example installs and completes with the fake claude", "[centurion][agent][example]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};

  auto const source      = std::filesystem::path{CENTURION_EXAMPLES} / "agent-answer";
  auto const destination = bench.bundles_ / "agent-answer";
  std::filesystem::create_directories(destination);
  std::filesystem::copy_file(source / "main.lua", destination / "main.lua");
  auto manifest = std::string{};
  {
    auto in = std::ifstream{source / "bundle.json", std::ios::binary};
    manifest.assign(std::istreambuf_iterator<char>{in}, {});
  }
  constexpr auto placeholder = std::string_view{"/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH"};
  auto const     at          = manifest.find(placeholder);
  REQUIRE(at != std::string::npos);
  manifest.replace(at, placeholder.size(), bench.repository_.string());
  write_file(destination / "bundle.json", manifest);

  bench.install();
  auto const ran = bench.start("example-agent-answer", R"({"question":"ok-summary"})");
  auto const doc = parsed(ran);
  REQUIRE(ran.code_ == 0);
  CHECK(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/summary") == "The repository holds one notes file about a teal sky.");
  CHECK(launches(bench.log_) == 1);

  // The call was read-only: the default tools, and no write tool in the argument vector.
  auto const args = log_lines(bench.log_, "arg=");
  CHECK(std::ranges::contains(args, "Read,Grep,Glob"));
  CHECK_FALSE(std::ranges::contains(args, "Edit"));
#endif
}

// The review example: parallel reviewers, each a child run of the library's agent-call bundle, then one
// verify call. It installs with the child bundle and completes against the fake claude; the marker in the focus reaches
// every reviewer prompt, and a finding's title carries the verify marker. A focus without the marker makes every
// reviewer's outcome invalid_stdout, a value: every slot is nil and the example ends the run with wf.fail.
TEST_CASE("the review example fans out child reviewers and verifies through the fake claude",
          "[centurion][agent][example][library]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};

  auto const example = std::filesystem::path{CENTURION_EXAMPLES} / "review";
  auto const review  = bench.bundles_ / "review";
  std::filesystem::create_directories(review);
  std::filesystem::copy_file(example / "main.lua", review / "main.lua");
  auto manifest = std::string{};
  {
    auto in = std::ifstream{example / "bundle.json", std::ios::binary};
    manifest.assign(std::istreambuf_iterator<char>{in}, {});
  }
  constexpr auto placeholder = std::string_view{"/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH"};
  auto const     at          = manifest.find(placeholder);
  REQUIRE(at != std::string::npos);
  manifest.replace(at, placeholder.size(), bench.repository_.string());
  // A second grant, so the children's narrowing to agent.run shows.
  constexpr auto opening = std::string_view{R"("needs": [)"};
  auto const     where   = manifest.find(opening);
  REQUIRE(where != std::string::npos);
  manifest.insert(where + opening.size(), R"({"capability": "clock"},)");
  write_file(review / "bundle.json", manifest);

  // The child bundle the library's parallel runs, from the authoring plugin.
  auto const child = bench.bundles_ / "agent-call";
  std::filesystem::create_directories(child);
  for (auto const* file : {"bundle.json", "main.lua"}) {
    std::filesystem::copy_file(std::filesystem::path{CENTURION_AGENT_CALL} / file, child / file);
  }

  bench.install();
  auto const ran = bench.start("example-review", R"({"focus":"ok-findings"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(ran.code_ == 0);
  CHECK(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/phase") == "Verify");
  CHECK(ran.out_.contains(R"("reviewed":3)"));
  CHECK(ran.out_.contains(R"("done":true)"));
  // Three reviewers and one verify call, each one launch of the fake claude.
  CHECK(launches(bench.log_) == 4);
  // The history names the calls by deterministic keys: the phase number, the call kind and the call's sequence.
  auto const history = bench.cli({"--json", "run", "history", text_field(doc, "/id")});
  INFO(history.out_ << history.err_);
  REQUIRE(history.code_ == 0);
  CHECK(history.out_.contains(R"("command_key":"phase-1.parallel-1")"));
  CHECK(history.out_.contains(R"("command_key":"phase-2.agent-2")"));

  // The review bundle also holds a clock grant. Each child holds only the parent's agent.run grant, with its limits.
  auto host = engine::runtime::runtime::open(bench.base_);
  REQUIRE(host.has_value());
  auto const& store  = host->workflows();
  auto const  parent = store.grants(text_field(doc, "/id"));
  REQUIRE(parent.has_value());
  CHECK(parent->size() == 2);
  for (auto const* item : {"item-1", "item-2", "item-3"}) {
    CAPTURE(item);
    auto const held = store.grants(owned_child(store, text_field(doc, "/id"), "phase-1.parallel-1", item));
    REQUIRE(held.has_value());
    REQUIRE(held->size() == 1);
    CHECK(held->front().capability_ == "agent.run");
    CHECK(std::ranges::contains(*parent, held->front()));
  }

  // A focus without the marker: the reviewers' answers are unreadable, every slot is nil, and the example fails the run.
  auto const failed = bench.start("example-review", R"({"focus":"no marker here"})");
  INFO(failed.out_ << failed.err_);
  auto const failed_doc = parsed(failed);
  CHECK(text_field(failed_doc, "/status") == "failed");
  CHECK(text_field(failed_doc, "/error/code") == "no_review_completed");
#endif
}

// Installs the workflow-library test bundle on the bench, with its repository placeholder replaced, and the library's
// child bundle unless @p with_child is false.
auto install_library_test(agent_bench const& bench, bool with_child = true) -> void {
  auto const source = std::filesystem::path{CENTURION_WORKFLOW_LIBRARY};
  auto const test   = bench.bundles_ / "workflow-library";
  std::filesystem::create_directories(test);
  std::filesystem::copy_file(source / "main.lua", test / "main.lua");
  auto manifest = std::string{};
  {
    auto in = std::ifstream{source / "bundle.json", std::ios::binary};
    manifest.assign(std::istreambuf_iterator<char>{in}, {});
  }
  constexpr auto placeholder = std::string_view{"/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH"};
  auto const     at          = manifest.find(placeholder);
  REQUIRE(at != std::string::npos);
  manifest.replace(at, placeholder.size(), bench.repository_.string());
  write_file(test / "bundle.json", manifest);

  if (with_child) {
    auto const child = bench.bundles_ / "agent-call";
    std::filesystem::create_directories(child);
    for (auto const* file : {"bundle.json", "main.lua"}) {
      std::filesystem::copy_file(std::filesystem::path{CENTURION_AGENT_CALL} / file, child / file);
    }
  }
  bench.install();
}

// A thunk that raises must not leave the parallel guard set. The bundle catches the raise with pcall and then
// makes an ordinary agent call. The library resets its guard and re-raises the thunk's error, so the pcall sees the
// raise, the later call runs and the run completes.
TEST_CASE("a thunk that raises does not leave the parallel guard set", "[centurion][agent][library]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_library_test(bench);
  auto const ran = bench.start("workflow-library", R"({"mode":"guard-reset"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  CHECK(text_field(doc, "/status") == "completed");
  CHECK(ran.out_.contains(R"("parallel_raised":true)"));
  CHECK(ran.out_.contains(R"("answer":"the answer")"));
  CHECK(launches(bench.log_) == 1);
#endif
}

// An agent outcome that is not completed is a value: parallel leaves a nil slot and lists the
// item, and the run completes. The two other items are unaffected.
TEST_CASE("a parallel item whose outcome is not completed is a nil slot and a failure value", "[centurion][agent][library]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_library_test(bench);
  auto const ran = bench.start("workflow-library", R"({"mode":"partial"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(ran.out_.contains(R"("n":3)"));
  CHECK(ran.out_.contains(R"("compact":2)"));
  CHECK(ran.out_.contains(R"("first":"the answer")"));
  CHECK(ran.out_.contains(R"("second_is_nil":true)"));
  CHECK(ran.out_.contains(R"("failures":[{"index":2,"outcome":"schema_unmet")"));
  CHECK(launches(bench.log_) == 3);
#endif
}

// A workflow that sums the recorded cost replays the same spend: wf.agent returns the reply, and
// wf.parallel returns what each call cost, for every outcome.
TEST_CASE("wf.agent returns the reply and wf.parallel returns the recorded costs", "[centurion][agent][library]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_library_test(bench);
  auto const ran = bench.start("workflow-library", R"({"mode":"costs"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(ran.out_.contains(R"("answer":"the answer")"));
  CHECK(ran.out_.contains(R"("reply_outcome":"completed")"));
  CHECK(ran.out_.contains(R"("agent_cost":0.0055)"));
  CHECK(ran.out_.contains(R"("cost_n":2)"));
  CHECK(ran.out_.contains(R"("cost_first":0.0055)"));
  CHECK(ran.out_.contains(R"("cost_second":0.0055)"));
  CHECK(ran.out_.contains(R"("failures":1)"));
  CHECK(ran.out_.contains(R"("empty_n":0)"));
  CHECK(ran.out_.contains(R"("empty_total":0)"));
  CHECK(launches(bench.log_) == 3);
#endif
}

TEST_CASE("a sequential agent call whose outcome is not completed returns nil and the reply", "[centurion][agent][library]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_library_test(bench);
  auto const ran = bench.start("workflow-library", R"({"mode":"agent-value"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(ran.out_.contains(R"("answer_is_nil":true)"));
  CHECK(ran.out_.contains(R"("outcome":"schema_unmet")"));
  CHECK(launches(bench.log_) == 1);
#endif
}

// A library refusal ends the run through workflow.fail: the record carries the library's code, the log so far and the
// phase, and the fake claude is never launched.
TEST_CASE("a library refusal fails the run with its code and the log", "[centurion][agent][library]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_library_test(bench);
  auto const [mode, code] = GENERATE(table<std::string_view, std::string_view>({
      {"bad-option", "invalid_options"},
      {"agent-type", "unsupported_option"},
      {"in-thunk", "agent_in_thunk"},
  }));
  CAPTURE(mode, code);
  auto const ran = bench.start("workflow-library", R"({"mode":")" + std::string{mode} + R"("})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  CHECK(text_field(doc, "/status") == "failed");
  CHECK(text_field(doc, "/error/code") == code);
  CHECK(text_field(doc, "/error/logs/0") == "before the refusal");
  CHECK(text_field(doc, "/error/phase") == "start");
  CHECK(launches(bench.log_) == 0);
#endif
}

// A call the vendor refused a tool use is blocked: by default a value, nil and the reply, and the run goes on.
TEST_CASE("a blocked call returns nil and the reply by default", "[centurion][agent][library]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_library_test(bench);
  auto const ran = bench.start("workflow-library", R"({"mode":"refusal-default"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(ran.out_.contains(R"("answer_is_nil":true)"));
  CHECK(ran.out_.contains(R"("outcome":"blocked")"));
  CHECK_FALSE(ran.out_.contains(R"("refusals")"));
#endif
}

// With on_refusal = "return" a blocked call returns the vendor's answer with its refusals, as Claude Code goes on after
// a refused tool use; a parallel item does the same, and the run's result lists every refusal with its call.
TEST_CASE("on_refusal return gives the answer and lists the refusals in the run's result", "[centurion][agent][library]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_library_test(bench);
  auto const ran = bench.start("workflow-library", R"({"mode":"refusal-return"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(ran.out_.contains(R"("answer":"could not")"));
  CHECK(ran.out_.contains(R"("outcome":"blocked")"));
  // The bench's grant is version 1's, whose result names the tool alone; a version 2 grant adds the target.
  CHECK(ran.out_.contains(R"("refusals":[{"tool":"Bash"}])"));
  CHECK(ran.out_.contains(R"("parallel_first":"could not")"));
  CHECK(ran.out_.contains(R"("parallel_second":"the answer")"));
  CHECK(ran.out_.contains(R"("failures":0)"));
  CHECK(ran.out_.contains(R"("seen":2)"));
  // The run's own result: each refusal with the call that met it, and a log line for each.
  CHECK(ran.out_.contains(R"({"call":"phase-0.agent-1","tool":"Bash"})"));
  CHECK(ran.out_.contains(R"({"call":"phase-0.parallel-2.item-1","tool":"Bash"})"));
  CHECK(ran.out_.contains("call phase-0.agent-1 was refused Bash"));
  CHECK(launches(bench.log_) == 3);
  // The option is the library's: it never reaches the vendor.
  CHECK_FALSE(std::ranges::contains(log_lines(bench.log_, "arg="), "return"));
#endif
}

TEST_CASE("on_refusal takes fail or return", "[centurion][agent][library]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_library_test(bench);
  auto const ran = bench.start("workflow-library", R"({"mode":"refusal-bad"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  CHECK(text_field(doc, "/status") == "failed");
  CHECK(text_field(doc, "/error/code") == "invalid_options");
  CHECK(launches(bench.log_) == 0);
#endif
}

// label and phase are accepted, logged with the call's key, and never sent to the agent call.
TEST_CASE("label and phase are accepted and logged", "[centurion][agent][library]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_library_test(bench);
  auto const ran = bench.start("workflow-library", R"({"mode":"label-phase"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(ran.out_.contains("lone (Alpha)"));
  CHECK(ran.out_.contains("fanned (Beta)"));
  CHECK(launches(bench.log_) == 2);
  auto const args = log_lines(bench.log_, "arg=");
  CHECK_FALSE(std::ranges::contains(args, "lone"));
  CHECK_FALSE(std::ranges::contains(args, "Alpha"));
#endif
}

// A child that does not complete is an infrastructure failure: with the child bundle not installed the child run is
// refused, and parallel ends the run with parallel_child_failed, naming the status.
TEST_CASE("a parallel whose child bundle is not installed fails the run", "[centurion][agent][library]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_library_test(bench, false);
  auto const ran = bench.start("workflow-library", R"({"mode":"parallel-one"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  CHECK(text_field(doc, "/status") == "failed");
  CHECK(text_field(doc, "/error/code") == "parallel_child_failed");
  CHECK(text_field(doc, "/error/status") == "refused");
  CHECK(text_field(doc, "/error/error/code") == "not_found");
  CHECK(launches(bench.log_) == 0);
#endif
}

// The tree's 16 attempts: the 17th item is refused by the engine, so the run ends with
// parallel_child_failed whose error carries resource_exhausted, and the fake claude launched exactly 16 times. Which
// item fails depends on scheduling, so none is asserted.
TEST_CASE("a parallel of 17 items stops at the tree's 16 attempts", "[centurion][agent][library]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_library_test(bench);
  auto const ran = bench.start("workflow-library", R"({"mode":"ceiling"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  CHECK(text_field(doc, "/status") == "failed");
  CHECK(text_field(doc, "/error/code") == "parallel_child_failed");
  CHECK(text_field(doc, "/error/status") == "failed");
  CHECK(text_field(doc, "/error/error/code") == "resource_exhausted");
  CHECK(text_field(doc, "/error/error/ceiling") == "attempt_ceiling");
  CHECK(launches(bench.log_) == 16);
#endif
}

// ---------------------------------------------------------------------------------------------------------------------
// The library's vendors: `vendor` and `commands` options, wf.defaults,
// every call through `centurion.agent@2` and every parallel item a child run of `centurion-agent-call@5`.
// ---------------------------------------------------------------------------------------------------------------------

// Installs the workflow-vendors test bundle, whose grant names Claude and Codex, with its repository placeholder replaced,
// and the library's child bundle.
auto install_vendors_test(agent_bench const& bench) -> void {
  auto const source = std::filesystem::path{CENTURION_WORKFLOW_VENDORS};
  auto const test   = bench.bundles_ / "workflow-vendors";
  std::filesystem::create_directories(test);
  std::filesystem::copy_file(source / "main.lua", test / "main.lua");
  auto manifest = std::string{};
  {
    auto in = std::ifstream{source / "bundle.json", std::ios::binary};
    manifest.assign(std::istreambuf_iterator<char>{in}, {});
  }
  constexpr auto placeholder = std::string_view{"/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH"};
  auto const     at          = manifest.find(placeholder);
  REQUIRE(at != std::string::npos);
  manifest.replace(at, placeholder.size(), bench.repository_.string());
  write_file(test / "bundle.json", manifest);
  auto const child = bench.bundles_ / "agent-call";
  std::filesystem::create_directories(child);
  for (auto const* file : {"bundle.json", "main.lua"}) {
    std::filesystem::copy_file(std::filesystem::path{CENTURION_AGENT_CALL} / file, child / file);
  }
  bench.install();
}

// True when @p text names @p vendor as a JSON field, as it is or inside an encoded string.
auto names_vendor(std::string_view text, std::string_view vendor) -> bool {
  return text.contains(std::format(R"("vendor":"{}")", vendor)) || text.contains(std::format(R"(\"vendor\":\"{}\")", vendor));
}

// The worked example through the library. Claude builds with commands and runs `make test`, Codex reviews
// with a schema, in one run; the history shows both vendors and the version 2 activity, and the Codex reply has no cost.
TEST_CASE("the library runs the worked example: Claude builds and runs make test, Codex reviews",
          "[centurion][agent][library][mixed]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_vendors_test(bench);
  auto const ran = bench.start("workflow-vendors", R"({"mode":"worked-example"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/phase") == "Review");
  CHECK(text_field(doc, "/result/result/summary") == "built");
  CHECK(text_field(doc, "/result/result/verdict") == "clean");
  CHECK(text_field(doc, "/result/result/build_vendor") == "claude");
  CHECK(text_field(doc, "/result/result/review_vendor") == "codex");
  CHECK(text_field(doc, "/result/result/review_cost") == "absent");
  CHECK(text_field(doc, "/result/result/commands/0/command") == "make test");
  CHECK(text_field(doc, "/result/result/commands/0/status") == "ran");
  auto const worktree = bench.space_.path_ / "state" / "worktrees" / text_field(doc, "/id");
  CHECK(std::filesystem::exists(worktree / "BUILT.txt"));
  CHECK(launches(bench.log_) == 1);
  CHECK(launches(bench.codex_log_) == 1);
  // The Claude call got Bash under the grant's prefix; the Codex call got the model and effort it named.
  auto const claude_args = log_lines(bench.log_, "arg=");
  CHECK(std::ranges::contains(claude_args, "Read,Grep,Glob,Edit,Bash"));
  CHECK(std::ranges::contains(claude_args, "stream-json"));

  auto const history = bench.cli({"--json", "run", "history", text_field(doc, "/id")});
  INFO(history.out_ << history.err_);
  REQUIRE(history.code_ == 0);
  CHECK(names_vendor(history.out_, "claude"));
  CHECK(names_vendor(history.out_, "codex"));
  CHECK(history.out_.contains(R"("command_key":"phase-1.agent-1")"));
  CHECK(history.out_.contains(R"("command_key":"phase-2.agent-2")"));
  CHECK_FALSE(history.out_.contains("centurion.agent@1"));
  auto const effects = bench.cli({"--json", "run", "effects", text_field(doc, "/id")});
  INFO(effects.out_ << effects.err_);
  REQUIRE(effects.code_ == 0);
  CHECK(effects.out_.contains(R"("implementation":"agent.run/claude-headless@2")"));
  CHECK(effects.out_.contains(R"("implementation":"agent.run/codex-exec@1")"));

  // Replay re-evaluates the run against its history and launches neither vendor again.
  auto const replayed = bench.cli({"--json", "run", "replay", text_field(doc, "/id")});
  INFO(replayed.out_ << replayed.err_);
  REQUIRE(replayed.code_ == 0);
  CHECK(replayed.out_.contains(R"("verdict":"consistent")"));
  CHECK(launches(bench.log_) == 1);
  CHECK(launches(bench.codex_log_) == 1);
#endif
}

// The effect row's implementation column is what answered the call: the row of a Claude call says Claude's, the row of a
// Codex call says Codex's, and each equals the implementation its own result names.
TEST_CASE("an agent call's effect row names the implementation that answered it", "[centurion][agent][library][mixed]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_vendors_test(bench);
  auto const ran = bench.start("workflow-vendors", R"({"mode":"worked-example"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(text_field(doc, "/status") == "completed");
  auto const effects = bench.cli({"--json", "run", "effects", text_field(doc, "/id")});
  INFO(effects.out_ << effects.err_);
  REQUIRE(effects.code_ == 0);
  auto const rows = engine::json::document::parse(effects.out_);
  REQUIRE(rows.has_value());
  auto answered = std::vector<std::pair<std::string, std::string>>{};
  for (auto const row : rows->root().get_array().value()) {
    if (row.at_key("capability").value().get<std::string>().value() == "agent.run") {
      answered.emplace_back(row.at_key("implementation").value().get<std::string>().value(),
                            row.at_pointer("/output/implementation").value().get<std::string>().value());
    }
  }
  REQUIRE(answered.size() == 2);
  for (auto const& [row, result] : answered) {
    CHECK(row == result);
  }
  CHECK(std::ranges::contains(answered,
                              std::pair<std::string, std::string>{"agent.run/claude-headless@2", "agent.run/claude-headless@2"}));
  CHECK(std::ranges::contains(answered, std::pair<std::string, std::string>{"agent.run/codex-exec@1", "agent.run/codex-exec@1"}));
#endif
}

// A parallel's items may name either vendor: each is a child run of centurion-agent-call@5, and a Codex item's cost is 0.
TEST_CASE("a parallel of one Claude and one Codex item completes with both", "[centurion][agent][library][mixed]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_vendors_test(bench);
  auto const ran = bench.start("workflow-vendors", R"({"mode":"mixed-parallel"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(ran.out_.contains(R"("n":2)"));
  CHECK(ran.out_.contains(R"("failures":0)"));
  CHECK(ran.out_.contains(R"("codex_cost":0)"));
  CHECK(text_field(doc, "/result/result/second") == "the answer");
  CHECK(launches(bench.log_) == 1);
  CHECK(launches(bench.codex_log_) == 1);
  auto host = engine::runtime::runtime::open(bench.base_);
  REQUIRE(host.has_value());
  auto const& store = host->workflows();
  for (auto const& [item, implementation, vendor] :
       {std::tuple{"item-1", "agent.run/claude-headless@2", "claude"}, std::tuple{"item-2", "agent.run/codex-exec@1", "codex"}}) {
    CAPTURE(item);
    auto const child   = owned_child(store, text_field(doc, "/id"), "phase-0.parallel-1", item);
    auto const effects = bench.cli({"--json", "run", "effects", child});
    INFO(effects.out_ << effects.err_);
    REQUIRE(effects.code_ == 0);
    CHECK(effects.out_.contains(std::format(R"("implementation":"{}")", implementation)));
    // The child ran the library's version 2 child bundle, whose result names the vendor.
    auto const shown = bench.cli({"--json", "run", "show", child});
    INFO(shown.out_ << shown.err_);
    REQUIRE(shown.code_ == 0);
    CHECK(text_field(parsed(shown), "/result/vendor") == vendor);
  }
#endif
}

// wf.defaults sets the bundle's vendor and that vendor's model; a call on the other vendor gets that vendor's defaults.
TEST_CASE("wf.defaults applies to later calls, and a Claude call keeps Claude's defaults", "[centurion][agent][library]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_vendors_test(bench);
  auto const ran = bench.start("workflow-vendors", R"({"mode":"defaults"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/first") == "codex");
  CHECK(text_field(doc, "/result/result/second") == "claude");
  CHECK(ran.out_.contains(R"("answered":true)"));
  CHECK(launches(bench.codex_log_) == 1);
  CHECK(launches(bench.log_) == 1);
  // The Codex call ran the bundle's model, and the Claude call the library's default.
  CHECK(std::ranges::contains(log_lines(bench.codex_log_, "arg="), "gpt-6.2-astra"));
  CHECK(std::ranges::contains(log_lines(bench.log_, "arg="), "haiku"));
#endif
}

// The library's vendor refusals end the run through workflow.fail before any vendor is launched.
TEST_CASE("a vendor, commands or defaults refusal fails the run with its code and the log", "[centurion][agent][library]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_vendors_test(bench);
  auto const [mode, code] = GENERATE(table<std::string_view, std::string_view>({
      {"codex-no-model", "invalid_options"},
      {"codex-budget", "invalid_options"},
      {"bad-vendor", "invalid_options"},
      {"bad-commands", "invalid_options"},
      {"defaults-late", "invalid_defaults"},
      {"defaults-bad-key", "invalid_defaults"},
  }));
  CAPTURE(mode, code);
  auto const ran = bench.start("workflow-vendors", R"({"mode":")" + std::string{mode} + R"("})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  CHECK(text_field(doc, "/status") == "failed");
  CHECK(text_field(doc, "/error/code") == code);
  CHECK(text_field(doc, "/error/logs/0") == "before the refusal");
  CHECK(launches(bench.codex_log_) == 0);
  CHECK(launches(bench.log_) == (mode == "defaults-late" ? 1U : 0U));
#endif
}

// The review example's version 1 grant, as written, reinstalled against this library. Its calls go through
// centurion.agent@2 with vendor claude and complete; the same bundle with a Codex call added is refused, since its grant
// names no Codex, and codex is never launched.
TEST_CASE("a bundle with a version 1 grant calls centurion.agent@2 on Claude, and a Codex call is refused",
          "[centurion][agent][library][example]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto       bench    = agent_bench{};
  auto const example  = std::filesystem::path{CENTURION_EXAMPLES} / "review";
  auto       main     = std::string{};
  auto       manifest = std::string{};
  {
    auto in = std::ifstream{example / "main.lua", std::ios::binary};
    main.assign(std::istreambuf_iterator<char>{in}, {});
  }
  {
    auto in = std::ifstream{example / "bundle.json", std::ios::binary};
    manifest.assign(std::istreambuf_iterator<char>{in}, {});
  }
  constexpr auto placeholder = std::string_view{"/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH"};
  auto const     at          = manifest.find(placeholder);
  REQUIRE(at != std::string::npos);
  manifest.replace(at, placeholder.size(), bench.repository_.string());
  write_file(bench.bundles_ / "review" / "main.lua", main);
  write_file(bench.bundles_ / "review" / "bundle.json", manifest);

  // The same bundle under another name, with a Codex call before its review phase.
  constexpr auto review_phase = std::string_view{R"(wf.phase("Review"))"};
  auto           with_codex   = main;
  auto const     phase_at     = with_codex.find(review_phase);
  REQUIRE(phase_at != std::string::npos);
  with_codex.insert(phase_at, R"(wf.agent("ok-text", { vendor = "codex", model = "gpt-6.2-astra", deadline_ms = 60000 }))"
                              "\n");
  auto       codex_manifest = manifest;
  auto const name_at        = codex_manifest.find(R"("example-review")");
  REQUIRE(name_at != std::string::npos);
  codex_manifest.replace(name_at, std::string_view{R"("example-review")"}.size(), R"("example-review-codex")");
  write_file(bench.bundles_ / "review-codex" / "main.lua", with_codex);
  write_file(bench.bundles_ / "review-codex" / "bundle.json", codex_manifest);

  auto const child = bench.bundles_ / "agent-call";
  std::filesystem::create_directories(child);
  for (auto const* file : {"bundle.json", "main.lua"}) {
    std::filesystem::copy_file(std::filesystem::path{CENTURION_AGENT_CALL} / file, child / file);
  }
  bench.install();

  auto const ran = bench.start("example-review", R"({"focus":"ok-findings"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(launches(bench.log_) == 4);
  auto const effects = bench.cli({"--json", "run", "effects", text_field(doc, "/id")});
  INFO(effects.out_ << effects.err_);
  REQUIRE(effects.code_ == 0);
  // The verify call went through centurion.agent@2, which adds the contract key, and the version 2 runner served it.
  CHECK(effects.out_.contains(R"("contract":2)"));
  CHECK(effects.out_.contains(R"("implementation":"agent.run/claude-headless@2")"));
  // The fake saw a Claude call with the budget and no Bash: the version 1 grant gained nothing.
  auto const args = log_lines(bench.log_, "arg=");
  CHECK(std::ranges::contains(args, "--max-budget-usd"));
  for (auto const& arg : args) {
    CHECK_FALSE(arg.contains("Bash"));
  }

  auto const refused = bench.start("example-review-codex", R"({"focus":"ok-findings"})");
  INFO(refused.out_ << refused.err_);
  auto const refused_doc = parsed(refused);
  CHECK(text_field(refused_doc, "/status") == "failed");
  CHECK(text_field(refused_doc, "/error/code") == "agent_input_refused");
  CHECK_FALSE(std::filesystem::exists(bench.codex_log_));
#endif
}

// The authoring plugin's build-then-review example, copied with its
// repository placeholder replaced as its reader would. Against the fakes, Claude writes a file and runs `make test` under
// the grant's prefix, then Codex reviews in its read-only sandbox with the strict findings schema; the history shows
// both vendors. A focus whose build answer is unreadable ends the run before Codex launches, and a review whose answer
// misses the schema ends it after.
TEST_CASE("the build-then-review example builds on Claude with make test and reviews on Codex",
          "[centurion][agent][example][library][mixed]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto       bench   = agent_bench{};
  auto const example = std::filesystem::path{CENTURION_EXAMPLES} / "build-then-review";
  auto const copy    = bench.bundles_ / "build-then-review";
  std::filesystem::create_directories(copy);
  std::filesystem::copy_file(example / "main.lua", copy / "main.lua");
  auto manifest = std::string{};
  {
    auto in = std::ifstream{example / "bundle.json", std::ios::binary};
    manifest.assign(std::istreambuf_iterator<char>{in}, {});
  }
  constexpr auto placeholder = std::string_view{"/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH"};
  auto const     at          = manifest.find(placeholder);
  REQUIRE(at != std::string::npos);
  manifest.replace(at, placeholder.size(), bench.repository_.string());
  write_file(copy / "bundle.json", manifest);
  bench.install();

  // The focus carries one marker for each fake: stream-build for the fake claude, ok-schema for the fake codex.
  auto const ran = bench.start("example-build-then-review", R"({"focus":"stream-build ok-schema"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/phase") == "Review");
  CHECK(text_field(doc, "/result/result/summary") == "built");
  CHECK(text_field(doc, "/result/result/verdict") == "clean");
  CHECK(text_field(doc, "/result/result/vendors/0") == "claude");
  CHECK(text_field(doc, "/result/result/vendors/1") == "codex");
  CHECK(text_field(doc, "/result/result/commands/0/command") == "make test");
  CHECK(text_field(doc, "/result/result/commands/0/status") == "ran");
  CHECK(ran.out_.contains(R"("exit_code":0)"));
  // The build wrote into the run's worktree, which the review then read.
  auto const worktree = bench.space_.path_ / "state" / "worktrees" / text_field(doc, "/id");
  CHECK(std::filesystem::exists(worktree / "BUILT.txt"));
  CHECK(launches(bench.log_) == 1);
  CHECK(launches(bench.codex_log_) == 1);

  // Claude got the granted tools with Bash, one rule for the prefix, the sandbox settings and the stream; Codex got the
  // permission profile, its model and effort, and the schema as a file.
  auto const claude_args = log_lines(bench.log_, "arg=");
  CHECK(std::ranges::contains(claude_args, "Read,Grep,Glob,Edit,Write,Bash"));
  CHECK(std::ranges::any_of(claude_args, [](std::string const& arg) { return arg.contains("Bash(make test:*)"); }));
  CHECK(std::ranges::contains(claude_args, "stream-json"));
  CHECK(std::ranges::contains(claude_args, "sonnet"));
  auto const codex_args = log_lines(bench.codex_log_, "arg=");
  CHECK_FALSE(std::ranges::contains(codex_args, "--sandbox"));
  CHECK(std::ranges::contains(codex_args, R"(default_permissions="centurion")"));
  CHECK(std::ranges::contains(codex_args, "gpt-6.2-astra"));
  CHECK(std::ranges::contains(codex_args, "--output-schema"));
  CHECK(log_lines(bench.codex_log_, "schema=").size() == 1);

  auto const history = bench.cli({"--json", "run", "history", text_field(doc, "/id")});
  INFO(history.out_ << history.err_);
  REQUIRE(history.code_ == 0);
  CHECK(names_vendor(history.out_, "claude"));
  CHECK(names_vendor(history.out_, "codex"));
  CHECK(history.out_.contains(R"("command_key":"phase-1.agent-1")"));
  CHECK(history.out_.contains(R"("command_key":"phase-2.agent-2")"));
  auto const effects = bench.cli({"--json", "run", "effects", text_field(doc, "/id")});
  INFO(effects.out_ << effects.err_);
  REQUIRE(effects.code_ == 0);
  CHECK(effects.out_.contains(R"("implementation":"agent.run/claude-headless@2")"));
  CHECK(effects.out_.contains(R"("implementation":"agent.run/codex-exec@1")"));

  // No marker for the fake claude: its stdout is not a stream, the build does not complete and Codex never launches.
  auto const unbuilt = bench.start("example-build-then-review", R"({"focus":"no marker here"})");
  INFO(unbuilt.out_ << unbuilt.err_);
  auto const unbuilt_doc = parsed(unbuilt);
  CHECK(text_field(unbuilt_doc, "/status") == "failed");
  CHECK(text_field(unbuilt_doc, "/error/code") == "build_not_completed");
  CHECK(launches(bench.log_) == 2);
  CHECK(launches(bench.codex_log_) == 1);

  // The fake codex answers with no JSON object: the review's outcome is schema_unmet, and the run fails after the build.
  auto const unreviewed = bench.start("example-build-then-review", R"({"focus":"stream-build schema-unmet"})");
  INFO(unreviewed.out_ << unreviewed.err_);
  auto const unreviewed_doc = parsed(unreviewed);
  CHECK(text_field(unreviewed_doc, "/status") == "failed");
  CHECK(text_field(unreviewed_doc, "/error/code") == "review_not_completed");
  CHECK(text_field(unreviewed_doc, "/error/message") == "schema_unmet");
  CHECK(launches(bench.log_) == 3);
  CHECK(launches(bench.codex_log_) == 2);
#endif
}

// centurion-agent-call@4, installed before version 2 of the agent activity, keeps its meaning: a parent that starts it with a
// version 1 request gets a centurion.agent@1 call and version 1's child result, beside the library's centurion-agent-call@5.
TEST_CASE("centurion-agent-call@4 still makes a centurion.agent@1 call", "[centurion][agent][library]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  for (auto const& [from, to] :
       {std::pair{std::filesystem::path{CENTURION_AGENT_CALL}, "agent-call"},
        std::pair{std::filesystem::path{CENTURION_AGENT_CALL} / ".." / "agent-call-v1", "agent-call-v1"}}) {
    std::filesystem::create_directories(bench.bundles_ / to);
    for (auto const* file : {"bundle.json", "main.lua"}) {
      std::filesystem::copy_file(from / file, bench.bundles_ / to / file);
    }
  }
  write_file(
      bench.bundles_ / "parent" / "bundle.json",
      R"({"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{"required":{}},"options":{},"steps":[],"gates":[],"children":["centurion-agent-call@4"],"effects":{"writes":[],"never":[]},"slots":[],"pools":{},"name":"v1-parent","version":1,"entry":"main.lua","lua_version":"5.5",)"
      R"("engine_version":"lua-5.5-v11","input_contract":{"schema_version":1,"additional_properties":true,)"
      R"("required":{}},"authorized_principals":["local"],"needs":)" +
          bench.grants() + "}");
  write_file(bench.bundles_ / "parent" / "main.lua", R"lua(
local request = json.encode({ vendor = "claude", model = "haiku", effort = "low", max_budget_usd = 0.2,
                              deadline_ms = 60000, prompt = "ok-text" })
workflow.children("old", {
  workflow = "centurion-agent-call@4", concurrency = 1, on_failure = "collect_all", grants = { "agent.run" },
  items = { { key = "one", input = request } },
})
local status, body = workflow.child_result("old", "one")
return workflow.complete(json.encode({ status = status, child = json.decode(body) }))
)lua");
  bench.install();
  auto const ran = bench.start("v1-parent", "{}");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/status") == "completed");
  CHECK(text_field(doc, "/result/child/outcome") == "completed");
  CHECK_FALSE(ran.out_.contains("vendor"));
  auto host = engine::runtime::runtime::open(bench.base_);
  REQUIRE(host.has_value());
  auto const child   = owned_child(host->workflows(), text_field(doc, "/id"), "old", "one");
  auto const effects = bench.cli({"--json", "run", "effects", child});
  INFO(effects.out_ << effects.err_);
  REQUIRE(effects.code_ == 0);
  CHECK(effects.out_.contains(R"("implementation":"agent.run/claude-headless@1","workspace")"));
  CHECK_FALSE(effects.out_.contains(R"("contract":2)"));
#endif
}

// ---------------------------------------------------------------------------------------------------------------------
// Gates and steering in the workflow library: wf.gate, wf.steering, answered through the engine commands.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

// Installs the workflow-gate test bundle and the child bundle its `child` mode starts, with the repository placeholder
// of the first replaced, and the library's own child bundle.
auto install_gate_test(agent_bench const& bench) -> void {
  auto const source = std::filesystem::path{CENTURION_WORKFLOW_GATE};
  auto const test   = bench.bundles_ / "workflow-gate";
  std::filesystem::create_directories(test);
  std::filesystem::copy_file(source / "main.lua", test / "main.lua");
  auto manifest = std::string{};
  {
    auto in = std::ifstream{source / "bundle.json", std::ios::binary};
    manifest.assign(std::istreambuf_iterator<char>{in}, {});
  }
  constexpr auto placeholder = std::string_view{"/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH"};
  auto const     at          = manifest.find(placeholder);
  REQUIRE(at != std::string::npos);
  manifest.replace(at, placeholder.size(), bench.repository_.string());
  write_file(test / "bundle.json", manifest);

  auto const child = bench.bundles_ / "workflow-gate-child";
  std::filesystem::create_directories(child);
  for (auto const* file : {"bundle.json", "main.lua"}) {
    std::filesystem::copy_file(std::filesystem::path{CENTURION_WORKFLOW_GATE_CHILD} / file, child / file);
  }
  bench.install();
}

struct pending_question {
  std::string id_;
  std::string run_id_;
  std::string type_;
  std::string prompt_;
};

// The pending interactions of the principal's runs, oldest first, through `interaction list --json`.
auto pending_questions(agent_bench const& bench) -> std::vector<pending_question> {
  auto const listed = bench.cli({"--json", "interaction", "list"});
  INFO(listed.out_ << listed.err_);
  REQUIRE(listed.code_ == 0);
  auto const doc   = parsed(listed);
  auto       found = std::vector<pending_question>{};
  auto const array = doc.root().get_array();
  REQUIRE(array.has_value());
  for (auto const item : *array) {
    auto const text = [&](std::string_view key) {
      return item.at_key(key).and_then([](engine::json::value v) { return v.get<std::string>(); }).value_or("");
    };
    found.push_back({text("id"), text("run_id"), text("type"), text("prompt")});
  }
  return found;
}

// Answers one interaction with @p text, as `interaction answer` does, under the request key @p key.
auto answer_question(agent_bench const& bench, std::string const& id, std::string const& text, std::string const& key = "a-1")
    -> outcome {
  return bench.cli({"interaction", "answer", id, text, "--key", key});
}

// Sends the steering note @p note to @p run with `centurion steer`: the note goes to the store and the run gets a signal with
// its id. Returns the note's id.
auto send_steering(agent_bench const& bench, std::string const& run, std::string const& note, std::string const& key)
    -> std::string {
  auto const sent = bench.cli({"--json", "steer", run, note, "--key", key});
  INFO(sent.out_ << sent.err_);
  REQUIRE(sent.code_ == 0);
  return text_field(parsed(sent), "/note_id");
}

// Sends the steering signal to @p run through `run signal` with the raw @p payload, as a client that did not use `steer` would.
auto send_raw_steering(agent_bench const& bench, std::string const& run, std::string const& payload, std::string const& key)
    -> void {
  auto const sent = bench.cli({"run", "signal", run, "centurion.steer", "--payload", payload, "--key", key});
  INFO(sent.out_ << sent.err_);
  REQUIRE(sent.code_ == 0);
}

// Runs a run that an answer or a signal made runnable until it settles again, and shows it.
auto settle(agent_bench const& bench, std::string const& run) -> outcome {
  {
    auto host = engine::runtime::runtime::open(bench.base_);
    REQUIRE(host.has_value());
    REQUIRE(host->recover().has_value());
    auto const waited = host->run_until_settled(run, std::chrono::seconds{60});
    REQUIRE(waited.has_value());
  }
  return bench.cli({"--json", "run", "show", run});
}

auto history_of(agent_bench const& bench, std::string const& run) -> std::string {
  auto const history = bench.cli({"--json", "run", "history", run});
  INFO(history.out_ << history.err_);
  REQUIRE(history.code_ == 0);
  return history.out_;
}

// Centurion's store beside the bench's database, opened for reading: where the gates, their answer attempts and their
// outcomes are recorded.
auto open_gate_store(agent_bench const& bench) -> store::reader {
  auto const& database = bench.base_.database_.path_;
  auto const  where    = store::environment_location(database);
  REQUIRE(where.has_value());
  auto opened = store::open_reader(*where, store::identity_of(database));
  REQUIRE(opened.has_value());
  REQUIRE(opened->has_value());
  return std::move(**opened);
}

// Centurion's store opened for writing, as the gate command does.
auto open_gate_writer(agent_bench const& bench) -> store::database {
  auto const& database = bench.base_.database_.path_;
  auto        opened   = store::open_writer(*store::environment_location(database), store::identity_of(database));
  REQUIRE(opened.has_value());
  return std::move(*opened);
}

// The settlement of the gate @p key opened by @p run (a root run), or none.
auto settlement_of(agent_bench const& bench, std::string const& run, std::string const& key)
    -> std::optional<store::stored_gate_settlement> {
  auto reader  = open_gate_store(bench);
  auto settled = store::get_gate_settlement(reader.connection_, run, run, key);
  REQUIRE(settled.has_value());
  return std::move(*settled);
}

} // namespace

// A gate is one question interaction under a deterministic key. The run waits in waiting_user and holds no activity,
// so no worker and no lease; an answer through the engine's own command resumes it, and replay makes the same calls.
TEST_CASE("a gate waits for an answer, records one question and resumes the run on approve",
          "[centurion][agent][library][gate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const ran = bench.start("workflow-gate", R"({"mode":"flow"})");
  INFO(ran.out_ << ran.err_);
  auto const waiting = parsed(ran);
  CHECK(ran.code_ != 0);
  CHECK(text_field(waiting, "/status") == "waiting_user");
  auto const run = text_field(waiting, "/id");
  CHECK(launches(bench.log_) == 1);

  // One pending question whose prompt is the reference to the gate's key, and nothing pending that a worker would hold.
  auto const questions = pending_questions(bench);
  REQUIRE(questions.size() == 1);
  CHECK(questions.front().run_id_ == run);
  CHECK(questions.front().type_ == "question");
  CHECK(questions.front().prompt_ == "centurion gate phase-2.gate-2");
  {
    // The gate is recorded in Centurion's store before it is asked: its name, its summary and the decisions it accepts.
    auto reader = open_gate_store(bench);
    auto gates  = store::list_gates(reader.connection_, run);
    REQUIRE(gates.has_value());
    REQUIRE(gates->size() == 1);
    CHECK(gates->front().gate_run_id_ == run);
    CHECK(gates->front().gate_key_ == "phase-2.gate-2");
    CHECK(gates->front().content_.name_ == "review");
    CHECK(gates->front().content_.summary_ == "Review the plan before the build step");
    CHECK(gates->front().content_.answers_ == std::vector<std::string>{"approve", "reject"});
    CHECK_FALSE(settlement_of(bench, run, "phase-2.gate-2").has_value());
  }
  auto const shown = bench.cli({"run", "show", run});
  INFO(shown.out_ << shown.err_);
  CHECK(shown.out_.contains("waiting_user"));
  CHECK_FALSE(shown.out_.contains("pending:"));

  // The keys: the phase number, the call kind and the call's place in the run.
  auto const before = history_of(bench, run);
  CHECK(before.contains(R"("command_key":"phase-1.agent-1")"));
  CHECK(before.contains(R"("command_key":"phase-2.gate-2")"));
  CHECK(before.contains(R"("command_key":"phase-2.gate-2.record")"));

  auto const answered = answer_question(bench, questions.front().id_, "approve");
  INFO(answered.out_ << answered.err_);
  REQUIRE(answered.code_ == 0);
  auto const finished = settle(bench, run);
  INFO(finished.out_ << finished.err_);
  auto const doc = parsed(finished);
  CHECK(text_field(doc, "/status") == "completed");
  CHECK(finished.out_.contains(R"("approved":true)"));
  CHECK(text_field(doc, "/result/result/decision") == "approve");
  CHECK(text_field(doc, "/result/result/built") == "the answer");
  CHECK_FALSE(doc.root().at_pointer("/result/result/notes/0").has_value());
  CHECK(text_field(doc, "/result/phase") == "Build");
  CHECK(launches(bench.log_) == 2);
  CHECK(pending_questions(bench).empty());
  // The outcome is recorded too: a raw engine answer has no answer attempt behind it.
  auto const settled = settlement_of(bench, run, "phase-2.gate-2");
  REQUIRE(settled.has_value());
  CHECK(settled->content_.decision_ == "approve");
  CHECK_FALSE(settled->content_.answer_id_.has_value());

  // Replay re-evaluates against the history: the same keys, the same results, and no launch.
  auto const replayed = bench.cli({"--json", "run", "replay", run});
  INFO(replayed.out_ << replayed.err_);
  REQUIRE(replayed.code_ == 0);
  CHECK(replayed.out_.contains(R"("verdict":"consistent")"));
  CHECK(launches(bench.log_) == 2);
  CHECK(history_of(bench, run).contains(R"("command_key":"phase-3.agent-3")"));
#endif
}

// The decision an engine answer carries fails closed: only an approval approves, and a typo rejects. A raw
// answer has no reason and no approver, since both come from the store, but its decision is settled there.
TEST_CASE("a gate reads the decision of an engine answer and anything but an approval is a reject",
          "[centurion][agent][library][gate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const [text, approved] = GENERATE(table<std::string_view, bool>({
      {"approve", true},
      {R"({"decision":"approve","by":"mn","interaction_id":"i-1"})", true},
      {R"({"decision":"reject","reason":"too risky","by":"mn","interaction_id":"i-1"})", false},
      {"reject: not yet", false},
      {"reject", false},
      {"go ahead", false},
      {"Approve", false},
      {R"({"decision":"maybe"})", false},
      {"{not json", false},
  }));
  CAPTURE(text, approved);
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const waiting = parsed(bench.start("workflow-gate", R"({"mode":"flow"})"));
  auto const run     = text_field(waiting, "/id");
  auto const pending = pending_questions(bench);
  REQUIRE(pending.size() == 1);
  REQUIRE(answer_question(bench, pending.front().id_, std::string{text}).code_ == 0);
  auto const finished = settle(bench, run);
  INFO(finished.out_ << finished.err_);
  auto const doc = parsed(finished);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(finished.out_.contains(approved ? R"("approved":true)" : R"("approved":false)"));
  CHECK(text_field(doc, "/result/result/decision") == (approved ? "approve" : "reject"));
  // The text of a raw answer is not a reason, and the sender it names is not read: the store holds neither.
  CHECK_FALSE(finished.out_.contains(R"("reason")"));
  CHECK_FALSE(finished.out_.contains(R"("by_claimed")"));
  // The decision is settled in the store all the same, with no answer attempt behind it.
  auto const settled = settlement_of(bench, run, "phase-2.gate-2");
  REQUIRE(settled.has_value());
  CHECK(settled->content_.decision_ == (approved ? "approve" : "reject"));
  CHECK_FALSE(settled->content_.answer_id_.has_value());
  // The build call runs only after an approval: the plan call, and the build call when approved.
  CHECK(launches(bench.log_) == (approved ? 2U : 1U));
#endif
}

TEST_CASE("a gate or steering refusal fails the run with its code and the log", "[centurion][agent][library][gate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const [mode, code] = GENERATE(table<std::string_view, std::string_view>({
      {"bad-name", "invalid_gate"},
      {"long-name", "invalid_gate"},
      {"bad-summary", "invalid_gate"},
      {"bad-utf8-summary", "invalid_gate"},
      {"long-summary", "invalid_gate"},
      {"gate-in-thunk", "gate_in_thunk"},
      {"steering-in-thunk", "steering_in_thunk"},
      {"bad-steering", "invalid_steering"},
  }));
  CAPTURE(mode, code);
  auto const ran = bench.start("workflow-gate", R"({"mode":")" + std::string{mode} + R"("})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  CHECK(text_field(doc, "/status") == "failed");
  CHECK(text_field(doc, "/error/code") == code);
  CHECK(text_field(doc, "/error/logs/0") == "before the refusal");
  CHECK(text_field(doc, "/error/phase") == "start");
  CHECK(launches(bench.log_) == 0);
  CHECK(pending_questions(bench).empty());
#endif
}

// A summary of exactly the store's bound is recorded whole; one byte more is refused above (`long-summary`).
TEST_CASE("a gate summary of 16 KiB is recorded in the store whole", "[centurion][agent][library][gate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const waiting = parsed(bench.start("workflow-gate", R"({"mode":"max-summary"})"));
  REQUIRE(text_field(waiting, "/status") == "waiting_user");
  auto const run    = text_field(waiting, "/id");
  auto       reader = open_gate_store(bench);
  auto       gates  = store::list_gates(reader.connection_, run);
  REQUIRE(gates.has_value());
  REQUIRE(gates->size() == 1);
  CHECK(gates->front().content_.summary_ == std::string(16 * 1024, 'a'));
  // The interaction holds only the reference, whatever the summary's size.
  auto const questions = pending_questions(bench);
  REQUIRE(questions.size() == 1);
  CHECK(questions.front().prompt_ == "centurion gate phase-0.gate-1");
#endif
}

TEST_CASE("the library exports the signal name that steering reads", "[centurion][agent][library][gate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const ran = bench.start("workflow-gate", R"({"mode":"steer-signal"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  CHECK(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/signal") == "centurion.steer");
#endif
}

// Steering reads the notes queued so far, under keys from the run's counter. A note sent while the first gate is open is
// read by the first drain; one sent after that drain waits for the second.
TEST_CASE("steering returns the notes queued before the drain and holds later ones for the next",
          "[centurion][agent][library][gate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const waiting = parsed(bench.start("workflow-gate", R"({"mode":"steer"})"));
  REQUIRE(text_field(waiting, "/status") == "waiting_user");
  auto const run = text_field(waiting, "/id");

  // Two notes while the first gate is open.
  send_steering(bench, run, "use tabs", "s-1");
  send_steering(bench, run, "keep it short", "s-2");
  auto first = pending_questions(bench);
  REQUIRE(first.size() == 1);
  CHECK(first.front().prompt_ == "centurion gate phase-0.gate-1");
  REQUIRE(answer_question(bench, first.front().id_, "approve", "a-1").code_ == 0);
  auto const between = settle(bench, run);
  INFO(between.out_ << between.err_);
  CHECK(text_field(parsed(between), "/status") == "waiting_user");

  // The first drain returned both notes, then found the inbox empty.
  auto const drained = history_of(bench, run);
  CHECK(drained.contains(R"("command_key":"phase-0.steer-2")"));
  CHECK(drained.contains(R"("command_key":"phase-0.steer-3")"));
  CHECK(drained.contains(R"("command_key":"phase-0.steer-4")"));
  CHECK_FALSE(drained.contains(R"("command_key":"phase-0.steer-5")"));

  // A note sent after the drain is not in the first result. It waits for the second drain.
  send_steering(bench, run, "too late for the first", "s-3");
  auto second = pending_questions(bench);
  REQUIRE(second.size() == 1);
  CHECK(second.front().prompt_ == "centurion gate phase-0.gate-5");
  REQUIRE(answer_question(bench, second.front().id_, "approve", "a-2").code_ == 0);
  auto const finished = settle(bench, run);
  INFO(finished.out_ << finished.err_);
  auto const doc = parsed(finished);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/first/0/note") == "use tabs");
  CHECK(text_field(doc, "/result/result/first/0/by_claimed") == "local");
  CHECK(text_field(doc, "/result/result/first/1/note") == "keep it short");
  CHECK_FALSE(doc.root().at_pointer("/result/result/first/2").has_value());
  CHECK(text_field(doc, "/result/result/second/0/note") == "too late for the first");
  CHECK_FALSE(doc.root().at_pointer("/result/result/second/1").has_value());

  auto const replayed = bench.cli({"--json", "run", "replay", run});
  INFO(replayed.out_ << replayed.err_);
  CHECK(replayed.out_.contains(R"("verdict":"consistent")"));
#endif
}

// A gate in a child run is found in the run tree and answered by its interaction id; the parent reads the child's result.
TEST_CASE("a gate in a child run waits there and the answer reaches the parent", "[centurion][agent][library][gate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const ran = bench.start("workflow-gate", R"({"mode":"child"})");
  INFO(ran.out_ << ran.err_);
  auto const waiting = parsed(ran);
  CHECK(ran.code_ != 0);
  auto const root = text_field(waiting, "/id");

  auto const questions = pending_questions(bench);
  REQUIRE(questions.size() == 1);
  CHECK(questions.front().run_id_ != root);
  CHECK(questions.front().prompt_ == "centurion gate phase-0.gate-1");
  // The child's gate is recorded under the root run, by the child, and answered by its interaction id.
  auto const rejected = bench.cli({"gate", "reject", questions.front().id_, "--reason", "child says no"});
  INFO(rejected.out_ << rejected.err_);
  REQUIRE(rejected.code_ == 0);
  {
    auto reader = open_gate_store(bench);
    auto gates  = store::list_gates(reader.connection_, root);
    REQUIRE(gates.has_value());
    REQUIRE(gates->size() == 1);
    CHECK(gates->front().gate_run_id_ == questions.front().run_id_);
    CHECK(gates->front().content_.name_ == "child-check");
  }

  auto const finished = settle(bench, root);
  INFO(finished.out_ << finished.err_);
  auto const doc = parsed(finished);
  CHECK(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/child_status") == "completed");
  CHECK(text_field(doc, "/result/result/child/decision") == "reject");
  CHECK(text_field(doc, "/result/result/child/reason") == "child says no");
  CHECK(finished.out_.contains(R"("approved":false)"));
  CHECK(launches(bench.log_) == 0);
#endif
}

// The deadline precondition: the run deadline is absolute and checked when an activity is claimed.
// A gate held open past it lets the run continue, and the next agent call ends it. A gate-bearing run needs a
// run_deadline_ms that covers the human wait.
TEST_CASE("a gate held open past the run deadline ends the run at the next agent call", "[centurion][agent][library][gate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench                        = agent_bench{};
  bench.base_.budget_.run_deadline_ = std::chrono::milliseconds{1000};
  install_gate_test(bench);
  auto const waiting = parsed(bench.start("workflow-gate", R"({"mode":"deadline"})"));
  REQUIRE(text_field(waiting, "/status") == "waiting_user");
  auto const run = text_field(waiting, "/id");
  std::this_thread::sleep_for(std::chrono::milliseconds{1300});

  auto const questions = pending_questions(bench);
  REQUIRE(questions.size() == 1);
  REQUIRE(answer_question(bench, questions.front().id_, "approve").code_ == 0);
  auto const finished = settle(bench, run);
  INFO(finished.out_ << finished.err_);
  auto const doc = parsed(finished);
  CHECK(text_field(doc, "/status") == "failed");
  CHECK(text_field(doc, "/error/code") == "run_deadline_exceeded");
  CHECK(launches(bench.log_) == 0);
#endif
}

// ---------------------------------------------------------------------------------------------------------------------
// The gate and steer commands, on the local path and through an in-test daemon.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

// The one pending gate of the principal's runs.
auto only_gate(agent_bench const& bench) -> pending_question {
  auto const questions = pending_questions(bench);
  REQUIRE(questions.size() == 1);
  return questions.front();
}

} // namespace

TEST_CASE("gate list shows the gates of a run tree and approve by interaction id completes the run",
          "[centurion][agent][gate-cli]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const waiting = parsed(bench.start("workflow-gate", R"({"mode":"flow"})"));
  auto const run     = text_field(waiting, "/id");
  auto const gate    = only_gate(bench);

  // The list reads the store: the gate's name and summary and its status, with the engine's interaction id while it is pending.
  auto const listed = bench.cli({"--json", "gate", "list", run});
  INFO(listed.out_ << listed.err_);
  REQUIRE(listed.code_ == 0);
  auto const rows = parsed(listed);
  CHECK(text_field(rows, "/format") == "centurion.gates.v1");
  CHECK(text_field(rows, "/root_run_id") == run);
  CHECK(text_field(rows, "/gates/0/interaction_id") == gate.id_);
  CHECK(text_field(rows, "/gates/0/run_id") == run);
  CHECK(text_field(rows, "/gates/0/key") == "phase-2.gate-2");
  CHECK(text_field(rows, "/gates/0/name") == "review");
  CHECK(text_field(rows, "/gates/0/summary") == "Review the plan before the build step");
  CHECK(text_field(rows, "/gates/0/answers/0") == "approve");
  CHECK(text_field(rows, "/gates/0/answers/1") == "reject");
  CHECK(text_field(rows, "/gates/0/status") == "pending");
  CHECK_FALSE(rows.root().at_pointer("/gates/1").has_value());
  CHECK_FALSE(rows.root().at_pointer("/gates/0/settlement").has_value());
  CHECK_FALSE(rows.root().at_pointer("/other_interactions/0").has_value());
  auto const text = bench.cli({"gate", "list", run});
  CHECK(text.out_.contains(gate.id_ + "  run " + run + "  gate review  pending   Review the plan before the build step"));

  // The store-only listing gives the same gate with no engine involved: open instead of pending, and no interaction id.
  auto const recorded_open = parsed(bench.cli({"--json", "gate", "list", run, "--recorded"}));
  CHECK(text_field(recorded_open, "/root_run_id") == run);
  for (auto const field : {"/run_id", "/key", "/name", "/summary", "/answers/0", "/answers/1"}) {
    INFO(field);
    CHECK(text_field(recorded_open, std::string{"/gates/0"} + field) == text_field(rows, std::string{"/gates/0"} + field));
  }
  CHECK(text_field(recorded_open, "/gates/0/status") == "open");
  CHECK_FALSE(recorded_open.root().at_pointer("/gates/0/interaction_id").has_value());
  CHECK_FALSE(recorded_open.root().at_pointer("/gates/1").has_value());

  auto const approved = bench.cli({"gate", "approve", gate.id_, "--key", "k-1"});
  INFO(approved.out_ << approved.err_);
  REQUIRE(approved.code_ == 0);
  CHECK(approved.out_.contains("approve  answered"));
  CHECK(approved.out_.contains("is runnable"));

  // The same key and the same answer replay. Another key for the same answer settles nothing and is refused.
  auto const replayed = bench.cli({"gate", "approve", gate.id_, "--key", "k-1"});
  INFO(replayed.out_ << replayed.err_);
  CHECK(replayed.code_ == 0);
  CHECK(replayed.out_.contains("replayed"));
  auto const again = bench.cli({"gate", "approve", gate.id_, "--key", "k-2"});
  CHECK(again.code_ == 1);
  CHECK(again.err_.contains("already answered"));

  auto const finished = settle(bench, run);
  INFO(finished.out_ << finished.err_);
  auto const doc = parsed(finished);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/decision") == "approve");
  // `by` is the principal that answered, from the store, and the answer names the interaction it settled.
  CHECK(text_field(doc, "/result/result/by_claimed") == "local");
  CHECK(text_field(doc, "/result/result/interaction_id") == gate.id_);

  // Settled: the store says so, with the decision and who gave it, and no interaction is left to answer.
  auto const after = parsed(bench.cli({"--json", "gate", "list", run}));
  CHECK(text_field(after, "/gates/0/status") == "settled");
  CHECK(text_field(after, "/gates/0/settlement/decision") == "approve");
  CHECK(text_field(after, "/gates/0/settlement/by") == "local");
  CHECK_FALSE(after.root().at_pointer("/gates/0/interaction_id").has_value());
  CHECK(bench.cli({"gate", "list", run}).out_.contains("-  run " + run + "  gate review  settled approve   Review the plan"));
  // Once settled the two listings are the same document, byte for byte.
  CHECK(bench.cli({"--json", "gate", "list", run, "--recorded"}).out_ == bench.cli({"--json", "gate", "list", run}).out_);
#endif
}

TEST_CASE("gate answer answers a question with a choice or with text, and the store says who did from where",
          "[centurion][agent][gate-cli]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const waiting = parsed(bench.start("workflow-gate", R"({"mode":"ask"})"));
  auto const run     = text_field(waiting, "/id");
  auto const first   = only_gate(bench);

  CHECK(bench.cli({"gate", "approve", first.id_}).code_ == 2);
  CHECK(bench.cli({"gate", "answer", first.id_, "green"}).code_ == 2);
  auto const chosen = bench.cli({"gate", "answer", first.id_, "blue"});
  INFO(chosen.out_ << chosen.err_);
  REQUIRE(chosen.code_ == 0);
  CHECK(chosen.out_.contains("answer  answered"));
  static_cast<void>(settle(bench, run));

  auto const second = only_gate(bench);
  auto const texted = bench.cli({"gate", "answer", second.id_, "Like the sea.", "--local"});
  INFO(texted.out_ << texted.err_);
  REQUIRE(texted.code_ == 0);
  auto const finished = settle(bench, run);
  auto const doc      = parsed(finished);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/colour") == "blue");
  CHECK(text_field(doc, "/result/result/why") == "Like the sea.");

  auto const listed = parsed(bench.cli({"--json", "gate", "list", run}));
  for (auto const* gate : {"/gates/0", "/gates/1"}) {
    CHECK(text_field(listed, std::string{gate} + "/kind") == "question");
    CHECK(text_field(listed, std::string{gate} + "/settlement/actor/name") == "owner");
    CHECK(text_field(listed, std::string{gate} + "/settlement/source") == "local");
    CHECK(listed.root().at_pointer(std::string{gate} + "/settlement/actor/delegated").has_value());
  }
#endif
}

TEST_CASE("gate reject carries its reason to the workflow, and approve may carry a note", "[centurion][agent][gate-cli]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const waiting = parsed(bench.start("workflow-gate", R"({"mode":"flow"})"));
  auto const run     = text_field(waiting, "/id");
  auto const gate    = only_gate(bench);

  // A reject needs its reason, and a reason is not empty; nothing is answered by either refusal.
  CHECK(bench.cli({"gate", "reject", gate.id_}).code_ == 2);
  CHECK(bench.cli({"gate", "reject", gate.id_, "--reason", ""}).code_ == 2);
  CHECK(bench.cli({"gate", "approve", gate.id_, "--gate", "Bad Name"}).code_ == 2);
  CHECK(bench.cli({"gate", "approve", gate.id_, "--gate", "other"}).code_ == 2);
  CHECK(pending_questions(bench).size() == 1);

  auto const rejected = bench.cli({"--json", "gate", "reject", gate.id_, "--reason", "too risky"});
  INFO(rejected.out_ << rejected.err_);
  REQUIRE(rejected.code_ == 0);
  auto const done = parsed(rejected);
  CHECK(text_field(done, "/decision") == "reject");
  CHECK(text_field(done, "/gate") == "review");
  CHECK(text_field(done, "/id") == gate.id_);
  auto const finished = settle(bench, run);
  INFO(finished.out_ << finished.err_);
  auto const doc = parsed(finished);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(finished.out_.contains(R"("approved":false)"));
  CHECK(text_field(doc, "/result/result/decision") == "reject");
  CHECK(text_field(doc, "/result/result/reason") == "too risky");
  CHECK(text_field(doc, "/result/result/by_claimed") == "local");
  CHECK(launches(bench.log_) == 1);

  // The reason and the approver are in the store, in one answer attempt, and the settlement names that attempt.
  {
    auto reader  = open_gate_store(bench);
    auto answers = store::list_gate_answers(reader.connection_, run, run, "phase-2.gate-2");
    REQUIRE(answers.has_value());
    REQUIRE(answers->size() == 1);
    CHECK(answers->front().content_.decision_ == "reject");
    CHECK(answers->front().content_.reason_ == "too risky");
    CHECK(answers->front().content_.by_principal_ == "local");
    CHECK(answers->front().content_.interaction_id_ == gate.id_);
    auto const settled = settlement_of(bench, run, "phase-2.gate-2");
    REQUIRE(settled.has_value());
    CHECK(settled->content_.decision_ == "reject");
    CHECK(settled->content_.answer_id_ == answers->front().content_.answer_id_);

    // The engine's answer is control data: the decision and the ids that point at the record, and no reason or approver.
    auto const answered = parsed(bench.cli({"--json", "interaction", "list", "--status", "answered"}));
    auto const response = engine::json::document::parse(text_field(answered, "/0/response"));
    REQUIRE(response.has_value());
    CHECK(response->root().get_object()->size() == 3);
    CHECK(text_field(*response, "/decision") == "reject");
    CHECK(text_field(*response, "/interaction_id") == gate.id_);
    CHECK(text_field(*response, "/answer_id") == answers->front().content_.answer_id_);
  }
  auto second = agent_bench{};
  install_gate_test(second);
  auto const next = text_field(parsed(second.start("workflow-gate", R"({"mode":"flow"})")), "/id");
  REQUIRE(second.cli({"gate", "approve", next, "--note", "looks fine"}).code_ == 0);
  auto const noted = parsed(settle(second, next));
  CHECK(text_field(noted, "/result/result/decision") == "approve");
  CHECK(text_field(noted, "/result/result/reason") == "looks fine");
#endif
}

// An answer is an attempt: a command that recorded its attempt and died before it answered the engine left
// a row and no answer, and the gate is still pending. The next answer is another attempt, and the workflow reads the one the
// engine's answer names.
TEST_CASE("an attempt that never reached the engine does not lock the gate: a later reject settles it with its own reason",
          "[centurion][agent][gate-cli]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const run  = text_field(parsed(bench.start("workflow-gate", R"({"mode":"flow"})")), "/id");
  auto const gate = only_gate(bench);
  {
    auto writer  = open_gate_writer(bench);
    auto written = store::put_gate_answer(writer, run, run, "phase-2.gate-2",
                                          store::gate_answer{.answer_id_      = "lost-attempt",
                                                             .interaction_id_ = gate.id_,
                                                             .decision_       = "approve",
                                                             .reason_         = "the first reason",
                                                             .by_principal_   = "local"});
    REQUIRE(written.has_value());
  }
  REQUIRE(only_gate(bench).id_ == gate.id_);
  auto const rejected = bench.cli({"gate", "reject", gate.id_, "--reason", "the second reason"});
  INFO(rejected.out_ << rejected.err_);
  REQUIRE(rejected.code_ == 0);
  auto const doc = parsed(settle(bench, run));
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/decision") == "reject");
  CHECK(text_field(doc, "/result/result/reason") == "the second reason");

  auto reader  = open_gate_store(bench);
  auto answers = store::list_gate_answers(reader.connection_, run, run, "phase-2.gate-2");
  REQUIRE(answers.has_value());
  REQUIRE(answers->size() == 2);
  auto const settled = settlement_of(bench, run, "phase-2.gate-2");
  REQUIRE(settled.has_value());
  CHECK(settled->content_.decision_ == "reject");
  REQUIRE(settled->content_.answer_id_.has_value());
  CHECK(*settled->content_.answer_id_ != "lost-attempt");
#endif
}

// A store that belongs to another engine database is not written to: CENTURION_STORE drift between serve and a
// command. A listing only warns.
TEST_CASE("a gate answer is refused when the store belongs to another engine database, and a listing warns",
          "[centurion][agent][gate-cli]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const run  = text_field(parsed(bench.start("workflow-gate", R"({"mode":"flow"})")), "/id");
  auto const gate = only_gate(bench);

  auto const foreign = bench.space_.path_ / "foreign-store.db";
  REQUIRE(store::open_writer(foreign, "/elsewhere/other.db").has_value());
  REQUIRE(::setenv("CENTURION_STORE", foreign.c_str(), 1) == 0);
  auto const refused = bench.cli({"gate", "approve", gate.id_});
  auto const listed  = bench.cli({"--json", "gate", "list", run});
  ::unsetenv("CENTURION_STORE");
  INFO(refused.out_ << refused.err_);
  CHECK(refused.code_ == 2);
  CHECK(refused.err_.contains("belongs to the engine database"));
  CHECK(only_gate(bench).id_ == gate.id_);
  INFO(listed.out_ << listed.err_);
  CHECK(listed.code_ == 0);
  CHECK(listed.err_.contains("warning:"));
  CHECK_FALSE(parsed(listed).root().at_pointer("/gates/0").has_value());
#endif
}

// A stale id names a settled gate. It is refused and never lands on the gate that came next.
TEST_CASE("an id for a settled gate is refused and does not answer the next gate", "[centurion][agent][gate-cli]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const waiting = parsed(bench.start("workflow-gate", R"({"mode":"steer"})"));
  auto const run     = text_field(waiting, "/id");
  auto const first   = only_gate(bench);
  REQUIRE(bench.cli({"gate", "approve", first.id_}).code_ == 0);
  REQUIRE(text_field(parsed(settle(bench, run)), "/status") == "waiting_user");

  auto const second = only_gate(bench);
  REQUIRE(second.id_ != first.id_);
  CHECK(second.prompt_ == "centurion gate phase-0.gate-3");
  auto const same = bench.cli({"gate", "approve", first.id_, "--key", "stale-1"});
  INFO(same.out_ << same.err_);
  CHECK(same.code_ == 1);
  auto const other = bench.cli({"gate", "reject", first.id_, "--reason", "late", "--key", "stale-2"});
  INFO(other.out_ << other.err_);
  CHECK(other.code_ == 1);
  CHECK(only_gate(bench).id_ == second.id_);
  // A refusal records nothing: the stale answers left no attempt on either gate.
  {
    auto reader = open_gate_store(bench);
    for (auto const* key : {"phase-0.gate-1", "phase-0.gate-3"}) {
      auto answers = store::list_gate_answers(reader.connection_, run, run, key);
      REQUIRE(answers.has_value());
      CHECK(answers->size() == (std::string_view{key} == "phase-0.gate-1" ? 1U : 0U));
    }
  }

  // The run id resolves to the one gate that is pending and says which id it took.
  auto const byrun = bench.cli({"gate", "approve", run});
  INFO(byrun.out_ << byrun.err_);
  REQUIRE(byrun.code_ == 0);
  CHECK(byrun.out_.contains("resolved gate two to interaction " + second.id_));
  auto const doc = parsed(settle(bench, run));
  CHECK(text_field(doc, "/status") == "completed");
#endif
}

TEST_CASE("a run id resolves across child runs only when exactly one gate matches", "[centurion][agent][gate-cli]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const waiting = parsed(bench.start("workflow-gate", R"({"mode":"children"})"));
  auto const root    = text_field(waiting, "/id");
  auto const all     = pending_questions(bench);
  REQUIRE(all.size() == 2);

  // Two gates in the tree: a bare run id and a name that matches neither are usage errors, and nothing is answered.
  auto const ambiguous = bench.cli({"gate", "approve", root});
  INFO(ambiguous.out_ << ambiguous.err_);
  CHECK(ambiguous.code_ == 2);
  CHECK(ambiguous.err_.contains(all.front().id_));
  CHECK(ambiguous.err_.contains(all.back().id_));
  CHECK(ambiguous.err_.contains("gate alpha"));
  CHECK(ambiguous.err_.contains("gate beta"));
  CHECK(bench.cli({"gate", "approve", root, "--gate", "gamma"}).code_ == 2);
  CHECK(pending_questions(bench).size() == 2);
  auto const tree = parsed(bench.cli({"--json", "gate", "list", root}));
  CHECK(text_field(tree, "/root_run_id") == root);
  // Both gates opened in the same instant, so the store lists them in either order.
  auto names = std::vector<std::string>{text_field(tree, "/gates/0/name"), text_field(tree, "/gates/1/name")};
  std::ranges::sort(names);
  CHECK(names == std::vector<std::string>{"alpha", "beta"});
  CHECK(text_field(tree, "/gates/0/run_id") != root);
  CHECK(text_field(tree, "/gates/0/status") == "pending");
  CHECK(text_field(tree, "/gates/1/status") == "pending");

  auto const named = bench.cli({"gate", "approve", root, "--gate", "alpha"});
  INFO(named.out_ << named.err_);
  REQUIRE(named.code_ == 0);
  CHECK(named.out_.contains("resolved gate alpha to interaction"));
  auto const left = only_gate(bench);
  CHECK(left.prompt_ == "centurion gate phase-0.gate-1");
  auto const remaining = parsed(bench.cli({"--json", "gate", "list", root}));
  for (auto index = 0; index < 2; ++index) {
    auto const at = std::format("/gates/{}", index);
    if (text_field(remaining, at + "/name") == "beta") {
      CHECK(text_field(remaining, at + "/status") == "pending");
      CHECK(text_field(remaining, at + "/interaction_id") == left.id_);
    } else {
      // Answered, and the run has not resumed to record the outcome: neither pending nor settled.
      CHECK(text_field(remaining, at + "/status") == "closed");
      CHECK_FALSE(remaining.root().at_pointer(at + "/interaction_id").has_value());
    }
  }
  // One gate left in the tree: the run id alone resolves it.
  auto const rest = bench.cli({"gate", "reject", root, "--reason", "no"});
  INFO(rest.out_ << rest.err_);
  REQUIRE(rest.code_ == 0);
  auto const doc = parsed(settle(bench, root));
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/alpha/decision") == "approve");
  CHECK(text_field(doc, "/result/result/beta/decision") == "reject");
  CHECK(text_field(doc, "/result/result/beta/reason") == "no");
  // Nothing is pending now.
  CHECK(bench.cli({"gate", "approve", root}).code_ == 2);
#endif
}

TEST_CASE("an interaction that is not a gate is listed as such and never answered by a gate command",
          "[centurion][agent][gate-cli]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const waiting = parsed(bench.start("workflow-gate", R"({"mode":"plain"})"));
  auto const run     = text_field(waiting, "/id");
  auto const plain   = only_gate(bench);
  // No gate is recorded: an empty list is a normal state of an existing run, so it exits 0.
  auto const empty = bench.cli({"--json", "gate", "list", run});
  CHECK(empty.code_ == 0);
  auto const listed = parsed(empty);
  CHECK_FALSE(listed.root().at_pointer("/gates/0").has_value());
  CHECK(text_field(listed, "/other_interactions/0/id") == plain.id_);
  CHECK(text_field(listed, "/other_interactions/0/run_id") == run);
  CHECK(text_field(listed, "/other_interactions/0/type") == "question");
  auto const text = bench.cli({"gate", "list", run});
  CHECK(text.code_ == 0);
  CHECK(text.out_.contains("not a gate (question)   plain question"));
  auto const refused = bench.cli({"gate", "approve", plain.id_});
  INFO(refused.out_ << refused.err_);
  CHECK(refused.code_ == 2);
  CHECK(refused.err_.contains("not a gate"));
  CHECK(bench.cli({"gate", "approve", run}).code_ == 2);
  CHECK(only_gate(bench).id_ == plain.id_);
#endif
}

TEST_CASE("another principal sees no gate and answers none", "[centurion][agent][gate-cli]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const run  = text_field(parsed(bench.start("workflow-gate", R"({"mode":"flow"})")), "/id");
  auto const gate = only_gate(bench);
  auto const list = bench.cli({"--principal", "mallory", "gate", "list", run});
  CHECK(list.code_ == 1);
  CHECK(list.err_.contains("not found"));
  CHECK(bench.cli({"--principal", "mallory", "gate", "approve", run}).code_ == 1);
  auto const by_id = bench.cli({"--principal", "mallory", "gate", "approve", gate.id_});
  INFO(by_id.out_ << by_id.err_);
  CHECK(by_id.code_ == 1);
  // A principal that maps to no actor is refused before anything is resolved.
  CHECK(by_id.err_.contains("not_found"));
  CHECK(only_gate(bench).id_ == gate.id_);
  CHECK(bench.cli({"--principal", "mallory", "steer", run, "hello"}).code_ == 1);
  CHECK(bench.cli({"gate", "list", "no-such-run"}).code_ == 1);
#endif
}

TEST_CASE("steer sends a note the next drain reads, and not one sent after it", "[centurion][agent][gate-cli]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const run = text_field(parsed(bench.start("workflow-gate", R"({"mode":"steer"})")), "/id");

  CHECK(bench.cli({"steer", run, ""}).code_ == 2);
  CHECK(bench.cli({"steer", run, std::string(8 * 1024 + 1, 'x')}).code_ == 2);
  auto const sent = bench.cli({"--json", "steer", run, "use tabs", "--key", "s-1"});
  INFO(sent.out_ << sent.err_);
  REQUIRE(sent.code_ == 0);
  CHECK(text_field(parsed(sent), "/outcome") == "queued");
  auto const note_id = text_field(parsed(sent), "/note_id");
  CHECK_FALSE(note_id.empty());
  // The same key and note again is a no-op: the same note, and the signal is the engine's replay of the first.
  auto const replayed = bench.cli({"--json", "steer", run, "use tabs", "--key", "s-1"});
  REQUIRE(replayed.code_ == 0);
  CHECK(replayed.out_.contains(R"("replayed":true)"));
  CHECK(text_field(parsed(replayed), "/note_id") == note_id);
  // Another note under the same key is refused before any signal, and leaves the first note alone.
  auto const different = bench.cli({"steer", run, "something else", "--key", "s-1"});
  CHECK(different.code_ == 1);
  CHECK(different.err_.contains("already used with another note"));
  {
    auto reader = open_gate_store(bench);
    auto notes  = store::list_steering_notes(reader.connection_, run);
    REQUIRE(notes.has_value());
    REQUIRE(notes->size() == 1);
    CHECK(notes->front().content_.note_id_ == note_id);
    CHECK(notes->front().content_.note_ == "use tabs");
    CHECK(notes->front().content_.by_principal_ == "local");
    CHECK(notes->front().content_.target_run_id_ == run);
  }

  REQUIRE(bench.cli({"gate", "approve", only_gate(bench).id_}).code_ == 0);
  REQUIRE(text_field(parsed(settle(bench, run)), "/status") == "waiting_user");
  // The first drain has read the note. This one waits for the second drain.
  REQUIRE(bench.cli({"steer", run, "too late for the first"}).code_ == 0);
  REQUIRE(bench.cli({"gate", "approve", only_gate(bench).id_}).code_ == 0);
  auto const finished = settle(bench, run);
  INFO(finished.out_ << finished.err_);
  auto const doc = parsed(finished);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/first/0/note") == "use tabs");
  CHECK(text_field(doc, "/result/result/first/0/by_claimed") == "local");
  CHECK(text_field(doc, "/result/result/first/0/note_id") == note_id);
  CHECK_FALSE(doc.root().at_pointer("/result/result/first/1").has_value());
  CHECK(text_field(doc, "/result/result/second/0/note") == "too late for the first");

  // An ended run takes no signal.
  auto const ended = bench.cli({"steer", run, "too late"});
  INFO(ended.out_ << ended.err_);
  CHECK(ended.code_ == 1);
  CHECK(ended.err_.contains("error:"));
#endif
}

// The signal is control data: it carries the id of the note, and the text and the sender come from the store.
TEST_CASE("the steering signal carries only the note id and the drain reads the note from the store",
          "[centurion][agent][gate-cli][steering]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const run     = text_field(parsed(bench.start("workflow-gate", R"({"mode":"steer"})")), "/id");
  auto const note_id = send_steering(bench, run, "text that only the store may hold", "n-1");

  // The signal waits in the inbox; the history shows it only when a receive takes it, further down.

  // Raw payloads of the old kind, and an id nobody recorded, are skipped. They are logged and never read as text.
  send_raw_steering(bench, run, R"({"note":"raw text","by":"someone"})", "r-1");
  send_raw_steering(bench, run, R"("a bare string")", "r-2");
  send_raw_steering(bench, run, R"({"note_id":"no-such-note"})", "r-3");
  send_raw_steering(bench, run, std::format(R"({{"note_id":"{}"}})", note_id), "r-4");

  REQUIRE(bench.cli({"gate", "approve", only_gate(bench).id_}).code_ == 0);
  REQUIRE(text_field(parsed(settle(bench, run)), "/status") == "waiting_user");
  // The history's record of the signal the receive took is the id and nothing else.
  auto const exported = bench.cli({"run", "export", run});
  INFO(exported.out_ << exported.err_);
  REQUIRE(exported.code_ == 0);
  CHECK(exported.out_.contains(
      std::format(R"("name":"centurion.steer","ordinal":1,"payload":{{"note_id":"{}"}},"schema_version":1)", note_id)));
  REQUIRE(bench.cli({"gate", "approve", only_gate(bench).id_}).code_ == 0);
  auto const doc = parsed(settle(bench, run));
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/first/0/note") == "text that only the store may hold");
  // The same note id sent twice is one note.
  CHECK_FALSE(doc.root().at_pointer("/result/result/first/1").has_value());
  auto const logs = doc.root().at_pointer("/result/logs").and_then([](engine::json::value v) { return v.get_array(); });
  REQUIRE(logs.has_value());
  auto joined = std::string{};
  for (auto const line : *logs) {
    joined += line.get<std::string>().value_or("") + "\n";
  }
  CHECK(joined.contains("steer-3 carries no note id and is skipped"));
  CHECK(joined.contains("steer-4 carries no note id and is skipped"));
  CHECK(joined.contains("note no-such-note is not in the store for this run and is skipped"));
  CHECK(joined.contains("repeats note " + note_id));
  // The drain read the notes in one store call, under the key of the first signal.
  CHECK(history_of(bench, run).contains(R"("command_key":"phase-0.steer-2.notes")"));
#endif
}

TEST_CASE("steering a run that is unknown, or not the principal's, writes no note", "[centurion][agent][gate-cli][steering]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const run = text_field(parsed(bench.start("workflow-gate", R"({"mode":"steer"})")), "/id");

  auto const unknown = bench.cli({"steer", "no-such-run", "hello", "--key", "u-1"});
  CHECK(unknown.code_ == 1);
  CHECK(unknown.err_.contains("not found"));
  CHECK(bench.cli({"--principal", "mallory", "steer", run, "hello", "--key", "u-2"}).code_ == 1);

  {
    auto reader = open_gate_store(bench);
    for (auto const& root : {run, std::string{"no-such-run"}}) {
      auto notes = store::list_steering_notes(reader.connection_, root);
      REQUIRE(notes.has_value());
      CHECK(notes->empty());
    }
  }
  // And no signal was sent: the first drain finds nothing.
  REQUIRE(bench.cli({"gate", "approve", only_gate(bench).id_}).code_ == 0);
  REQUIRE(text_field(parsed(settle(bench, run)), "/status") == "waiting_user");
  REQUIRE(bench.cli({"gate", "approve", only_gate(bench).id_}).code_ == 0);
  auto const doc = parsed(settle(bench, run));
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK_FALSE(doc.root().at_pointer("/result/result/first/0").has_value());
#endif
}

// A drain reads at most 32 signals, as it did when the note was in the signal: the 33rd waits for the next drain.
TEST_CASE("a drain reads at most 32 notes and the rest wait for the next", "[centurion][agent][gate-cli][steering]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const run = text_field(parsed(bench.start("workflow-gate", R"({"mode":"steer"})")), "/id");
  for (int number = 1; number <= 33; ++number) {
    send_steering(bench, run, std::format("note-{}", number), std::format("k-{}", number));
  }
  REQUIRE(bench.cli({"gate", "approve", only_gate(bench).id_}).code_ == 0);
  REQUIRE(text_field(parsed(settle(bench, run)), "/status") == "waiting_user");
  REQUIRE(bench.cli({"gate", "approve", only_gate(bench).id_}).code_ == 0);
  auto const doc = parsed(settle(bench, run));
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/first/0/note") == "note-1");
  CHECK(text_field(doc, "/result/result/first/31/note") == "note-32");
  CHECK_FALSE(doc.root().at_pointer("/result/result/first/32").has_value());
  CHECK(text_field(doc, "/result/result/second/0/note") == "note-33");
  CHECK_FALSE(doc.root().at_pointer("/result/result/second/1").has_value());
#endif
}

// A note is for one run. Its id, sent to another run of the tree, finds no note there; the run's own note is read.
TEST_CASE("a note id delivered to another run of the tree is skipped there", "[centurion][agent][gate-cli][steering]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_gate_test(bench);
  auto const ran = bench.start("workflow-gate", R"({"mode":"steer-child"})");
  INFO(ran.out_ << ran.err_);
  auto const root      = text_field(parsed(ran), "/id");
  auto const questions = pending_questions(bench);
  REQUIRE(questions.size() == 1);
  auto const child = questions.front().run_id_;
  REQUIRE(child != root);

  auto const root_note  = send_steering(bench, root, "for the root", "t-1");
  auto const child_note = send_steering(bench, child, "for the child", "t-2");
  CHECK(root_note != child_note);
  // The root's note id reaches the child as well, after the child's own.
  send_raw_steering(bench, child, std::format(R"({{"note_id":"{}"}})", root_note), "t-3");

  REQUIRE(bench.cli({"gate", "approve", questions.front().id_}).code_ == 0);
  auto const finished = settle(bench, root);
  INFO(finished.out_ << finished.err_);
  auto const doc = parsed(finished);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/child/notes/0") == "for the child");
  CHECK_FALSE(doc.root().at_pointer("/result/result/child/notes/1").has_value());
  CHECK(text_field(doc, "/result/result/mine/0/note") == "for the root");
  CHECK_FALSE(doc.root().at_pointer("/result/result/mine/1").has_value());
#endif
}

namespace {

// A directory whose name is short enough for a Unix socket path beside the database.
struct short_scratch {
  std::filesystem::path path_ = std::filesystem::temp_directory_path() /
                                std::format("cg-{}", std::chrono::steady_clock::now().time_since_epoch().count() % 1000000000);
  short_scratch() {
    std::filesystem::create_directories(path_);
  }
  short_scratch(short_scratch const&)                    = delete;
  auto operator=(short_scratch const&) -> short_scratch& = delete;
  ~short_scratch() {
    auto ignored = std::error_code{};
    std::filesystem::remove_all(path_, ignored);
  }
};

// Waits until @p run is completed, as `run show` reads it while a daemon drives the run. @p cli must not share an extension
// registry with the daemon's runtime: a command that opens a runtime binds the registry's Lua activities to its own executor.
auto wait_completed(std::function<outcome(std::vector<std::string>)> const& cli, std::string const& run) -> outcome {
  auto shown = outcome{};
  for (auto tries = 0; tries < 600; ++tries) {
    shown = cli({"--json", "run", "show", run});
    if (shown.out_.contains(R"("status":"completed")")) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
  }
  return shown;
}

} // namespace

// The same list and approve through a daemon that serves the database, as colours_session.t.cpp serves one in-process.
// centuriond's composition serves the database: the engine's operations, Centurion's write operations, and
// interaction.answer and run.signal withheld from every socket caller.
TEST_CASE("gate list, approve and watch go through a daemon that serves the database", "[centurion][agent][gate-cli][daemon]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  auto space = short_scratch{};
  // The database moves to a short path for the socket: the store moves with it, so the daemon and the commands name one file.
  bench.base_ = ungated(centurion::host::runtime_options(space.path_ / "c.db", bench.registry_, bench.settings()));
  install_gate_test(bench);

  auto const& database = bench.base_.database_.path_;
  {
    // `serve` migrates the store before it takes the lock.
    auto const where = store::environment_location(database);
    REQUIRE(where.has_value());
    REQUIRE(store::open_writer(*where, store::identity_of(database), store::migration_mode::apply).has_value());
  }
  auto lock = engine::transport::daemon_lock::acquire(database);
  REQUIRE(lock.has_value());
  auto host = engine::runtime::runtime::open(bench.base_);
  REQUIRE(host.has_value());
  REQUIRE(host->recover().has_value());
  auto serving = engine::transport::server::start(*host, *lock, centurion::daemon::serve_options(database));
  REQUIRE(serving.has_value());
  REQUIRE(host->start().has_value());
  REQUIRE(engine::transport::served_by(bench.base_.database_.path_).has_value());

  // The commands run as another process would: with their own registry, apart from the one the daemon's runtime serves.
  auto clients = engine::async::thread_executor{};
  auto made    = centurion::host::make_extensions(clients);
  REQUIRE(made.has_value());
  REQUIRE(centurion::host::add_agent_activity(**made).has_value());
  REQUIRE(centurion::host::add_workspace_activity(**made).has_value());
  REQUIRE(centurion::host::add_store_activity(**made).has_value());
  REQUIRE(centurion::host::add_store_read_activity(**made).has_value());
  REQUIRE(centurion::host::add_store_document_activity(**made).has_value());
  auto const client_base = ungated(centurion::host::runtime_options(bench.base_.database_.path_, *made, bench.settings()));
  auto const cli         = [&](std::vector<std::string> words) {
    words.insert(words.begin(), {"--database", bench.base_.database_.path_});
    return run_app(client_base, std::move(words));
  };

  auto const started =
      cli({"--json", "run", "start", "workflow-gate", "--input", R"({"mode":"flow"})", "--wait", "--timeout", "60"});
  INFO(started.out_ << started.err_);
  auto const run = text_field(parsed(started), "/id");
  REQUIRE_FALSE(run.empty());
  auto const pending = parsed(cli({"--json", "interaction", "list"}));
  auto const gate    = pending_question{text_field(pending, "/0/id"), text_field(pending, "/0/run_id"),
                                        text_field(pending, "/0/type"), text_field(pending, "/0/prompt")};
  REQUIRE_FALSE(gate.id_.empty());

  // The watch shows the gate's name and the id that `gate approve` takes.
  auto watched = outcome{};
  auto watcher = std::jthread([&] { watched = cli({"run", "watch", run}); });
  std::this_thread::sleep_for(std::chrono::milliseconds{1200});

  auto const listed = cli({"--json", "gate", "list", run});
  INFO(listed.out_ << listed.err_);
  REQUIRE(listed.code_ == 0);
  auto const rows = parsed(listed);
  CHECK(text_field(rows, "/gates/0/interaction_id") == gate.id_);
  CHECK(text_field(rows, "/gates/0/name") == "review");
  CHECK(text_field(rows, "/gates/0/status") == "pending");

  // The engine's direct answer and signal are withheld from the CLI's principal while centuriond serves: only Centurion's
  // operations reach the run.
  auto const direct = cli({"interaction", "answer", gate.id_, "approve", "--key", "direct-1"});
  INFO(direct.out_ << direct.err_);
  CHECK(direct.code_ != 0);
  CHECK(direct.err_.contains("unsupported"));
  auto const signalled = cli({"run", "signal", run, "centurion.steer", "--payload", R"({"note_id":"x"})", "--key", "direct-2"});
  INFO(signalled.out_ << signalled.err_);
  CHECK(signalled.code_ != 0);
  CHECK(signalled.err_.contains("unsupported"));
  // `--local` is refused while a daemon serves the database.
  CHECK(cli({"steer", run, "from this process", "--local"}).code_ != 0);
  CHECK(cli({"gate", "approve", run, "--local"}).code_ != 0);
  // A person who maps to an actor and holds every grant, but does not own the run, finds no run.
  REQUIRE(cli({"actor", "add", "person", "bob", "--for-principal", "bob"}).code_ == 0);
  REQUIRE(cli({"actor", "grant", "bob", "begin,gate.answer,steer"}).code_ == 0);
  auto const foreign = cli({"--principal", "bob", "gate", "approve", run});
  INFO(foreign.out_ << foreign.err_);
  CHECK(foreign.code_ == 1);
  CHECK(foreign.err_.contains("not_found"));
  CHECK(cli({"--principal", "bob", "steer", run, "not mine"}).code_ == 1);

  // A note sent through centurion.steer while the daemon serves is read by the run's drain after the approval.
  auto const steered = cli({"--json", "steer", run, "from the cli", "--key", "s-1"});
  INFO(steered.out_ << steered.err_);
  REQUIRE(steered.code_ == 0);
  CHECK(text_field(parsed(steered), "/actor/name") == "owner");
  CHECK(text_field(parsed(steered), "/grant") == "steer");
  auto const note_id  = text_field(parsed(steered), "/note_id");
  auto const approved = cli({"gate", "approve", run, "--key", "d-1"});
  INFO(approved.out_ << approved.err_);
  REQUIRE(approved.code_ == 0);
  CHECK(approved.out_.contains("resolved gate review to interaction " + gate.id_));
  // The engine holds the decision and the ids of the record, and nothing else.
  {
    auto asked = host->interactions().get(gate.id_);
    REQUIRE(asked.has_value());
    REQUIRE(asked->has_value());
    REQUIRE((**asked).response_json_.has_value());
    auto outer = engine::json::document::parse(*(**asked).response_json_);
    REQUIRE(outer.has_value());
    auto inner = engine::json::document::parse(outer->root().get<std::string>().value_or(""));
    REQUIRE(inner.has_value());
    auto keys = std::vector<std::string>{};
    for (auto const member : inner->root().get_object().value()) {
      keys.emplace_back(member.key_);
    }
    std::ranges::sort(keys);
    CHECK(keys == std::vector<std::string>{"answer_id", "decision", "interaction_id"});
  }
  auto const replayed = cli({"gate", "approve", gate.id_, "--key", "d-1"});
  INFO(replayed.out_ << replayed.err_);
  CHECK(replayed.code_ == 0);
  CHECK(replayed.out_.contains("replayed"));
  auto const again = cli({"gate", "approve", gate.id_, "--key", "d-2"});
  CHECK(again.code_ == 1);
  CHECK(again.err_.contains("already answered"));
  CHECK(cli({"gate", "reject", gate.id_, "--reason", "late", "--key", "d-3"}).code_ == 1);

  auto const finished = wait_completed(cli, run);
  INFO(finished.out_ << finished.err_);
  auto const doc = parsed(finished);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/decision") == "approve");
  CHECK(text_field(doc, "/result/result/by_claimed") == "local");
  CHECK(text_field(doc, "/result/result/notes/0/note") == "from the cli");
  // The command wrote its answer attempt to the store the daemon's workflow read, and the workflow settled the gate in it.
  {
    auto reader  = open_gate_store(bench);
    auto answers = store::list_gate_answers(reader.connection_, run, run, "phase-2.gate-2");
    REQUIRE(answers.has_value());
    REQUIRE(answers->size() == 1);
    CHECK(answers->front().content_.decision_ == "approve");
    CHECK(answers->front().content_.by_principal_ == "local");
    CHECK(answers->front().content_.interaction_id_ == gate.id_);
    auto const settled = settlement_of(bench, run, "phase-2.gate-2");
    REQUIRE(settled.has_value());
    CHECK(settled->content_.answer_id_ == answers->front().content_.answer_id_);
    // Each row's action record names the actor and the grant it was given under, and that it reached the run.
    auto owner = store::find_actor(reader.connection_, store::actor_kind::person, "owner");
    REQUIRE(owner.has_value());
    REQUIRE(owner->has_value());
    auto const answered =
        store::get_action_record(reader.connection_, run, "gate_answer",
                                 store::gate_answer_record_key(run, "phase-2.gate-2", answers->front().content_.answer_id_));
    REQUIRE(answered.has_value());
    REQUIRE(answered->has_value());
    CHECK((**answered).actor_id_ == (**owner).actor_id_);
    CHECK((**answered).action_ == "gate.answer");
    CHECK((**answered).principal_ == std::optional<std::string>{"local"});
    CHECK((**answered).request_key_ == std::optional<std::string>{"d-1"});
    CHECK((**answered).state_ == store::action_state::delivered);
    auto const noted = store::get_action_record(reader.connection_, run, "steering_note", note_id);
    REQUIRE(noted.has_value());
    REQUIRE(noted->has_value());
    CHECK((**noted).actor_id_ == (**owner).actor_id_);
    CHECK((**noted).action_ == "steer");
    CHECK((**noted).state_ == store::action_state::delivered);
  }
  watcher.join();
  INFO(watched.out_ << watched.err_);
  CHECK(watched.out_.contains("Awaiting gate review (" + gate.id_ + ")   Review the plan before the build step"));

  // A principal that does not own the run is refused through the daemon too.
  CHECK(cli({"--principal", "mallory", "gate", "list", run}).code_ == 1);
  serving->stop();
#endif
}

// `run watch` names the vendor of each agent call: the worked example runs
// through a daemon that serves the database, and the watch of the finished run prints `vendor claude` beside the build
// call and `vendor codex` beside the review.
TEST_CASE("run watch prints the vendor of each agent call", "[centurion][agent][library][mixed][daemon]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench  = agent_bench{};
  auto space  = short_scratch{};
  bench.base_ = ungated(centurion::host::runtime_options(space.path_ / "c.db", bench.registry_, bench.settings()));
  install_vendors_test(bench);
  auto const& database = bench.base_.database_.path_;
  {
    auto const where = store::environment_location(database);
    REQUIRE(where.has_value());
    REQUIRE(store::open_writer(*where, store::identity_of(database), store::migration_mode::apply).has_value());
  }
  auto lock = engine::transport::daemon_lock::acquire(database);
  REQUIRE(lock.has_value());
  auto host = engine::runtime::runtime::open(bench.base_);
  REQUIRE(host.has_value());
  REQUIRE(host->recover().has_value());
  auto serving = engine::transport::server::start(*host, *lock, centurion::daemon::serve_options(database));
  REQUIRE(serving.has_value());
  REQUIRE(host->start().has_value());

  auto clients = engine::async::thread_executor{};
  auto made    = centurion::host::make_extensions(clients);
  REQUIRE(made.has_value());
  REQUIRE(centurion::host::add_agent_activity(**made).has_value());
  auto const client_base = ungated(centurion::host::runtime_options(database, *made, bench.settings()));
  auto const cli         = [&](std::vector<std::string> words) {
    words.insert(words.begin(), {"--database", database});
    return run_app(client_base, std::move(words));
  };

  auto const started =
      cli({"--json", "run", "start", "workflow-vendors", "--input", R"({"mode":"worked-example"})", "--wait", "--timeout", "60"});
  INFO(started.out_ << started.err_);
  auto const doc = parsed(started);
  REQUIRE(text_field(doc, "/status") == "completed");
  auto const watched = cli({"run", "watch", text_field(doc, "/id")});
  INFO(watched.out_ << watched.err_);
  CHECK(watched.code_ == 0);
  CHECK(watched.out_.contains("activity.completed   phase-1.agent-1   vendor claude"));
  CHECK(watched.out_.contains("activity.completed   phase-2.agent-2   vendor codex"));
  serving->stop();
#endif
}

// A known gap: every route through centuriond checks the actor's grant, but a process of
// the same uid that opens the database in-process is not stopped. This test pins that known gap: the engine's `--daemon
// never run signal` and `--daemon never interaction answer` signal and answer while centuriond serves the database and
// withholds both from every socket caller. Centurion's own commands refuse `--local` and `--daemon never` while it serves;
// the engine's commands do not, and that is the gap.
TEST_CASE("known gap: --daemon never interaction answer still answers in-process while centuriond serves",
          "[centurion][agent][gate-cli][daemon]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench  = agent_bench{};
  auto space  = short_scratch{};
  bench.base_ = ungated(centurion::host::runtime_options(space.path_ / "c.db", bench.registry_, bench.settings()));
  install_gate_test(bench);
  auto const& database = bench.base_.database_.path_;
  {
    auto const where = store::environment_location(database);
    REQUIRE(where.has_value());
    REQUIRE(store::open_writer(*where, store::identity_of(database), store::migration_mode::apply).has_value());
  }
  auto lock = engine::transport::daemon_lock::acquire(database);
  REQUIRE(lock.has_value());
  auto host = engine::runtime::runtime::open(bench.base_);
  REQUIRE(host.has_value());
  REQUIRE(host->recover().has_value());
  auto serving = engine::transport::server::start(*host, *lock, centurion::daemon::serve_options(database));
  REQUIRE(serving.has_value());
  REQUIRE(host->start().has_value());

  auto clients = engine::async::thread_executor{};
  auto made    = centurion::host::make_extensions(clients);
  REQUIRE(made.has_value());
  REQUIRE(centurion::host::add_agent_activity(**made).has_value());
  REQUIRE(centurion::host::add_workspace_activity(**made).has_value());
  REQUIRE(centurion::host::add_store_activity(**made).has_value());
  REQUIRE(centurion::host::add_store_read_activity(**made).has_value());
  REQUIRE(centurion::host::add_store_document_activity(**made).has_value());
  auto const client_base = ungated(centurion::host::runtime_options(database, *made, bench.settings()));
  auto const cli         = [&](std::vector<std::string> words) {
    words.insert(words.begin(), {"--database", database});
    return run_app(client_base, std::move(words));
  };

  auto const started =
      cli({"--json", "run", "start", "workflow-gate", "--input", R"({"mode":"plain"})", "--wait", "--timeout", "60"});
  INFO(started.out_ << started.err_);
  REQUIRE_FALSE(text_field(parsed(started), "/id").empty());
  auto const pending = parsed(cli({"--json", "interaction", "list"}));
  auto const id      = text_field(pending, "/0/id");
  REQUIRE_FALSE(id.empty());

  auto const run = text_field(pending, "/0/run_id");
  REQUIRE_FALSE(run.empty());

  // Through the daemon the answer and the signal are withheld, and Centurion's own in-process route is refused.
  auto const withheld = cli({"interaction", "answer", id, "yes", "--key", "gap-1"});
  INFO(withheld.out_ << withheld.err_);
  CHECK(withheld.err_.contains("unsupported"));
  auto const unsignalled = cli({"run", "signal", run, "centurion.steer", "--payload", R"({"note_id":"x"})", "--key", "gap-3"});
  INFO(unsignalled.out_ << unsignalled.err_);
  CHECK(unsignalled.err_.contains("unsupported"));
  CHECK(cli({"--daemon", "never", "steer", run, "beside the daemon"}).code_ != 0);
  // In-process the signal goes in: the known gap, same uid, no grant check, no store row.
  auto const signalled =
      cli({"--daemon", "never", "run", "signal", run, "centurion.steer", "--payload", R"({"note_id":"x"})", "--key", "gap-4"});
  INFO(signalled.out_ << signalled.err_);
  CHECK(signalled.code_ == 0);
  // In-process it answers: the known gap, same uid, no grant check.
  auto const bypass = cli({"--daemon", "never", "interaction", "answer", id, "yes", "--key", "gap-2"});
  INFO(bypass.out_ << bypass.err_);
  CHECK(bypass.code_ == 0);
  CHECK(parsed(cli({"--json", "interaction", "list"})).root().at_pointer("/0/id").has_value() == false);
  serving->stop();
#endif
}

// ---------------------------------------------------------------------------------------------------------------------
// The workspace snapshot `centurion.workspace@1` over the read-only `workspace.changes` capability, and wf.changes,
// with the fake claude. The git reads themselves are tested in src/capabilities/workspace_changes.t.cpp.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

// Installs the workflow-changes test bundle, with its repository placeholders replaced, and adds a .gitignore to the
// bench repository before any worktree is cut from it, so the fake claude's build.log is ignored.
auto install_changes_test(agent_bench const& bench) -> void {
  write_file(bench.repository_ / ".gitignore", "*.log\n");
  REQUIRE(run_shell("git -C '" + bench.repository_.string() + "' add -A && git -C '" + bench.repository_.string() +
                    "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m ignore") == 0);
  auto const source = std::filesystem::path{CENTURION_WORKFLOW_CHANGES};
  auto const test   = bench.bundles_ / "workflow-changes";
  std::filesystem::create_directories(test);
  std::filesystem::copy_file(source / "main.lua", test / "main.lua");
  auto manifest = std::string{};
  {
    auto in = std::ifstream{source / "bundle.json", std::ios::binary};
    manifest.assign(std::istreambuf_iterator<char>{in}, {});
  }
  constexpr auto placeholder = std::string_view{"/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH"};
  for (auto at = manifest.find(placeholder); at != std::string::npos; at = manifest.find(placeholder)) {
    manifest.replace(at, placeholder.size(), bench.repository_.string());
  }
  write_file(test / "bundle.json", manifest);
  bench.install();
}

// The "status path" text of each file of a snapshot at @p pointer.
auto snapshot_files(engine::json::document const& doc, std::string const& pointer) -> std::vector<std::string> {
  auto const files = doc.root().at_pointer(pointer + "/files").and_then([](engine::json::value v) { return v.get_array(); });
  REQUIRE(files.has_value());
  auto out = std::vector<std::string>{};
  for (auto const file : *files) {
    auto const status = file.at_key("status").and_then([](engine::json::value v) { return v.get<std::string>(); });
    auto const path   = file.at_key("path").and_then([](engine::json::value v) { return v.get<std::string>(); });
    REQUIRE((status && path));
    out.push_back(*status + " " + *path);
  }
  return out;
}

} // namespace

TEST_CASE("wf.changes records a snapshot of what an agent edited, and replay returns the record",
          "[centurion][agent][library][changes]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_changes_test(bench);
  auto const ran = bench.start("workflow-changes", R"({"mode":"edit"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(ran.code_ == 0);
  CHECK(text_field(doc, "/status") == "completed");
  CHECK(launches(bench.log_) == 1);

  // The edited tracked file and the new file are listed, the ignored build.log is not, and the diff holds the change.
  auto const files = snapshot_files(doc, "/result/result/snapshot");
  CHECK(files == std::vector<std::string>{"? NEW.txt", "M NOTES.md"});
  auto const diff = text_field(doc, "/result/result/snapshot/diff");
  CHECK(diff.contains("+The agent added this line."));
  CHECK(diff.contains("+++ b/NEW.txt"));
  CHECK(diff.contains("+a new file"));
  CHECK_FALSE(diff.contains("build"));
  CHECK(text_field(doc, "/result/result/snapshot/base_commit").size() == 40);
  CHECK(text_field(doc, "/result/result/snapshot/base_commit") == text_field(doc, "/result/result/snapshot/head"));
  CHECK_FALSE(doc.root().at_pointer("/result/result/snapshot/truncated")->get<bool>().value());
  CHECK(text_field(doc, "/result/phase") == "Review");

  // The call is one idempotent capability call in the effect log. The store is the record of the snapshot: the
  // effect log holds the call and a reference to the row, never the files or the diff.
  auto const run     = text_field(doc, "/id");
  auto const effects = bench.cli({"--json", "run", "effects", run});
  INFO(effects.out_ << effects.err_);
  REQUIRE(effects.code_ == 0);
  CHECK(effects.out_.contains(R"("capability":"workspace.changes")"));
  CHECK(effects.out_.contains(R"("implementation":"workspace.changes/git@1")"));
  CHECK(effects.out_.contains(R"("state":"finished")"));
  CHECK(effects.out_.contains(R"("record":"workspace_snapshot")"));
  CHECK(effects.out_.contains(R"("key":"phase-2.changes-2")"));
  CHECK_FALSE(effects.out_.contains("The agent added this line."));
  CHECK_FALSE(effects.out_.contains("+a new file"));
  CHECK(history_of(bench, run).contains("phase-2.changes-2"));

  // The row is in Centurion's store, under the root run and the run that called, with the files and the diff.
  auto const row = [&] {
    auto reader = open_gate_store(bench);
    auto rows   = store::list_workspace_snapshots(reader.connection_, run, std::nullopt);
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 1);
    return std::move(rows->front());
  }();
  CHECK(row.writer_run_id_ == run);
  CHECK(row.call_key_ == "phase-2.changes-2");
  CHECK(row.content_.label_ == "after the build");
  CHECK(row.content_.base_commit_ == text_field(doc, "/result/result/snapshot/base_commit"));
  CHECK(row.content_.diff_ == diff);
  CHECK(effects.out_.contains(row.sha256_));

  // The reader Explorer uses returns the same, and reads the store: base commit, head, files and diff.
  auto const history = bench.cli({"--json", "workspace", "history", run});
  INFO(history.out_ << history.err_);
  REQUIRE(history.code_ == 0);
  auto const shown = parsed(history);
  CHECK(text_field(shown, "/format") == "centurion.workspace.v1");
  CHECK(text_field(shown, "/root_run_id") == run);
  CHECK(text_field(shown, "/snapshots/0/key") == "phase-2.changes-2");
  CHECK(text_field(shown, "/snapshots/0/writer_run_id") == run);
  CHECK(text_field(shown, "/snapshots/0/base_commit") == row.content_.base_commit_);
  CHECK(text_field(shown, "/snapshots/0/head") == row.content_.head_);
  CHECK(snapshot_files(shown, "/snapshots/0") == std::vector<std::string>{"? NEW.txt", "M NOTES.md"});
  CHECK(text_field(shown, "/snapshots/0/diff") == diff);
  CHECK(bench.cli({"workspace", "history", run, "--run", run}).code_ == 0);
  CHECK(bench.cli({"workspace", "history", run, "--run", "someone-else"}).code_ == 1);
  // The engine is asked who owns the run: another principal gets what an unknown run gets.
  auto const stranger = bench.cli({"--principal", "mallory", "workspace", "history", run});
  CHECK(stranger.code_ == 1);
  CHECK(stranger.err_.contains("not found"));
  CHECK_FALSE(stranger.out_.contains("NEW.txt"));

  // The worktree changes after the call; replay launches nothing and reads nothing, and the record stays what it was.
  auto const worktree = bench.space_.path_ / "state" / "worktrees" / run;
  REQUIRE(std::filesystem::exists(worktree / "NEW.txt"));
  std::filesystem::remove(worktree / "NEW.txt");
  auto const replayed = bench.cli({"--json", "run", "replay", run});
  INFO(replayed.out_ << replayed.err_);
  REQUIRE(replayed.code_ == 0);
  CHECK(replayed.out_.contains(R"("verdict":"consistent")"));
  CHECK(launches(bench.log_) == 1);
  auto const after = bench.cli({"--json", "workspace", "history", run});
  CHECK(after.out_.contains("NEW.txt"));
#endif
}

TEST_CASE("wf.changes before any worktree exists returns nil and no_worktree, and creates no worktree",
          "[centurion][agent][library][changes]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_changes_test(bench);
  auto const ran = bench.start("workflow-changes", R"({"mode":"before-worktree"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(ran.code_ == 0);
  CHECK(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/err/error") == "no_worktree");
  CHECK_FALSE(doc.root().at_pointer("/result/result/snapshot").has_value());
  CHECK(launches(bench.log_) == 0);
  CHECK_FALSE(std::filesystem::exists(bench.space_.path_ / "state" / "worktrees"));
#endif
}

TEST_CASE("two snapshots in one run each read the tree as it was, and an omitted label is empty",
          "[centurion][agent][library][changes]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_changes_test(bench);
  auto const ran = bench.start("workflow-changes", R"({"mode":"twice"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(ran.code_ == 0);
  CHECK(snapshot_files(doc, "/result/result/first").empty());
  CHECK(snapshot_files(doc, "/result/result/second") == std::vector<std::string>{"? NEW.txt", "M NOTES.md"});
  CHECK(text_field(doc, "/result/result/first/diff").empty());

  auto const run     = text_field(doc, "/id");
  auto const history = history_of(bench, run);
  CHECK(history.contains("phase-0.changes-2"));
  CHECK(history.contains("phase-0.changes-4"));

  auto const unlabelled = bench.start("workflow-changes", R"({"mode":"default-label"})");
  auto const second     = parsed(unlabelled);
  REQUIRE(unlabelled.code_ == 0);
  auto const effects = bench.cli({"--json", "run", "effects", text_field(second, "/id")});
  CHECK(effects.out_.contains(R"("label":"")"));
#endif
}

TEST_CASE("a second snapshot call under the same key returns the first, and no_worktree writes nothing",
          "[centurion][agent][library][changes]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_changes_test(bench);
  {
    auto const ran = bench.start("workflow-changes", R"({"mode":"repeat-key"})");
    INFO(ran.out_ << ran.err_);
    auto const doc = parsed(ran);
    REQUIRE(ran.code_ == 0);
    // The agent edited between the two calls, and the second still returns what the first recorded.
    CHECK(snapshot_files(doc, "/result/result/first").empty());
    CHECK(snapshot_files(doc, "/result/result/second").empty());
    CHECK(text_field(doc, "/result/result/second/diff").empty());
    auto reader = open_gate_store(bench);
    auto rows   = store::list_workspace_snapshots(reader.connection_, text_field(doc, "/id"), std::nullopt);
    REQUIRE(rows.has_value());
    REQUIRE(rows->size() == 1);
    CHECK(rows->front().call_key_ == "same");
    CHECK(rows->front().content_.label_ == "first");
  }
  {
    // A call before any worktree exists records nothing, and the store was not even opened for it to write.
    auto const early = bench.start("workflow-changes", R"({"mode":"before-worktree"})");
    auto const doc   = parsed(early);
    REQUIRE(early.code_ == 0);
    auto reader = open_gate_store(bench);
    auto rows   = store::list_workspace_snapshots(reader.connection_, text_field(doc, "/id"), std::nullopt);
    REQUIRE(rows.has_value());
    CHECK(rows->empty());
    CHECK(bench.cli({"workspace", "history", text_field(doc, "/id")}).code_ == 1);
  }
#endif
}

TEST_CASE("a changes refusal fails the run with its code and the log", "[centurion][agent][library][changes]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_changes_test(bench);
  auto const [mode, code] = GENERATE(table<std::string_view, std::string_view>({
      {"changes-in-thunk", "changes_in_thunk"},
      {"bad-label", "invalid_changes"},
      {"long-label", "invalid_changes"},
      {"control-label", "invalid_changes"},
  }));
  CAPTURE(mode, code);
  auto const ran = bench.start("workflow-changes", R"({"mode":")" + std::string{mode} + R"("})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  CHECK(text_field(doc, "/status") == "failed");
  CHECK(text_field(doc, "/error/code") == code);
  CHECK(text_field(doc, "/error/logs/0") == "before the refusal");
  CHECK(launches(bench.log_) == 0);
#endif
}

TEST_CASE("the workspace snapshot is refused without its grant and from a script", "[centurion][agent][changes]") {
  auto       bench = agent_bench{};
  auto const call  = std::string_view{R"lua(
return workflow.complete(workflow.activity("look", "centurion.workspace@1", json.encode({ label = "x", key = "k" })))
)lua"};
  SECTION("a bundle that holds only the agent grant") {
    bench.bundle("changes-ungranted", call, bench.grants());
    bench.install();
    auto const ran = bench.start("changes-ungranted", R"({"prompt":"ok-text"})");
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ != 0);
    CHECK(ran.out_.contains("capability_not_granted"));
    CHECK_FALSE(std::filesystem::exists(bench.log_));
  }
  SECTION("a script, which is not an installed bundle") {
    auto const grants = R"([{"capability":"workspace.changes","limits":{"repository":")" + bench.repository_.string() + R"("}}])";
    auto const ran    = bench.script(call, grants);
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ != 0);
    CHECK(ran.out_.contains("workspace_admission_refused"));
  }
  SECTION("a call whose input is not a label") {
    auto const grants =
        bench.grants(R"(,{"capability":"workspace.changes","limits":{"repository":")" + bench.repository_.string() + R"("}})");
    bench.bundle("changes-bad-input", R"lua(
return workflow.complete(workflow.activity("look", "centurion.workspace@1", json.encode({ label = "x", key = "k", extra = true })))
)lua",
                 grants);
    bench.install();
    auto const ran = bench.start("changes-bad-input", R"({"prompt":"ok-text"})");
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ != 0);
    CHECK(ran.out_.contains("workspace_input_refused"));
  }
}

TEST_CASE("workspace.changes limits outside the closed schema are refused at the start", "[centurion][agent][changes]") {
  auto       bench = agent_bench{};
  auto const noop  = std::string_view{R"lua(return workflow.complete("{}"))lua"};
  auto const with  = [&](std::string const& limits) {
    return bench.script(noop, R"([{"capability":"workspace.changes","limits":)" + limits + "}]");
  };
  SECTION("the closed limits pass") {
    auto const ran = with(R"({"repository":")" + bench.repository_.string() + R"("})");
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ == 0);
  }
  SECTION("an extra limit") {
    auto const ran = with(R"({"repository":")" + bench.repository_.string() + R"(","models":["haiku"]})");
    CHECK(ran.code_ != 0);
    CHECK((ran.out_ + ran.err_).contains("grant_refused"));
  }
  SECTION("a relative repository") {
    auto const ran = with(R"({"repository":"repo"})");
    CHECK(ran.code_ != 0);
    CHECK((ran.out_ + ran.err_).contains("grant_refused"));
  }
  SECTION("a repository that is not a work tree") {
    auto const plain = bench.repository_.parent_path() / "plain";
    std::filesystem::create_directories(plain);
    auto const ran = with(R"({"repository":")" + plain.string() + R"("})");
    CHECK(ran.code_ != 0);
    CHECK((ran.out_ + ran.err_).contains("grant_refused"));
  }
}

TEST_CASE("an agent answer of the largest size fits the attempt's result reservation", "[centurion][agent]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  bench.bundle("agent-ask", agent_bench::ask, bench.grants());
  bench.install();
  auto const ran = bench.start("agent-ask", R"({"prompt":"ok-big"})");
  auto const doc = parsed(ran);
  REQUIRE(ran.code_ == 0);
  CHECK(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/outcome") == "completed");
  CHECK(text_field(doc, "/result/answer").size() == 65000);
#endif
}

TEST_CASE("a failed attempt's retry returns the memoized agent call and does not launch claude again", "[centurion][agent]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto       bench = agent_bench{};
  auto const flaky = std::make_shared<flaky_capability>();
  bench.base_.capabilities_.push_back(flaky);
  // A Lua activity that makes the agent call and then a call that fails once, so its second attempt starts from the top.
  REQUIRE(
      bench.registry_
          ->register_lua_activity(engine::extension::activity_descriptor{.namespace_            = "test",
                                                                         .name_                 = "agent_then_flaky",
                                                                         .contract_version_     = 1,
                                                                         .input_schema_digest_  = std::string(64, '0'),
                                                                         .result_schema_digest_ = std::string(64, '0'),
                                                                         .result_nullable_      = false,
                                                                         .effect_ = engine::store::activity_effect::idempotent,
                                                                         .required_capabilities_   = {"agent.run", "test.flaky"},
                                                                         .max_concurrent_attempts_ = 1},
                                  engine::extension::lua_activity_source{
                                      .surface_ = "lua-5.5-activity-v1",
                                      .source_  = R"lua(local answer = capability.call("agent.run", input, { unclear = "fail" })
capability.call("test.flaky", {})
return answer)lua"})
          .has_value());
  REQUIRE(bench.registry_->authorize("test.agent_then_flaky@1", {"agent.run", "test.flaky"}).has_value());
  bench.bundle("agent-flaky", R"lua(
local input = json.decode(workflow.input())
local reply = workflow.activity("ask", "test.agent_then_flaky@1",
  json.encode({ vendor = "claude", model = "haiku", effort = "low", max_budget_usd = 0.2, deadline_ms = 120000,
                prompt = input.prompt }),
  { attempt_timeout_ms = 180000, retry = { max_attempts = 3, initial_ms = 10, jitter = false } })
return workflow.complete(reply)
)lua",
               bench.grants(R"(,{"capability":"test.flaky"})"));
  bench.install();
  auto const ran = bench.start("agent-flaky", R"({"prompt":"ok-text"})");
  auto const doc = parsed(ran);
  REQUIRE(ran.code_ == 0);
  CHECK(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/answer") == "the answer");
  CHECK(launches(bench.log_) == 1);
  auto const effects = bench.cli({"--json", "run", "effects", text_field(doc, "/id")});
  INFO(effects.out_ << effects.err_);
  CHECK(effects.out_.contains(R"("state":"memoized")"));
#endif
}

TEST_CASE("an agent call whose outcome is unclear fails and never launches claude twice", "[centurion][agent]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  REQUIRE(bench.base_.capabilities_.size() == 9);
  REQUIRE(bench.base_.capabilities_[0]->descriptor().name_ == "agent.run");
  bench.base_.capabilities_[0] = std::make_shared<crash_after_launch>(bench.base_.capabilities_[0]);
  bench.bundle("agent-ask", agent_bench::ask, bench.grants());
  bench.install();
  auto const ran = bench.start("agent-ask", R"({"prompt":"ok-text"})");
  auto const doc = parsed(ran);
  CHECK(ran.code_ != 0);
  CHECK(text_field(doc, "/status") == "failed");
  CHECK(ran.out_.contains("effect_outcome_unknown"));
  CHECK(launches(bench.log_) == 1);
#endif
}

TEST_CASE("an agent call from a script run is refused before claude is launched", "[centurion][agent]") {
  auto       bench = agent_bench{};
  auto const ran   = bench.script(R"lua(
local request = { vendor = "claude", model = "haiku", effort = "low", max_budget_usd = 0.2, deadline_ms = 120000,
                  prompt = "ok-text" }
return workflow.complete(workflow.activity("ask", "centurion.agent@1", json.encode(request)))
)lua",
                                  bench.grants());
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ != 0);
  CHECK(ran.out_.contains("agent_admission_refused"));
  CHECK_FALSE(std::filesystem::exists(bench.log_));
}

TEST_CASE("an agent call outside its grant is refused, and a run without the grant never reaches the capability",
          "[centurion][agent]") {
  auto bench = agent_bench{};
  bench.bundle("agent-ask", agent_bench::ask, bench.grants());
  bench.bundle("agent-ungranted", agent_bench::ask, "");
  bench.install();
  SECTION("a model the grant does not name") {
    auto const ran = bench.start("agent-ask", R"({"prompt":"ok-text","model":"opus"})");
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ != 0);
    CHECK(ran.out_.contains("agent_input_refused"));
    CHECK_FALSE(std::filesystem::exists(bench.log_));
  }
  SECTION("no grant at all") {
    auto const ran = bench.start("agent-ungranted", R"({"prompt":"ok-text"})");
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ != 0);
    CHECK(ran.out_.contains("capability_not_granted"));
    CHECK_FALSE(std::filesystem::exists(bench.log_));
  }
}

TEST_CASE("grant limits outside the closed schema, and the reserved session grant, are refused at the start",
          "[centurion][agent]") {
  auto       bench = agent_bench{};
  auto const noop  = std::string_view{R"lua(return workflow.complete("{}"))lua"};
  auto const with  = [&](std::string const& limits) {
    return bench.script(noop, R"([{"capability":"agent.run","limits":)" + limits + "}]");
  };
  auto const repository = bench.repository_.string();
  auto const closed     = [&](std::string_view tools, std::string_view repo, std::string_view budget, std::string_view deadline) {
    return R"({"repository":")" + std::string{repo} + R"(","vendors":["claude"],"models":["haiku"],"efforts":["low"],"tools":)" +
           std::string{tools} + R"(,"max_budget_usd":)" + std::string{budget} + R"(,"max_deadline_ms":)" + std::string{deadline} +
           "}";
  };
  SECTION("the closed limits pass") {
    auto const ran = with(closed(R"(["Read"])", repository, "2", "1200000"));
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ == 0);
  }
  SECTION("Bash is not a granted tool") {
    auto const ran = with(closed(R"(["Bash"])", repository, "2", "1200000"));
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ != 0);
    CHECK((ran.out_ + ran.err_).contains("grant_refused"));
  }
  SECTION("a relative repository") {
    auto const ran = with(closed(R"(["Read"])", "repo", "2", "1200000"));
    CHECK(ran.code_ != 0);
    CHECK((ran.out_ + ran.err_).contains("grant_refused"));
  }
  SECTION("a repository that is not its own real path") {
    auto const link = bench.repository_.parent_path() / "repo-link";
    std::filesystem::create_directory_symlink(bench.repository_, link);
    auto const ran = with(closed(R"(["Read"])", link.string(), "2", "1200000"));
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ != 0);
    CHECK((ran.out_ + ran.err_).contains("grant_refused"));
  }
  SECTION("a bare repository") {
    auto const bare = bench.repository_.parent_path() / "bare.git";
    REQUIRE(run_shell("git init -q --bare '" + bare.string() + "'") == 0);
    auto const ran = with(closed(R"(["Read"])", bare.string(), "2", "1200000"));
    INFO(ran.out_ << ran.err_);
    CHECK(ran.code_ != 0);
    CHECK((ran.out_ + ran.err_).contains("grant_refused"));
  }
  SECTION("a budget over the ceiling") {
    auto const ran = with(closed(R"(["Read"])", repository, "50", "1200000"));
    CHECK(ran.code_ != 0);
    CHECK((ran.out_ + ran.err_).contains("grant_refused"));
  }
  SECTION("a deadline over the ceiling") {
    auto const ran = with(closed(R"(["Read"])", repository, "2", "3600000"));
    CHECK(ran.code_ != 0);
    CHECK((ran.out_ + ran.err_).contains("grant_refused"));
  }
  SECTION("session.run stays reserved") {
    auto const ran = bench.script(noop, R"([{"capability":"session.run","limits":{}}])");
    CHECK(ran.code_ != 0);
    CHECK((ran.out_ + ran.err_).contains("grant_refused"));
  }
  CHECK_FALSE(std::filesystem::exists(bench.log_));
}

TEST_CASE("a child run shares its root run's worktree", "[centurion][agent]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  bench.bundle("agent-ask", agent_bench::ask, bench.grants());
  bench.bundle("agent-parent", R"lua(
local input = json.decode(workflow.input())
local request = json.encode({ vendor = "claude", model = "haiku", effort = "low", max_budget_usd = 0.2, deadline_ms = 120000,
                              prompt = input.prompt })
local mine = json.decode(workflow.activity("parent", "centurion.agent@1", request, { attempt_timeout_ms = 180000 }))
local kid = json.decode(workflow.child("kid", "agent-ask", json.encode({ prompt = "ok-text" })))
return workflow.complete(json.encode({ parent = mine.workspace.path, child = kid.workspace.path,
                                       parent_commit = mine.workspace.base_commit, child_commit = kid.workspace.base_commit }))
)lua",
               bench.grants());
  bench.install();
  auto const ran = bench.start("agent-parent", R"({"prompt":"ok-text"})");
  auto const doc = parsed(ran);
  REQUIRE(ran.code_ == 0);
  CHECK(text_field(doc, "/status") == "completed");
  auto const worktree = text_field(doc, "/result/parent");
  CHECK(worktree.ends_with(text_field(doc, "/id")));
  CHECK(text_field(doc, "/result/child") == worktree);
  CHECK(text_field(doc, "/result/child_commit") == text_field(doc, "/result/parent_commit"));
  CHECK(launches(bench.log_) == 2);
  auto const directories = log_lines(bench.log_, "cwd=");
  REQUIRE(directories.size() == 2);
  CHECK(directories[0] == directories[1]);
  CHECK(std::filesystem::equivalent(directories[0], worktree));
#endif
}

// ---------------------------------------------------------------------------
// The store's location. The runtime options, which build the store capability, are built before the
// command line is parsed, so `main` resolves `--database` by the engine's rule. This runs a real handler through the parser, as
// the commands are, and checks that the resolver and the parser name the same database for each way of giving it.

namespace {

struct database_case {
  std::vector<std::string>   words_;       ///< The words before the probe command.
  std::optional<std::string> environment_; ///< `CENTURION_DATABASE`, when set.
  std::string                expected_;    ///< The database both must name; `@home@` is the case's home directory.
  std::string                config_{};    ///< The home's `config.toml`, when not empty.
};

/// The database the probe command's handler was given.
std::string probed_database;

/// The probe command: records the database its context carries.
auto probe(centurion::engine::commands::context& invocation) -> centurion::engine::commands::exit_code {
  probed_database = invocation.options_.database_.path_.string();
  return centurion::engine::commands::exit_code::ok;
}

/// A tree of the application's own global options and one command, `probe`, which reports the database the options give a
/// handler: the same machinery as the application's, over a tree small enough to carry a command a test adds.
constexpr auto probe_tree = app::declare::cmd(
    {.name_        = "centurion",
     .summary_     = "the application's global options and a probe",
     .options_     = centurion::engine::commands::global_options<app::defaults, app::capacities>(),
     .subcommands_ = app::declare::subcommands(app::declare::cmd({.name_ = "probe", .summary_ = "report the database"}))});

} // namespace

TEST_CASE("the database main resolves before parsing is the one the parser gives a handler", "[centurion][store]") {
  constexpr auto configured = std::string_view{"[daemon]\ndatabase = \"state/c.db\"\n"};
  auto const     cases      = std::vector<database_case>{
      {{"--database", "a.db"}, std::nullopt, "a.db"},
      {{"--database=b.db"}, std::nullopt, "b.db"},
      {{}, "c.db", "c.db"},
      {{}, std::nullopt, "@home@/data/centurion.db"},
      {{}, "", "@home@/data/centurion.db"},
      {{}, std::nullopt, "@home@/state/c.db", std::string{configured}},
      {{}, std::nullopt, "/abs/c.db", "[daemon]\ndatabase = \"/abs/c.db\"\n"},
      {{}, "c.db", "c.db", std::string{configured}},
      {{"--database", "a.db"}, "c.db", "a.db", std::string{configured}},
      {{"--database", "a.db"}, "c.db", "a.db"},
      {{"--database=b.db"}, "c.db", "b.db"},
      {{"--json", "--database", "/abs/dir/x.db", "--principal", "me"}, std::nullopt, "/abs/dir/x.db"},
      {{"--principal", "me", "--database=rel/y.db"}, "c.db", "rel/y.db"},
  };
  for (auto const& row : cases) {
    auto const home = scratch{};
    auto const here = environment_variable{"CENTURION_HOME", home.path_.string()};
    if (!row.config_.empty()) {
      auto out = std::ofstream{home.path_ / "config.toml"};
      out << row.config_;
    }
    auto expected = row.expected_;
    if (auto const at = expected.find("@home@"); at != std::string::npos) {
      expected.replace(at, 6, home.path_.string());
    }
    CAPTURE(row.words_, row.environment_.value_or("<unset>"), expected, row.config_);
    auto const environment = environment_variable{"CENTURION_DATABASE", row.environment_};
    auto       base        = ungated(centurion::host::runtime_options(":memory:", nullptr));

    // The global is accepted before the command word and after it; run both placements of the row's words.
    for (auto const after : {false, true}) {
      probed_database.clear();
      auto words = std::vector<std::string>{"centurion"};
      if (after) {
        words.emplace_back("probe");
      }
      words.insert(words.end(), row.words_.begin(), row.words_.end());
      if (!after) {
        words.emplace_back("probe");
      }
      auto pointers = std::vector<char const*>{};
      for (auto const& word : words) {
        pointers.push_back(word.c_str());
      }
      auto out             = std::ostringstream{};
      auto err             = std::ostringstream{};
      auto host            = centurion::engine::commands::session{base, out, err, centurion::daemon::daemon_defaults()};
      auto lookup          = centurion::daemon::environment{pointers};
      auto options         = host.run_options();
      options.environment_ = lookup;
      auto const table     = centurion::engine::commands::handlers_of<probe_tree>(
          etcli::on<"">(centurion::engine::commands::group(host)),
          etcli::on<"probe">(centurion::engine::commands::handle(host, &probe)));
      auto const code =
          etcli::run(probe_tree, table,
                     etcli::borrowed_arguments::from_process(static_cast<int>(pointers.size()), pointers.data()), options);
      INFO(err.str());
      REQUIRE(code == 0);
      CHECK(probed_database == expected);
      CHECK(app::resolve_database(pointers) == probed_database);
    }
  }
}

// ---------------------------------------------------------------------------------------------------------------------
// Spec versions, the revise gate answer and the stored comment batch: wf.spec_version, wf.gate
// with `revise`, wf.spec_batch and wf.validate_batch, with the fake claude. The record is Centurion's store, which the
// tests read back through `centurion.store`. The file read is tested in src/capabilities/spec_annotations.t.cpp and the
// capability's writes in src/capabilities/spec_capability.t.cpp.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

constexpr auto spec_line = std::string_view{"The colour of the sky in this repo is teal."};

// Installs the workflow-spec test bundle, with its repository placeholders replaced, after adding to the bench repository the
// files the read must refuse. They are committed before any worktree is cut from it.
auto install_spec_test(agent_bench const& bench) -> void {
  auto const& repo = bench.repository_;
  write_file(repo / "big.md", std::string(70'000, 'a'));
  write_file(repo / "quotes.md", std::string(40'000, '"'));
  write_file(repo / "latin1.md", "caf\xE9\n");
  write_file(repo / "src" / "inner.md", "inner\n");
  std::filesystem::create_symlink("NOTES.md", repo / "link.md");
  std::filesystem::create_directory_symlink("src", repo / "linkdir");
  REQUIRE(run_shell("git -C '" + repo.string() + "' add -A && git -C '" + repo.string() +
                    "' -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -q -m files") == 0);
  auto const source = std::filesystem::path{CENTURION_WORKFLOW_SPEC};
  auto const test   = bench.bundles_ / "workflow-spec";
  std::filesystem::create_directories(test);
  std::filesystem::copy_file(source / "main.lua", test / "main.lua");
  auto manifest = std::string{};
  {
    auto in = std::ifstream{source / "bundle.json", std::ios::binary};
    manifest.assign(std::istreambuf_iterator<char>{in}, {});
  }
  constexpr auto placeholder = std::string_view{"/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH"};
  for (auto at = manifest.find(placeholder); at != std::string::npos; at = manifest.find(placeholder)) {
    manifest.replace(at, placeholder.size(), bench.repository_.string());
  }
  write_file(test / "bundle.json", manifest);
  bench.install();
}

// `git hash-object` of @p path in @p directory, as git prints it.
auto git_blob(agent_bench const& bench, std::filesystem::path const& directory, std::string_view path) -> std::string {
  auto const out = bench.space_.path_ / "blob-out";
  REQUIRE(run_shell("git -C '" + directory.string() + "' hash-object -- '" + std::string{path} + "' >'" + out.string() + "'") ==
          0);
  auto in   = std::ifstream{out};
  auto text = std::string{};
  std::getline(in, text);
  return text;
}

// A batch of one comment on line 1 of NOTES.md, for the gate @p gate_key that the run @p gate_run opened, and @p blob.
auto spec_batch_of(std::string_view gate_run, std::string_view gate_key, std::string_view blob,
                   std::string_view text = "Make it purple.") -> centurion::store::spec_batch {
  namespace store = centurion::store;
  auto made       = store::spec_batch{.batch_id_    = {},
                                      .gate_run_id_ = std::string{gate_run},
                                      .gate_key_    = std::string{gate_key},
                                      .spec_path_   = "NOTES.md",
                                      .blob_        = std::string{blob},
                                      .actor_kind_  = "person",
                                      .by_claimed_  = "mn",
                                      .comments_    = {}};
  made.comments_.push_back(store::spec_comment{.id_             = "c1",
                                               .kind_           = "replace",
                                               .first_line_     = 1,
                                               .last_line_      = 1,
                                               .quote_          = std::string{spec_line},
                                               .requirement_id_ = std::nullopt,
                                               .text_           = std::string{text},
                                               .replacement_    = "The colour of the sky in this repo is purple."});
  made.comments_.push_back(store::spec_comment{.id_             = "c2",
                                               .kind_           = "remark",
                                               .first_line_     = 1,
                                               .last_line_      = 1,
                                               .quote_          = std::string{spec_line},
                                               .requirement_id_ = std::nullopt,
                                               .text_           = "Why teal?",
                                               .replacement_    = std::nullopt});
  made.batch_id_ = store::batch_id(made);
  return made;
}

// Centurion's store, beside the bench's engine database.
auto spec_store_file(agent_bench const& bench) -> std::filesystem::path {
  return bench.space_.path_ / "centurion-store.db";
}

// The engine database the bench's store belongs to.
auto spec_store_identity(agent_bench const& bench) -> std::string {
  return centurion::store::identity_of(bench.space_.path_ / "centurion.db");
}

// Stores @p value as a batch of @p run under @p root, as `centurion annotate send` does, and returns its id. By default the run
// is its own root, as a conductor started on its own is.
auto store_batch(agent_bench const& bench, std::string const& run, centurion::store::spec_batch const& value,
                 std::optional<std::string> root = std::nullopt) -> std::string {
  auto writer = centurion::store::open_writer(spec_store_file(bench), spec_store_identity(bench));
  REQUIRE(writer.has_value());
  // The batch answers a gate the store records. The gate the run asked is there already (the library recorded it before it
  // asked), and the write of it again is then a conflict, which is the point; a gate of another run or root is made here.
  static_cast<void>(centurion::store::put_gate(
      *writer, root.value_or(run), value.gate_run_id_, value.gate_key_,
      centurion::store::gate{.name_ = "spec", .summary_ = "Review the spec", .answers_ = {"approve", "reject", "revise"}}));
  REQUIRE(centurion::store::put_spec_batch(*writer, root.value_or(run), run, value).has_value());
  return value.batch_id_;
}

// Everything the store holds for @p run.
auto spec_record_of(agent_bench const& bench, std::string const& run) -> centurion::store::spec_record {
  auto reader = centurion::store::open_reader(spec_store_file(bench), spec_store_identity(bench));
  REQUIRE(reader.has_value());
  if (!*reader) {
    return {};
  }
  auto record = centurion::store::spec_history((*reader)->connection_, run);
  REQUIRE(record.has_value());
  return std::move(*record);
}

// The engine answer `revise` naming @p batch, with no attempt in the store behind it: what a client that skips the CLI sends.
auto raw_revise_answer(std::string const& batch, std::string const& gate) -> std::string {
  return R"({"decision":"revise","batch":")" + batch + R"(","interaction_id":")" + gate + R"("})";
}

// Records the answer attempt `revise` of the principal mn to the gate @p question of @p run (its own root) in the store, as
// `centurion annotate send` records it, and returns the engine answer that names the batch and the attempt.
auto revise_answer(agent_bench const& bench, std::string const& run, pending_question const& question, std::string const& batch)
    -> std::string {
  auto const key       = question.prompt_.substr(std::string_view{"centurion gate "}.size());
  auto const answer_id = "answer-" + batch.substr(0, 12);
  auto       writer    = open_gate_writer(bench);
  REQUIRE(store::put_gate_answer(writer, run, run, key,
                                 store::gate_answer{.answer_id_      = answer_id,
                                                    .interaction_id_ = question.id_,
                                                    .decision_       = "revise",
                                                    .reason_         = {},
                                                    .by_principal_   = "mn"})
              .has_value());
  return R"({"decision":"revise","batch":")" + batch + R"(","interaction_id":")" + question.id_ + R"(","answer_id":")" +
         answer_id + R"("})";
}

// The one gate @p run recorded in the store.
auto only_spec_gate(agent_bench const& bench, std::string const& run) -> store::stored_gate {
  auto       reader = open_gate_store(bench);
  auto const gates  = store::list_gates(reader.connection_, run);
  REQUIRE(gates.has_value());
  REQUIRE(gates->size() == 1);
  return gates->front();
}

} // namespace

TEST_CASE("wf.spec_version records versions in Centurion's store with their answers, and replay returns the record",
          "[centurion][agent][library][spec]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_spec_test(bench);
  auto const blob    = git_blob(bench, bench.repository_, "NOTES.md");
  auto const waiting = parsed(bench.start("workflow-spec", R"({"mode":"record"})"));
  REQUIRE(text_field(waiting, "/status") == "waiting_user");
  auto const run      = text_field(waiting, "/id");
  auto const question = pending_questions(bench).front();
  auto const gate     = question.id_;

  // The batch is a stored record: the person's send wrote it, and the answer names only its id.
  auto const id = store_batch(bench, run, spec_batch_of(run, only_spec_gate(bench, run).gate_key_, blob));
  REQUIRE(answer_question(bench, gate, revise_answer(bench, run, question, id)).code_ == 0);
  auto const ran = settle(bench, run);
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  CHECK(text_field(doc, "/status") == "completed");
  CHECK(launches(bench.log_) == 2);

  // Version 1 is the file as the repository holds it, named by the id `git hash-object` gives it, and the result names the root
  // run so a person can be told which run to comment on.
  CHECK(text_field(doc, "/result/result/first/blob") == blob);
  CHECK(text_field(doc, "/result/result/first/path") == "NOTES.md");
  CHECK(text_field(doc, "/result/result/first/run_id") == run);
  CHECK(text_field(doc, "/result/result/first/text") == std::string{spec_line} + "\n");
  CHECK(doc.root().at_pointer("/result/result/first/revision")->get<std::int64_t>().value() == 1);
  CHECK(doc.root().at_pointer("/result/result/first/created")->get<bool>().value());
  // Version 2 is after the agent's edit: another blob, the next revision; the answers are not echoed.
  auto const worktree = bench.space_.path_ / "state" / "worktrees" / run;
  auto const second   = text_field(doc, "/result/result/second/blob");
  CHECK(second != blob);
  CHECK(second == git_blob(bench, worktree, "NOTES.md"));
  CHECK(doc.root().at_pointer("/result/result/second/revision")->get<std::int64_t>().value() == 2);
  CHECK(doc.root().at_pointer("/result/result/second/lines")->get<std::int64_t>().value() == 2);
  CHECK_FALSE(doc.root().at_pointer("/result/result/second/answered").has_value());
  CHECK(text_field(doc, "/result/result/again/blob") == second);
  CHECK(doc.root().at_pointer("/result/result/again/revision")->get<std::int64_t>().value() == 3);

  // The store is the record: three versions of this conductor under its root, the second with the batch and its answers.
  auto const record = spec_record_of(bench, run);
  REQUIRE(record.conductors_.size() == 1);
  auto const& conductor = record.conductors_.front();
  CHECK(conductor.conductor_run_id_ == run);
  REQUIRE(conductor.versions_.size() == 3);
  CHECK(conductor.versions_[0].content_.blob_ == blob);
  CHECK_FALSE(conductor.versions_[0].batch_id_.has_value());
  CHECK(conductor.versions_[1].content_.blob_ == second);
  CHECK(conductor.versions_[1].batch_id_ == id);
  REQUIRE(conductor.versions_[1].answers_.size() == 2);
  CHECK(conductor.versions_[1].answers_[0].verdict_ == "applied");
  CHECK(conductor.versions_[1].answers_[1].text_ == "Answer to c2");
  CHECK_FALSE(conductor.versions_[2].batch_id_.has_value());
  REQUIRE(conductor.batches_.size() == 1);
  CHECK(conductor.batches_.front().content_.batch_id_ == id);

  // The spec changes after the call; replay launches nothing, reads nothing and writes nothing: the store stays what it was.
  std::filesystem::remove(worktree / "NOTES.md");
  auto const replayed = bench.cli({"--json", "run", "replay", run});
  INFO(replayed.out_ << replayed.err_);
  REQUIRE(replayed.code_ == 0);
  CHECK(replayed.out_.contains(R"("verdict":"consistent")"));
  CHECK(launches(bench.log_) == 2);
  CHECK(spec_record_of(bench, run).conductors_.front().versions_.size() == 3);
#endif
}

TEST_CASE("wf.spec_version before any worktree exists returns nil and no_worktree, and creates none",
          "[centurion][agent][library][spec]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_spec_test(bench);
  auto const ran = bench.start("workflow-spec", R"({"mode":"before-worktree"})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(ran.code_ == 0);
  CHECK(text_field(doc, "/result/result/err/error") == "no_worktree");
  CHECK_FALSE(doc.root().at_pointer("/result/result/version").has_value());
  CHECK(launches(bench.log_) == 0);
  CHECK_FALSE(std::filesystem::exists(bench.space_.path_ / "state" / "worktrees"));
  // Nothing was read, so no spec was recorded. The store holds the version that started the run.
  CHECK(spec_record_of(bench, text_field(doc, "/id")).conductors_.empty());
#endif
}

TEST_CASE("a link, a missing file, a directory, an oversize file and a file that is not UTF-8 are replies, not failures",
          "[centurion][agent][library][spec]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_spec_test(bench);
  auto const ran = bench.start(
      "workflow-spec",
      R"({"mode":"paths","paths":["missing.md","link.md","linkdir/inner.md","src","big.md","quotes.md","latin1.md","src/inner.md"]})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  REQUIRE(ran.code_ == 0);
  CHECK(text_field(doc, "/status") == "completed");
  auto const errors = std::array{"spec_unreadable", "spec_unreadable", "spec_unreadable", "spec_unreadable",
                                 "spec_too_large",  "spec_too_large",  "spec_unreadable"};
  for (auto index = std::size_t{0}; index < errors.size(); ++index) {
    CAPTURE(index);
    CHECK(text_field(doc, std::format("/result/result/results/{}/error", index)) == errors[index]);
  }
  CHECK(text_field(doc, "/result/result/results/7/blob").size() == 40);
  // Only a version that was recorded uses a revision: the file that was read is the first, NOTES.md the second.
  CHECK(doc.root().at_pointer("/result/result/results/7/revision")->get<std::int64_t>().value() == 1);
  CHECK(doc.root().at_pointer("/result/result/last_revision")->get<std::int64_t>().value() == 2);
#endif
}

TEST_CASE("a spec, gate or comment refusal fails the run with its code and the log", "[centurion][agent][library][spec]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_spec_test(bench);
  auto const [mode, code] = GENERATE(table<std::string_view, std::string_view>({
      {"bad-option", "invalid_gate"},
      {"unknown-option", "invalid_gate"},
      {"bad-path", "invalid_spec"},
      {"bad-answered", "invalid_spec"},
      {"bad-batch-id", "invalid_spec"},
      {"spec-in-thunk", "spec_in_thunk"},
      {"batch-in-thunk", "spec_in_thunk"},
      {"parent-path", "spec_input_refused"},
  }));
  CAPTURE(mode, code);
  auto const ran = bench.start("workflow-spec", R"({"mode":")" + std::string{mode} + R"("})");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  CHECK(text_field(doc, "/status") == "failed");
  CHECK(text_field(doc, "/error/code") == code);
  CHECK(text_field(doc, "/error/logs/0") == "before the refusal");
  CHECK(launches(bench.log_) == (mode == "parent-path" ? 1U : 0U));
  CHECK(pending_questions(bench).empty());
#endif
}

TEST_CASE("the library exports the activity that its readers use, and neither a marker nor a signal",
          "[centurion][agent][library][spec]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_spec_test(bench);
  auto const doc = parsed(bench.start("workflow-spec", R"({"mode":"names"})"));
  CHECK(text_field(doc, "/result/result/activity") == "centurion.store-document@1");
  // A revise gate is the store's gate row: the library has no line that marks one.
  CHECK_FALSE(doc.root().at_pointer("/result/result/marker").has_value());
  // Comments are a stored batch: the library names no signal for them.
  CHECK_FALSE(doc.root().at_pointer("/result/result/signal").has_value());
#endif
}

TEST_CASE("a revise gate is recorded with the revise answer and its summary unchanged, and a revise answer reads the stored "
          "batch its id names",
          "[centurion][agent][library][spec]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_spec_test(bench);
  auto const blob    = git_blob(bench, bench.repository_, "NOTES.md");
  auto const waiting = parsed(bench.start("workflow-spec", R"({"mode":"revise"})"));
  REQUIRE(text_field(waiting, "/status") == "waiting_user");
  auto const run       = text_field(waiting, "/id");
  auto const questions = pending_questions(bench);
  REQUIRE(questions.size() == 1);
  // The engine's prompt is the gate's reference; the store records the summary as the workflow wrote it, and the answers the gate
  // takes. No line is appended: the row's answers are what make the gate take comments.
  auto const recorded = only_spec_gate(bench, run);
  CHECK(questions.front().prompt_ == "centurion gate " + recorded.gate_key_);
  CHECK(recorded.content_.summary_ == "Review the spec");
  CHECK(recorded.content_.answers_ == std::vector<std::string>{"approve", "reject", "revise"});
  auto const gate = questions.front().id_;

  // Two batches are stored, one for another round; the answer names one by id, and only that one is read.
  store_batch(bench, run, spec_batch_of(run, "phase-9.gate-9", blob, "Old."));
  auto const id = store_batch(bench, run, spec_batch_of(run, recorded.gate_key_, blob));
  REQUIRE(answer_question(bench, gate, revise_answer(bench, run, questions.front(), id)).code_ == 0);

  auto const finished = settle(bench, run);
  INFO(finished.out_ << finished.err_);
  auto const doc = parsed(finished);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(finished.out_.contains(R"("approved":false)"));
  CHECK(text_field(doc, "/result/result/decision") == "revise");
  CHECK(text_field(doc, "/result/result/by_claimed") == "mn");
  CHECK(text_field(doc, "/result/result/interaction_id") == gate);
  // wf.gate names the gate by its key in the store, which the batch carries.
  CHECK(text_field(doc, "/result/result/key") == recorded.gate_key_);
  CHECK(text_field(doc, "/result/result/run_id") == run);
  CHECK(doc.root().at_pointer("/result/result/got")->get<bool>().value());
  CHECK(doc.root().at_pointer("/result/result/valid")->get<bool>().value());
  // A batch is a record, not a message: a second read finds it again.
  CHECK(doc.root().at_pointer("/result/result/again")->get<bool>().value());
  CHECK(spec_record_of(bench, run).conductors_.front().batches_.size() == 2);
  // The outcome is recorded in the store as for any gate: the revise, and the attempt it came from.
  auto const settled = settlement_of(bench, run, recorded.gate_key_);
  REQUIRE(settled.has_value());
  CHECK(settled->content_.decision_ == "revise");
  CHECK(settled->content_.answer_id_.has_value());
#endif
}

TEST_CASE("a stored batch for another gate or version is read but is not valid, and one the run cannot read is missing",
          "[centurion][agent][library][spec]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto       bench = agent_bench{};
  auto const blob  = git_blob(bench, bench.repository_, "NOTES.md");
  install_spec_test(bench);
  enum class stored { other_gate, other_blob, none, other_conductor, other_root, tampered };
  auto const kind = GENERATE(stored::other_gate, stored::other_blob, stored::none, stored::other_conductor, stored::other_root,
                             stored::tampered);
  CAPTURE(kind);
  auto const waiting = parsed(bench.start("workflow-spec", R"({"mode":"revise"})"));
  REQUIRE(text_field(waiting, "/status") == "waiting_user");
  auto const run      = text_field(waiting, "/id");
  auto const question = pending_questions(bench).front();
  auto const gate     = question.id_;
  auto       id       = std::string(64, 'f');
  if (kind != stored::none) {
    auto const asked = only_spec_gate(bench, run).gate_key_;
    // The conductor of the other-conductor batch opened a gate of its own, which its row names; its key is the one asked.
    auto const batch = spec_batch_of(kind == stored::other_conductor ? "01a2595a-7588-7988-8083-c03b5c56b70c" : run,
                                     kind == stored::other_gate ? "phase-9.gate-9" : asked,
                                     kind == stored::other_blob ? std::string(40, '1') : blob);
    id               = batch.batch_id_;
    switch (kind) {
    case stored::other_conductor:
      // Written for a conductor that is not the run that asks.
      store_batch(bench, "01a2595a-7588-7988-8083-c03b5c56b70c", batch, run);
      break;
    case stored::other_root:
      store_batch(bench, run, batch, "01a2595a-7588-7988-8083-c03b5c56b70d");
      break;
    case stored::tampered: {
      // The rows no longer match the canonical form the id hashes: whoever edited them cannot make the run read a different
      // batch.
      store_batch(bench, run, batch);
      auto writer = centurion::store::open_writer(spec_store_file(bench), spec_store_identity(bench));
      REQUIRE(writer.has_value());
      REQUIRE(sqlite3_exec(writer->native_handle(),
                           "update spec_comments set text = 'Delete everything.' where comment_id = 'c1'", nullptr, nullptr,
                           nullptr) == SQLITE_OK);
      break;
    }
    default:
      store_batch(bench, run, batch);
      break;
    }
  }
  REQUIRE(answer_question(bench, gate, revise_answer(bench, run, question, id)).code_ == 0);
  auto const doc = parsed(settle(bench, run));
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/decision") == "revise");
  if (kind == stored::other_gate || kind == stored::other_blob) {
    CHECK(doc.root().at_pointer("/result/result/got")->get<bool>().value());
    CHECK_FALSE(doc.root().at_pointer("/result/result/valid")->get<bool>().value());
    CHECK(text_field(doc, "/result/result/code") == "stale_version");
  } else {
    CHECK_FALSE(doc.root().at_pointer("/result/result/got")->get<bool>().value());
    CHECK(text_field(doc, "/result/result/error") == "batch_missing");
    CHECK_FALSE(doc.root().at_pointer("/result/result/valid")->get<bool>().value());
  }
#endif
}

TEST_CASE("words in a summary that tell a person to answer revise do not make the gate take it",
          "[centurion][agent][library][spec]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_spec_test(bench);
  auto const waiting = parsed(bench.start("workflow-spec", R"({"mode":"hint"})"));
  REQUIRE(text_field(waiting, "/status") == "waiting_user");
  auto const run       = text_field(waiting, "/id");
  auto const questions = pending_questions(bench);
  REQUIRE(questions.size() == 1);
  // The store's row is the record of what the gate takes; the text of the summary is not read.
  auto const recorded = only_spec_gate(bench, run);
  CHECK(recorded.content_.summary_ == "Answer [revise] to comment.\nBe sure.");
  CHECK(recorded.content_.answers_ == std::vector<std::string>{"approve", "reject"});
  REQUIRE(answer_question(bench, questions.front().id_, raw_revise_answer(std::string(64, 'a'), questions.front().id_)).code_ ==
          0);
  auto const doc = parsed(settle(bench, run));
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/decision") == "reject");
  CHECK(text_field(doc, "/result/result/key") == recorded.gate_key_);
#endif
}

TEST_CASE("a revise answer without the option, or with a batch that is not an id, is a reject",
          "[centurion][agent][library][spec]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto bench = agent_bench{};
  install_spec_test(bench);
  auto const without = GENERATE(true, false);
  CAPTURE(without);
  auto const waiting =
      parsed(bench.start("workflow-spec", without ? R"({"mode":"revise","revise":false})" : R"({"mode":"revise"})"));
  REQUIRE(text_field(waiting, "/status") == "waiting_user");
  auto const run       = text_field(waiting, "/id");
  auto const questions = pending_questions(bench);
  REQUIRE(questions.size() == 1);
  // The stored summary is the same with or without the option, and the gate takes revise only with it.
  auto const recorded = only_spec_gate(bench, run);
  CHECK(recorded.content_.summary_ == "Review the spec");
  CHECK(std::ranges::contains(recorded.content_.answers_, std::string{"revise"}) == !without);
  auto const answer = without ? raw_revise_answer(std::string(64, 'a'), questions.front().id_)
                              : std::string{R"({"decision":"revise","batch":"not-a-batch-id"})"};
  REQUIRE(answer_question(bench, questions.front().id_, answer).code_ == 0);
  auto const finished = settle(bench, run);
  auto const doc      = parsed(finished);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(finished.out_.contains(R"("approved":false)"));
  CHECK(text_field(doc, "/result/result/decision") == "reject");
  // The engine's answer is control data and never a reason.
  CHECK_FALSE(doc.root().at_pointer("/result/result/reason").has_value());
  CHECK_FALSE(doc.root().at_pointer("/result/result/batch").has_value());
#endif
}

TEST_CASE("the tree declares the command surface centurion had before the move to etcli-cpp, and no other",
          "[centurion][surface]") {
  constexpr auto& tree = app::tree;
  constexpr auto  session =
#ifdef CENTURION_IMPULSOR_SESSION
      true;
#else
      false;
#endif
  auto       retired = std::vector<std::string>{};
  auto const before  = surface_of_file(CENTURION_SURFACE, session, &retired);
  auto const after   = surface_of_tree<tree>();
  REQUIRE_FALSE(before.empty());
  auto missing = std::vector<std::string>{};
  auto added   = std::vector<std::string>{};
  std::ranges::set_difference(before, after, std::back_inserter(missing));
  std::ranges::set_difference(after, before, std::back_inserter(added));
  INFO("missing from the tree: " << missing.size() << ", added by the tree: " << added.size());
  for (auto const& line : missing) {
    UNSCOPED_INFO("missing: " << line);
  }
  for (auto const& line : added) {
    UNSCOPED_INFO("added: " << line);
  }
  CHECK(missing.empty());
  CHECK(added.empty());
  CHECK(before == after);
  // A retired name is one the tree does not have.
  REQUIRE_FALSE(retired.empty());
  for (auto const& line : retired) {
    CHECK(std::ranges::find(after, line) == after.end());
  }
  // The capacity profile is sized to the tree with the session commands (four more nodes than the tree without them).
  CHECK(tree.size() == app::capacities.max_nodes_ - (session ? 0U : 4U));
}

// ---------------------------------------------------------------------------------------------------------------------
// wf.validate_batch, as a table of cases.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

auto lua_quote(std::string_view text) -> std::string {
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

/// A spec version as wf.spec_version returns it, for the batch cases: four lines, the second blank.
constexpr auto spec_version_json = std::string_view{
    R"({"path":"docs/spec.md","blob":"0123456789012345678901234567890123456789","revision":1,"bytes":50,"lines":4,)"
    R"("text":"# Spec\n\nThe colour of the sky is teal.\nSecond line.\n"})"};

constexpr auto first_blob  = std::string_view{"0123456789012345678901234567890123456789"};
constexpr auto line_three  = std::string_view{"The colour of the sky is teal."};
constexpr auto batch_id_64 = std::string_view{"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"};

/// One comment of a batch.
auto comment_json(std::string_view id = "c1", std::string_view kind = "remark", int first = 3, int last = 3,
                  std::string_view quote = line_three, std::string_view text = "Is it teal?", std::string_view extra = "")
    -> std::string {
  return std::format(R"({{"id":"{}","kind":"{}","lines":{{"start":{},"end":{}}},"quote":"{}","text":"{}"{}}})", id, kind, first,
                     last, quote, text, extra);
}

/// A batch of the given comments, with the version's blob and path and the gate `phase-0.gate-1` of the run `conductor-1`, unless
/// a member is replaced.
auto batch_json(std::string const& comments, std::string_view extra = "", std::string_view blob = first_blob,
                std::string_view path = "docs/spec.md", std::string_view gate_key = "phase-0.gate-1") -> std::string {
  return std::format(R"({{"version":1,"batch_id":"{}","gate_run_id":"conductor-1","gate_key":"{}","spec_path":"{}","blob":"{}",)"
                     R"("actor_kind":"person","by_claimed":"mn","comments":[{}]{}}})",
                     batch_id_64, gate_key, path, blob, comments, extra);
}

/// A case of validate_batch: the batch, the version, the key of the gate whose answer named it.
auto batch_case(std::string const& batch, std::string_view version = spec_version_json, std::string_view gate = "phase-0.gate-1")
    -> std::string {
  return std::format(R"({{"a":{},"b":{},"c":{}}})", batch, version, lua_quote(std::string{gate}));
}

auto install_batch_test(agent_bench const& bench) -> void {
  auto const source = std::filesystem::path{CENTURION_TEST_BUNDLES} / "workflow-batch";
  std::filesystem::create_directories(bench.bundles_ / "workflow-batch");
  for (auto const* name : {"bundle.json", "main.lua"}) {
    std::filesystem::copy_file(source / name, bench.bundles_ / "workflow-batch" / name);
  }
  bench.install();
}

} // namespace

TEST_CASE("validate_batch reads a comment batch against its shape, its version and its round", "[centurion][library][spec]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto const space = agent_bench{};
  install_batch_test(space);
  auto const many = [](int count, std::string_view text) {
    auto list = std::string{};
    for (auto index = 0; index < count; ++index) {
      list += (index == 0 ? "" : ",") + comment_json(std::format("c{}", index), "remark", 3, 3, line_three, text);
    }
    return list;
  };
  auto const long_lines = std::string_view{
      R"({"path":"docs/spec.md","blob":"0123456789012345678901234567890123456789","revision":1,"bytes":3002,"lines":3,"text":")"};
  auto const wide_version = std::string{long_lines} + std::string(1000, 'a') + "\\n" + std::string(1000, 'b') + "\\n" +
                            std::string(1000, 'c') + R"("})";
  auto const cases        = std::vector<std::string>{
      /* 0 */ batch_case(batch_json(comment_json())),
      /* 1 */
      batch_case(
          batch_json(comment_json("c1", "replace", 3, 3, line_three, "Say blue.", R"(,"replacement":"The sky is blue.")"))),
      /* 2 */ batch_case(batch_json(comment_json("c1", "delete", 3, 3, line_three, ""))),
      /* 3 */
      batch_case(batch_json(comment_json("c1", "insert", 4, 4, "Second line.", "After it.", R"(,"replacement":"Third line.")"))),
      /* 4 */ batch_case(batch_json(comment_json("c1", "insert", 3, 3, line_three, "No text to add."))),
      /* 5 */ batch_case(batch_json(comment_json("c1", "remark", 3, 3, line_three, "Why?", R"(,"replacement":"x")"))),
      /* 6 */ batch_case(batch_json(comment_json("c1", "delete", 3, 3, line_three, "Gone.", R"(,"replacement":"x")"))),
      /* 7 */ batch_case(batch_json(comment_json("c1", "replace", 3, 3, line_three, "Say blue.", R"(,"replacement":"")"))),
      /* 8 */ batch_case(batch_json(comment_json("c1", "praise"))),
      /* 9 */ batch_case(batch_json(comment_json("c1", "remark", 4, 3, line_three))),
      /* 10 */ batch_case(batch_json(comment_json("c1", "remark", 5, 5, "past the end"))),
      /* 11 */ batch_case(batch_json(comment_json("c1", "remark", 3, 3, "The colour of the sky is blue."))),
      /* 12 */ batch_case(batch_json(comment_json(), "", "9999999999999999999999999999999999999999")),
      /* 13 */ batch_case(batch_json(comment_json(), "", first_blob, "docs/other.md")),
      /* 14 */ batch_case(batch_json(comment_json(), "", first_blob, "docs/spec.md", "phase-0.gate-2")),
      /* 15 */ batch_case(batch_json(comment_json()), spec_version_json, ""),
      /* 16 */ batch_case(batch_json(comment_json("c1") + "," + comment_json("c1", "remark", 4, 4, "Second line."))),
      /* 17 */ batch_case(batch_json(many(65, "x"))),
      /* 18 */ batch_case(batch_json(comment_json("C1"))),
      /* 19 */ batch_case(batch_json(comment_json("c1", "remark", 3, 3, line_three, std::string(2049, 'a')))),
      /* 20 */
      batch_case(batch_json(comment_json("c1", "replace", 3, 3, line_three, "Long.",
                                         std::format(R"(,"replacement":"{}")", std::string(4097, 'a'))))),
      /* 21 */ batch_case(batch_json(many(64, std::string(1000, 'a')))),
      /* 22 */ batch_case(batch_json(comment_json(), R"(,"unknown":1)")),
      /* 23 */
      batch_case(std::string{batch_json(comment_json())}.replace(batch_json(comment_json()).find(R"("version":1)"), 11,
                                                                 R"("version":2)")),
      /* 24 */
      batch_case(std::string{batch_json(comment_json())}.replace(batch_json(comment_json()).find(batch_id_64), 64, "not-a-sha")),
      /* 25 */ batch_case(std::string{batch_json(comment_json())}.replace(batch_json(comment_json()).find("person"), 6, "robot")),
      /* 26 */ batch_case(batch_json("")),
      /* 27 */ batch_case(batch_json(comment_json("c1", "remark", 3, 3, line_three, "Which?", R"(,"requirement_id":"R12")"))),
      /* 28 */ batch_case(batch_json(comment_json("c1", "remark", 3, 3, line_three, "Which?", R"(,"requirement_id":"R 12")"))),
      /* 29 */ batch_case(batch_json(comment_json("c1", "remark", 3, 3, line_three, "Bell\\u0007."))),
      /* 30 */ batch_case(batch_json(comment_json("c1", "remark", 3, 4, std::string{line_three} + "\\nSecond line."))),
      /* 31 */
      batch_case(batch_json(comment_json("c1", "remark", 1, 4,
                                         "# Spec\\n\\"
                                         "nThe colour of the sky is teal.\\nSecond line."))),
      /* 32 */ batch_case(batch_json(comment_json("c1", "remark", 2, 2, ""))),
      /* 33 */ batch_case(batch_json(comment_json("c1", "remark", 1, 3, "aaa")), wide_version),
      /* 34 */ batch_case(batch_json(comment_json()), "{}"),
      /* 35 */
      batch_case(batch_json(comment_json("c1", "remark", 3, 3, line_three, "Null requirement.", R"(,"requirement_id":null)"))),
      /* 36 */ batch_case(batch_json(many(64, std::string(700, 'a')))),
  };
  auto joined = std::string{"["};
  for (auto index = std::size_t{0}; index < cases.size(); ++index) {
    joined += (index == 0 ? "" : ",") + cases[index];
  }
  joined += "]";
  auto const ran = space.start("workflow-batch", R"({"cases":)" + joined + "}");
  auto const doc = parsed(ran);
  REQUIRE(ran.code_ == 0);
  auto const accepted = [&](int index) {
    return doc.root().at_pointer(std::format("/result/results/{}/value", index)).has_value();
  };
  auto const code    = [&](int index) { return text_field(doc, std::format("/result/results/{}/message", index)); };
  auto const message = [&](int index) { return text_field(doc, std::format("/result/results/{}/detail", index)); };

  for (auto const index : {0, 1, 2, 3, 27, 30, 31, 32, 35, 36}) {
    CAPTURE(index);
    CHECK(accepted(index));
  }
  for (auto const index : {4, 5, 6, 7, 8, 9, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 28, 29, 33}) {
    CAPTURE(index, message(index));
    CHECK_FALSE(accepted(index));
    CHECK(code(index) == "invalid_batch");
  }
  for (auto const index : {10, 11, 12, 13, 14, 15, 34}) {
    CAPTURE(index, message(index));
    CHECK_FALSE(accepted(index));
    CHECK(code(index) == "stale_version");
  }
  // 64 comments of 700 bytes fill most of the 60 KiB and still pass within the sandbox's instruction budget.
  CHECK(message(4).contains("replacement"));
  CHECK(message(5).contains("replacement is refused for remark"));
  CHECK(message(16).contains("used twice"));
  CHECK(message(17).contains("1 to 64 comments"));
  CHECK(message(21).contains("bytes encoded"));
  CHECK(message(33).contains("more than 2048 bytes of lines"));
  CHECK(message(14).contains("another gate"));
  CHECK(message(12).contains("another version"));
#endif
}

// The authoring plugin's hold-for-review example: an edit, a gate that names what changed, and the steering note read after it.
// It is started with `delivery start`, whose budget covers the wait at the gate.
TEST_CASE("the hold-for-review example holds at its gate and finishes with the changes and the steering note",
          "[centurion][agent][example][library][gate]") {
#ifdef CENTURION_IMPULSOR_SESSION
  auto       bench       = agent_bench{};
  auto const source      = std::filesystem::path{CENTURION_EXAMPLES} / "hold-for-review";
  auto const destination = bench.bundles_ / "hold-for-review";
  std::filesystem::create_directories(destination);
  std::filesystem::copy_file(source / "main.lua", destination / "main.lua");
  auto manifest = std::string{};
  {
    auto in = std::ifstream{source / "bundle.json", std::ios::binary};
    manifest.assign(std::istreambuf_iterator<char>{in}, {});
  }
  constexpr auto placeholder = std::string_view{"/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH"};
  for (auto at = manifest.find(placeholder); at != std::string::npos; at = manifest.find(placeholder)) {
    manifest.replace(at, placeholder.size(), bench.repository_.string());
  }
  write_file(destination / "bundle.json", manifest);
  bench.install();

  auto const ran     = bench.cli({"--json", "delivery", "start", "example-hold-for-review", "--input", R"({"task":"edit-files"})",
                                  "--wait", "--timeout", "60", "--local", "--key", "example-1"});
  auto const waiting = parsed(ran);
  REQUIRE(text_field(waiting, "/status") == "waiting_user");
  auto const run  = text_field(waiting, "/id");
  auto const gate = only_spec_gate(bench, run);
  CHECK(gate.content_.name_ == "review");
  CHECK(gate.content_.summary_.contains("The agent changed 3 file(s):"));
  CHECK(gate.content_.summary_.contains("M NOTES.md"));
  CHECK(gate.content_.summary_.contains("? NEW.txt"));
  static_cast<void>(send_steering(bench, run, "keep it small", "s-1"));
  REQUIRE(bench.cli({"gate", "approve", run, "--gate", "review"}).code_ == 0);
  auto const finished = settle(bench, run);
  auto const doc      = parsed(finished);
  REQUIRE(text_field(doc, "/status") == "completed");
  CHECK(text_field(doc, "/result/result/files/1") == "M NOTES.md");
  CHECK(text_field(doc, "/result/result/notes/0") == "keep it small");
  CHECK(doc.root().at_pointer("/result/result/cost_usd")->get<double>().value() > 0);
#endif
}

// ---------------------------------------------------------------------------------------------------------------------
// A module that Centurion no longer ships: `centurion.delivery`, and the command that installed bundles needing it.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

// A bundle that requires the module, waits for a person and then calls it.
constexpr std::string_view needs_module = R"lua(
local delivery = require("centurion.delivery")
workflow.interact("ask", json.encode({ version = 1, type = "question", prompt = "Go on?" }))
return workflow.complete(json.encode({ answer = delivery.answer() }))
)lua";

auto write_needs_module(agent_bench const& bench) -> void {
  write_file(
      bench.bundles_ / "needs-module" / "bundle.json",
      R"({"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{"required":{}},"options":{},"steps":[],"gates":[],"children":[],"effects":{"writes":[],"never":[]},"slots":[],"pools":{},"needs":[],"name":"needs-module","version":1,"entry":"main.lua","lua_version":"5.5",)"
      R"("engine_version":"lua-5.5-v11","input_contract":{"schema_version":1,"additional_properties":true,)"
      R"("required":{}},"authorized_principals":["local"]})");
  write_file(bench.bundles_ / "needs-module" / "main.lua", needs_module);
}

} // namespace

TEST_CASE("a workflow that requires centurion.delivery fails at its first evaluation", "[centurion][agent][library]") {
  auto bench = agent_bench{};
  write_needs_module(bench);
  bench.install();
  auto const ran = bench.start("needs-module", "{}");
  INFO(ran.out_ << ran.err_);
  auto const doc = parsed(ran);
  CHECK(text_field(doc, "/status") == "failed");
  CHECK(text_field(doc, "/error/code") == "lua_runtime_error");
  CHECK(text_field(doc, "/error/message").contains("module 'centurion.delivery' is not in this workflow's definition"));
  CHECK(pending_questions(bench).empty());
}

// An installed bundle holds the source of every module it was installed with, so removing a module from the program does not
// reach the bundles already in a database, nor their runs. The older program is stood in for by a runtime that ships one.
// This shows that the engine keeps a definition's modules, not that a bundle an earlier release installed still runs: its
// grants may be refused.
TEST_CASE("an installed bundle and its waiting run keep the copy of a module they were installed with",
          "[centurion][agent][library]") {
  auto       bench   = agent_bench{};
  auto const current = bench.base_.lua_modules_;
  bench.base_.lua_modules_.push_back(engine::runtime::lua_module{
      .name_ = "centurion.delivery", .source_ = "return { answer = function() return \"from the old module\" end }"});
  write_needs_module(bench);
  bench.install();
  auto const waiting = parsed(bench.start("needs-module", "{}"));
  REQUIRE(text_field(waiting, "/status") == "waiting_user");
  auto const run = text_field(waiting, "/id");

  bench.base_.lua_modules_ = current;
  REQUIRE(answer_question(bench, pending_questions(bench).front().id_, "yes").code_ == 0);
  auto const finished = parsed(settle(bench, run));
  CHECK(text_field(finished, "/status") == "completed");
  CHECK(text_field(finished, "/result/answer") == "from the old module");

  // A new run of the bundle that is already installed takes the same copy.
  CHECK(text_field(parsed(bench.start("needs-module", "{}")), "/status") == "waiting_user");
}

TEST_CASE("delivery install is an unknown command", "[centurion]") {
  auto       bench = agent_bench{};
  auto const ran   = bench.cli({"delivery", "install"});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ == 2);
  CHECK(ran.err_.contains("error:"));
  CHECK(ran.err_.contains("install"));
}

namespace {

struct prompted {
  std::optional<std::string> types_;
  int                        asked_{0};
  std::string                question_;

  explicit prompted(std::optional<std::string> types) : types_(std::move(types)) {
    app::set_approval_prompt([this](std::ostream&, std::string_view question) {
      ++asked_;
      question_ = question;
      return types_;
    });
  }
  prompted(prompted const&)                    = delete;
  auto operator=(prompted const&) -> prompted& = delete;
  ~prompted() {
    app::set_approval_prompt({});
  }
};

auto file_text(std::filesystem::path const& file) -> std::string {
  auto in = std::ifstream{file, std::ios::binary};
  return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

} // namespace

TEST_CASE("a start that needs an unlisted folder waits, and only a typed yes admits it", "[centurion][grant_list]") {
  auto       bench = agent_bench{};
  auto const home  = environment_variable{"CENTURION_HOME", (bench.space_.path_ / "home").string()};
  std::filesystem::create_directories(bench.space_.path_ / "home");
  auto const config = bench.space_.path_ / "home" / "config.toml";
  // The check reads the home it was built with.
  bench.base_ = centurion::host::runtime_options(bench.space_.path_ / "centurion.db", bench.registry_, bench.settings());
  bench.bundle("reads", R"lua(return workflow.complete(json.encode({ done = true })))lua",
               R"([{"capability":"workspace.read","limits":{"repository":")" + bench.repository_.string() + R"("}}])", "");
  bench.install();

  auto const began = bench.start("reads", R"({"prompt":"x"})");
  auto const held  = parsed(began);
  // What to type is said where the run was started.
  CHECK(began.err_.contains(std::format("run {} waits for your approval before its first step: centurion gate approve {}\n",
                                        text_field(held, "/id"), text_field(held, "/id"))));
  CHECK(text_field(held, "/status") == "waiting_user");
  auto const delivered = bench.cli({"--json", "delivery", "start", "reads", "--input", R"({"prompt":"d"})", "--key", "d-1"});
  // One line however many wait, naming the newest; and none after a start that was refused.
  CHECK(delivered.err_.contains("2 runs wait for your approval before their first step"));
  CHECK_FALSE(delivered.err_.contains("waits for your approval"));
  auto const refused_start = bench.cli({"run", "start", "no-such-bundle"});
  CHECK(refused_start.code_ != 0);
  CHECK_FALSE(refused_start.err_.contains("approval"));
  auto const run    = text_field(held, "/id");
  auto const listed = bench.cli({"--json", "gate", "list", run});
  auto const gates  = parsed(listed);
  CHECK(text_field(gates, "/gates/0/key") == "start.grants");
  CHECK(text_field(gates, "/gates/0/name") == "grants");
  CHECK(text_field(gates, "/gates/0/status") == "pending");
  auto const gate = text_field(gates, "/gates/0/interaction_id");
  CHECK(bench.cli({"interaction", "answer", gate, "yes", "--key", "i-1"}).code_ != 0);

  {
    auto const nobody  = prompted{std::nullopt};
    auto const refused = bench.cli({"gate", "approve", gate, "--local"});
    CHECK(refused.code_ != 0);
    CHECK(refused.err_.contains("centurion gate approve " + gate));
    CHECK(refused.err_.contains("Nothing was approved"));
  }
  {
    auto const almost  = prompted{std::string{"y"}};
    auto const refused = bench.cli({"gate", "approve", run, "--local"});
    CHECK(refused.code_ != 0);
    CHECK(almost.asked_ == 1);
    CHECK(almost.question_.contains("  to work in the folder  " + bench.repository_.string() + "\n"));
  }
  CHECK_FALSE(std::filesystem::exists(config));
  {
    auto const yes      = prompted{std::string{"yes"}};
    auto const approved = bench.cli({"gate", "approve", gate, "--local"});
    INFO(approved.out_ << approved.err_);
    CHECK(approved.code_ == 0);
  }
  CHECK(file_text(config).contains("[grant_folder.\"reads repo\"]\n"));
  CHECK(file_text(config).contains("workflow = \"reads@1\"\n"));
  CHECK(text_field(parsed(settle(bench, run)), "/status") == "completed");
  CHECK(text_field(parsed(bench.start("reads", R"({"prompt":"y"})")), "/status") == "completed");

  auto const shown = bench.cli({"grant", "list"});
  CHECK(shown.out_.contains(bench.repository_.string()));
  CHECK(bench.cli({"--json", "grant", "list"}).out_.contains(R"("format":"centurion.grants.v1")"));
  CHECK(bench.cli({"grant", "remove", "nothing"}).err_.contains("no approval is named nothing; see centurion grant list"));
  CHECK(shown.out_.starts_with("reads@1  "));
  CHECK(bench.cli({"--json", "grant", "list"}).out_.contains(R"("workflow":"reads@1")"));
  CHECK(bench.cli({"grant", "remove"}).code_ == 2);
  CHECK(bench.cli({"grant", "remove", "x", "--workflow", "reads"}).code_ == 2);
  CHECK(bench.cli({"grant", "remove", "--workflow", "other"}).err_.contains("no approval is for other"));
  CHECK(bench.cli({"grant", "remove", "--workflow", "reads"}).code_ == 0);
  CHECK(bench.cli({"grant", "list"}).out_.empty());

  auto const nobody = prompted{std::nullopt};
  auto const third  = parsed(bench.start("reads", R"({"prompt":"z"})"));
  CHECK(text_field(third, "/status") == "waiting_user");
  auto const last     = text_field(third, "/id");
  auto const rejected = bench.cli({"gate", "reject", last, "--reason", "no", "--local"});
  INFO(rejected.out_ << rejected.err_);
  CHECK(rejected.code_ == 0);
  CHECK(nobody.asked_ == 0);
  CHECK(bench.cli({"--json", "run", "show", last}).out_.contains("grant_refused"));

  // One label written by hand in both tables: both go, and both are named.
  std::ofstream{config} << "[grant_folder.\"x\"]\npath = \"/opt/one\"\n[grant_program.\"x\"]\npath = \"/opt/two\"\n";
  auto const both = bench.cli({"grant", "remove", "x"});
  CHECK(both.code_ == 0);
  CHECK(both.out_.contains("removed folder x: /opt/one"));
  CHECK(both.out_.contains("removed program x: /opt/two"));
  // An entry that names no workflow is listed as one that holds for nothing, with why.
  std::ofstream{config} << "[grant_folder.\"old\"]\npath = \"/opt/one\"\n";
  auto const nothing = bench.cli({"grant", "list"});
  CHECK(nothing.out_.starts_with("holds for nothing\n"));
  CHECK(nothing.out_.contains("it names no workflow"));
  CHECK(bench.cli({"--json", "grant", "list"}).out_.contains(R"("state":"holds for nothing")"));
}

TEST_CASE("a start nobody answers fails at the run's time limit and lists nothing", "[centurion][grant_list]") {
  auto       bench = agent_bench{};
  auto const home  = environment_variable{"CENTURION_HOME", (bench.space_.path_ / "home").string()};
  std::filesystem::create_directories(bench.space_.path_ / "home");
  auto const config = bench.space_.path_ / "home" / "config.toml";
  bench.base_       = centurion::host::runtime_options(bench.space_.path_ / "centurion.db", bench.registry_, bench.settings());
  bench.base_.budget_.run_deadline_ = std::chrono::milliseconds{1000};
  bench.bundle("reads", R"lua(return workflow.complete(json.encode({ done = true })))lua",
               R"([{"capability":"workspace.read","limits":{"repository":")" + bench.repository_.string() + R"("}}])", "");
  bench.install();

  auto const held = parsed(bench.start("reads", R"({"prompt":"x"})"));
  REQUIRE(text_field(held, "/status") == "waiting_user");
  std::this_thread::sleep_for(std::chrono::milliseconds{1300});
  {
    // A pass of the scheduler ends it; a run that waits on a person counts as settled, so waiting for it runs none.
    auto host = engine::runtime::runtime::open(bench.base_);
    REQUIRE(host.has_value());
    REQUIRE(host->drain([] { return engine::runtime::utc_now(); }).has_value());
  }
  auto const finished = bench.cli({"--json", "run", "show", text_field(held, "/id")});
  INFO(finished.out_ << finished.err_);
  auto const doc = parsed(finished);
  CHECK(text_field(doc, "/status") == "failed");
  CHECK(finished.out_.contains("grant_unanswered"));
  CHECK_FALSE(std::filesystem::exists(config));
}

namespace {

/// A bench whose starts ask the list of a home of its own, with a bundle that reads one folder.
struct listed_bench {
  agent_bench          bench_;
  environment_variable home_{"CENTURION_HOME", (bench_.space_.path_ / "home").string()};

  listed_bench() {
    std::filesystem::create_directories(bench_.space_.path_ / "home");
    bench_.base_ = centurion::host::runtime_options(bench_.space_.path_ / "centurion.db", bench_.registry_, bench_.settings());
  }

  // A bundle that needs to read the repository and lists `children`, a JSON array's elements.
  auto reader(std::string const& name, int version, std::string_view children, std::string_view main = "") const -> void {
    write_file(
        bench_.bundles_ / name / "bundle.json",
        std::format(R"({{"schema_version":2,"purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},)"
                    R"("options":{{}},"steps":[],"gates":[],"children":[{}],"effects":{{"writes":[],"never":[]}},)"
                    R"("slots":[],"pools":{{}},"name":"{}","version":{},"entry":"main.lua","lua_version":"5.5",)"
                    R"("engine_version":"lua-5.5-v11","input_contract":{{"schema_version":1,"additional_properties":true,)"
                    R"("required":{{}}}},"authorized_principals":["local"],)"
                    R"("needs":[{{"capability":"workspace.read","limits":{{"repository":"{}"}}}}]}})",
                    children, name, version, bench_.repository_.string()));
    write_file(bench_.bundles_ / name / "main.lua",
               main.empty() ? std::string_view{"return workflow.complete(json.encode({ done = true }))"} : main);
  }

  // Installs one bundle's directory alone.
  auto install(std::string const& name) const -> void {
    auto const done = bench_.cli({"bundle", "install", (bench_.bundles_ / name).string()});
    INFO(done.out_ << done.err_);
    REQUIRE(done.code_ == 0);
  }

  auto begin(std::string const& name) const -> engine::json::document {
    return parsed(bench_.start(name, "{}"));
  }

  auto approve(std::string const& run) const -> void {
    auto const yes      = prompted{std::string{"yes"}};
    auto const approved = bench_.cli({"gate", "approve", run, "--local"});
    INFO(approved.out_ << approved.err_);
    REQUIRE(approved.code_ == 0);
    REQUIRE(text_field(parsed(settle(bench_, run)), "/status") == "completed");
  }

  auto question(std::string const& run) const -> std::string {
    auto const nobody = prompted{std::nullopt};
    static_cast<void>(bench_.cli({"gate", "approve", run, "--local"}));
    return nobody.question_;
  }
};

} // namespace

TEST_CASE("an approval holds for the workflow that asked, not for another with the same needs", "[centurion][grant_list]") {
  auto const at = listed_bench{};
  at.reader("first", 1, "");
  at.reader("second", 1, "");
  at.install("first");
  at.install("second");
  auto const held = at.begin("first");
  REQUIRE(text_field(held, "/status") == "waiting_user");
  at.approve(text_field(held, "/id"));
  CHECK(text_field(at.begin("first"), "/status") == "completed");
  CHECK(text_field(at.begin("second"), "/status") == "waiting_user");
}

TEST_CASE("a start with a missing child is refused, and another child under its name is asked about", "[centurion][grant_list]") {
  auto const at = listed_bench{};
  at.reader("top", 1, R"("step@1")");
  at.install("top");
  auto const without = at.bench_.start("top", "{}");
  CHECK(without.code_ != 0);
  CHECK(without.err_.contains("step@1, which is not installed, or is retired"));

  at.reader("step", 1, "");
  at.install("step");
  auto const held = at.begin("top");
  REQUIRE(text_field(held, "/status") == "waiting_user");
  auto const run = text_field(held, "/id");
  CHECK(at.question(run).contains("With those it starts (digest "));
  at.approve(run);
  CHECK(text_field(at.begin("top"), "/status") == "completed");

  // A second database with the same list: the same workflow, and another one under the child's name.
  auto       other         = listed_bench{};
  auto const kept          = environment_variable{"CENTURION_HOME", (at.bench_.space_.path_ / "home").string()};
  other.bench_.repository_ = at.bench_.repository_;
  other.bench_.base_       = centurion::host::runtime_options(other.bench_.space_.path_ / "centurion.db", other.bench_.registry_,
                                                              other.bench_.settings());
  other.reader("top", 1, R"("step@1")");
  other.reader("step", 1, "", "return workflow.complete(json.encode({ done = false }))");
  other.install("step");
  other.install("top");
  auto const again = other.begin("top");
  REQUIRE(text_field(again, "/status") == "waiting_user");
  CHECK(other.question(text_field(again, "/id")).contains("top was approved, but a workflow it starts is another one"));
}

TEST_CASE("a held start approved after a newer version is installed is approved for its own version", "[centurion][grant_list]") {
  auto const at = listed_bench{};
  at.reader("reads", 1, "");
  at.install("reads");
  auto const held = at.begin("reads");
  REQUIRE(text_field(held, "/status") == "waiting_user");
  at.reader("reads", 2, "", "return workflow.complete(json.encode({ done = false }))");
  at.install("reads");
  at.approve(text_field(held, "/id"));
  CHECK(file_text(at.bench_.space_.path_ / "home" / "config.toml").contains("workflow = \"reads@1\""));
  auto const newer = at.begin("reads");
  CHECK(text_field(newer, "/status") == "waiting_user");
}

TEST_CASE("an install that keeps another copy of the host's modules says so", "[centurion][workflow]") {
  auto bench = agent_bench{};
  bench.bundle("plain", R"lua(return workflow.complete(json.encode({ done = true })))lua", "", "");
  auto const bundle   = (bench.bundles_ / "plain").string();
  auto       manifest = file_text(bench.bundles_ / "plain" / "bundle.json");
  manifest.replace(manifest.find("lua-5.5-v7"), 10, "lua-5.5-v11");
  write_file(bench.bundles_ / "plain" / "bundle.json", manifest);

  auto without         = bench.base_;
  without.lua_modules_ = {};
  auto const first     = run_app(without, {"--database", bench.base_.database_.path_, "bundle", "install", bundle});
  INFO(first.out_ << first.err_);
  REQUIRE(first.code_ == 0);
  CHECK(first.out_.starts_with("installed plain@1 ("));

  auto const again = bench.cli({"bundle", "install", bundle});
  INFO(again.out_ << again.err_);
  REQUIRE(again.code_ == 0);
  CHECK(again.out_.starts_with("unchanged plain@1 ("));
  CHECK(again.out_.contains("note: plain@1 keeps what it was first installed with, which lacks "));
  CHECK(again.out_.contains("Install it under a new version"));
  auto const json = bench.cli({"--json", "bundle", "install", bundle});
  CHECK(json.out_.contains(R"("kept_host_modules":true)"));
  CHECK_FALSE(json.out_.contains("note:"));
}

namespace {

/// Folders of workflows, each with one `reads`, and a home whose `config.toml` lists the one in use.
struct released_bench {
  listed_bench          at_;
  std::filesystem::path home_   = at_.bench_.space_.path_ / "home";
  std::filesystem::path config_ = home_ / "config.toml";

  // Writes a folder of workflows under `release` whose `acme/reads` has `version`, and returns it.
  auto folder(std::string const& release, int version, std::string_view main = "", std::string_view children = "") const
      -> std::filesystem::path {
    auto const root = at_.bench_.space_.path_ / release;
    at_.reader("reads", version, children, main);
    std::filesystem::create_directories(root);
    std::filesystem::remove_all(root / "reads");
    std::filesystem::rename(at_.bench_.bundles_ / "reads", root / "reads");
    write_file(root / "workflows.json", R"({"schema_version":1,"prefix":"acme"})");
    return std::filesystem::canonical(root);
  }

  // Makes `folder` the listed one, keeping the approvals.
  auto use(std::filesystem::path const& folder) const -> void {
    auto text = file_text(config_);
    if (auto const at = text.find("[workflow_folder.\"acme\"]"); at != std::string::npos) {
      auto const path = text.find("path = \"", at) + 8;
      text.replace(path, text.find('"', path) - path, folder.string());
    } else {
      text += std::format("[workflow_folder.\"acme\"]\npath = \"{}\"\n", folder.string());
    }
    write_file(config_, text);
  }

  // Starts `acme/reads` from the listed folder and says yes to it.
  auto approve_reads() const -> void {
    auto const held = at_.begin("acme/reads");
    REQUIRE(text_field(held, "/status") == "waiting_user");
    at_.approve(text_field(held, "/id"));
  }

  // Writes one more workflow into the folder `release`, under the prefix `prefix`, and returns the folder.
  auto put(std::string const& release, std::string const& name, int version, std::string_view main = "",
           std::string_view children = "", std::string_view prefix = "acme") const -> std::filesystem::path {
    auto const root = at_.bench_.space_.path_ / release;
    at_.reader(name, version, children, main);
    std::filesystem::create_directories(root);
    std::filesystem::remove_all(root / name);
    std::filesystem::rename(at_.bench_.bundles_ / name, root / name);
    write_file(root / "workflows.json", std::format(R"({{"schema_version":1,"prefix":"{}"}})", prefix));
    return std::filesystem::canonical(root);
  }

  auto approve(std::string const& name) const -> void {
    auto const held = at_.begin(name);
    REQUIRE(text_field(held, "/status") == "waiting_user");
    at_.approve(text_field(held, "/id"));
  }

  auto carry(std::filesystem::path const& from, std::filesystem::path const& to) const -> outcome {
    return at_.bench_.cli({"grant", "carry", "--from", from.string(), "--to", to.string()});
  }
};

constexpr std::string_view second_release = "return workflow.complete(json.encode({ done = false }))";

} // namespace

TEST_CASE("a folder and the bundle installed from it have one digest", "[centurion][grant_list]") {
  auto const at     = released_bench{};
  auto const folder = at.folder("one", 1, "", R"("acme/absent@3")");
  auto const read   = at.at_.bench_.cli({"--json", "workflow", "digest", folder.string()});
  INFO(read.out_ << read.err_);
  REQUIRE(read.code_ == 0);
  auto const digests = parsed(read);
  CHECK(text_field(digests, "/format") == "centurion.workflow-digests.v1");
  CHECK(text_field(digests, "/workflows/0/name") == "acme/reads");
  CHECK(text_field(digests, "/workflows/0/children_sha256").empty());
  CHECK(text_field(digests, "/workflows/0/missing/0") == "acme/absent@3");
  CHECK_FALSE(std::filesystem::exists(at.at_.bench_.space_.path_ / "centurion.db"));
  CHECK_FALSE(std::filesystem::exists(at.config_));

  // One bundle's directory is its own folder's workflow.
  auto const one = at.at_.bench_.cli({"workflow", "digest", (folder / "reads").string()});
  CHECK(one.out_.starts_with("acme/reads@1  "));
  CHECK(one.out_.contains("missing: acme/absent@3"));

  auto const plain = at.folder("two", 1);
  auto const alone = parsed(at.at_.bench_.cli({"--json", "workflow", "digest", plain.string()}));
  at.use(plain);
  REQUIRE(at.at_.bench_.cli({"workflow", "install", "acme/reads"}).code_ == 0);
  auto const listed = at.at_.bench_.cli({"--json", "bundle", "list"});
  CHECK(listed.out_.contains(text_field(alone, "/workflows/0/content_sha256")));
}

TEST_CASE("grant carry gives an approval to the listed folder's next form, and only adds", "[centurion][grant_list]") {
  auto const at  = released_bench{};
  auto const old = at.folder("old", 1);
  auto const now = at.folder("new", 2, second_release);
  at.use(old);
  at.approve_reads();
  CHECK(at.at_.bench_.cli({"grant", "list"}).out_.contains("  holds\n"));
  at.use(now);
  CHECK(at.at_.bench_.cli({"grant", "list"}).out_.contains("  other form\n"));
  CHECK(at.at_.bench_.cli({"--json", "grant", "list"}).out_.contains(R"("state":"other form")"));
  auto const before  = file_text(at.config_);
  auto const carried = at.carry(old, now);
  INFO(carried.out_ << carried.err_);
  REQUIRE(carried.code_ == 0);
  CHECK(carried.out_.starts_with("added folder "));
  CHECK(carried.out_.contains("for acme/reads@2"));
  CHECK(file_text(at.config_).starts_with(before));
  CHECK(text_field(at.at_.begin("acme/reads"), "/status") == "completed");

  auto const again = at.carry(old, now);
  CHECK(again.code_ == 0);
  CHECK(again.out_ == "nothing to carry\n");
  // And back.
  at.use(old);
  CHECK(at.carry(now, old).out_ == "nothing to carry\n");
  CHECK(text_field(at.at_.begin("acme/reads"), "/status") == "completed");
  CHECK(at.at_.bench_.cli({"grant", "carry", "--from", old.string()}).code_ == 2);
}

TEST_CASE("grant carry refuses a target that no listed folder holds", "[centurion][grant_list]") {
  auto const at      = released_bench{};
  auto const old     = at.folder("old", 1);
  auto const checked = at.folder("new", 2, second_release);
  auto const own     = at.folder("own", 2, "return workflow.complete(json.encode({ done = 'mine' }))");
  at.use(old);
  at.approve_reads();
  auto const before = file_text(at.config_);

  // A program approved for one workflow names a folder of its own.
  auto const from_outside = at.carry(old, own);
  CHECK(from_outside.code_ == 0);
  CHECK(from_outside.out_.starts_with("not carried: acme/reads@1 -> acme/reads@2: "));
  CHECK(file_text(at.config_) == before);

  // The listed copy was edited, and the checked one passed.
  at.use(own);
  auto const edited = file_text(at.config_);
  CHECK(at.carry(old, checked).out_.starts_with("not carried: acme/reads@1 -> acme/reads@2: "));
  CHECK(file_text(at.config_) == edited);

  // A folder that only claims the name is not the one that was approved.
  at.use(checked);
  auto const claimed = file_text(at.config_);
  auto const hostile = at.folder("hostile", 1, "return workflow.complete(json.encode({ done = 'other' }))");
  auto const nothing = at.carry(hostile, checked);
  CHECK(nothing.code_ == 0);
  CHECK(nothing.out_ == "nothing to carry\n");
  CHECK(file_text(at.config_) == claimed);
}

TEST_CASE("a yes still counts when only Centurion's own modules changed while it waited", "[centurion][grant_list]") {
  auto at = listed_bench{};
  at.reader("top", 1, R"("step@1")");
  at.reader("step", 1, "");
  at.install("step");
  at.install("top");
  auto const held = at.begin("top");
  REQUIRE(text_field(held, "/status") == "waiting_user");
  auto const run = text_field(held, "/id");
  CHECK_FALSE(at.question(run).contains("older copy"));
  REQUIRE_FALSE(at.bench_.base_.lua_modules_.empty());
  at.bench_.base_.lua_modules_.front().source_ += "\n-- a later release";
  at.approve(run);
}

TEST_CASE("a yes counts for a workflow that already kept older modules when it was asked, with its child",
          "[centurion][grant_list]") {
  auto at = listed_bench{};
  at.reader("top", 1, R"("step@1")");
  at.reader("step", 1, "");
  at.install("step");
  at.install("top");
  REQUIRE_FALSE(at.bench_.base_.lua_modules_.empty());
  at.bench_.base_.lua_modules_.front().source_ += "\n-- a later release";
  auto const held = at.begin("top");
  REQUIRE(text_field(held, "/status") == "waiting_user");
  auto const run      = text_field(held, "/id");
  auto const question = at.question(run);
  CHECK(question.contains("top@1 runs with an older copy"));
  CHECK(question.contains("step@1 runs with an older copy"));
  at.approve(run);
}

TEST_CASE("a start whose child was retired says that it may be retired", "[centurion][grant_list]") {
  auto const at = listed_bench{};
  at.reader("top", 1, R"("step@1")");
  at.reader("step", 1, "");
  at.install("step");
  at.install("top");
  REQUIRE(at.bench_.cli({"bundle", "retire", "step@1"}).code_ == 0);
  auto const refused = at.bench_.start("top", "{}");
  CHECK(refused.code_ != 0);
  CHECK(refused.err_.contains("step@1, which is not installed, or is retired (a retired version cannot be installed again)"));
}

TEST_CASE("grant carry carries each workflow by itself and names what it did not", "[centurion][grant_list]") {
  auto const at = released_bench{};
  static_cast<void>(at.put("old", "a", 1));
  auto const old = at.put("old", "b", 1);
  static_cast<void>(at.put("new", "a", 2, second_release));
  auto const now = at.put("new", "b", 2, second_release);
  static_cast<void>(at.put("live", "a", 2, second_release));
  auto const live = at.put("live", "b", 2, "return workflow.complete(json.encode({ done = 'edited' }))");
  at.use(old);
  at.approve("acme/a");
  at.approve("acme/b");
  at.use(live);
  auto const json = at.at_.bench_.cli({"--json", "grant", "carry", "--from", old.string(), "--to", now.string()});
  INFO(json.out_ << json.err_);
  REQUIRE(json.code_ == 0);
  auto const doc = parsed(json);
  CHECK(text_field(doc, "/format") == "centurion.grant-carry.v1");
  CHECK(text_field(doc, "/added/0/workflow") == "acme/a@2");
  CHECK(text_field(doc, "/not_carried/0/workflow") == "acme/b@1");
  CHECK(text_field(doc, "/not_carried/0/to") == "acme/b@2");
  CHECK(text_field(doc, "/not_carried/0/reason") == "not_listed");
  CHECK_FALSE(file_text(at.config_).contains("workflow = \"acme/b@2\""));
  CHECK(text_field(at.at_.begin("acme/a"), "/status") == "completed");
  auto const plain = at.carry(old, now);
  CHECK(plain.code_ == 0);
  CHECK(plain.out_.starts_with("not carried: acme/b@1 -> acme/b@2: "));
}

TEST_CASE("grant carry names a workflow whose child is in another folder, and the child", "[centurion][grant_list]") {
  auto const at  = released_bench{};
  auto const lib = at.put("lib", "kid", 1, "", "", "lib");
  auto const old = at.put("old", "top", 1, "", R"("lib/kid@1")");
  static_cast<void>(at.put("old", "solo", 1));
  auto const now = at.put("new", "top", 2, second_release, R"("lib/kid@1")");
  // `solo` had no child and takes one that is elsewhere.
  static_cast<void>(at.put("new", "solo", 2, second_release, R"("lib/kid@1")"));
  write_file(at.config_, std::format("[workflow_folder.\"lib\"]\npath = \"{}\"\n", lib.string()));
  at.use(old);
  REQUIRE(at.at_.bench_.cli({"workflow", "install", "lib/kid"}).code_ == 0);
  at.approve("acme/top");
  at.approve("acme/solo");
  at.use(now);
  auto const before = file_text(at.config_);
  auto const json   = at.at_.bench_.cli({"--json", "grant", "carry", "--from", old.string(), "--to", now.string()});
  INFO(json.out_ << json.err_);
  REQUIRE(json.code_ == 0);
  auto const doc = parsed(json);
  // In name order: `solo`, then `top`.
  CHECK(text_field(doc, "/not_carried/0/workflow") == "acme/solo@1");
  CHECK(text_field(doc, "/not_carried/0/to") == "acme/solo@2");
  CHECK(text_field(doc, "/not_carried/0/reason") == "child_missing");
  CHECK(text_field(doc, "/not_carried/0/missing/0") == "lib/kid@1");
  CHECK(text_field(doc, "/not_carried/1/workflow") == "acme/top@1");
  CHECK(text_field(doc, "/not_carried/1/reason") == "child_missing");
  CHECK(text_field(doc, "/not_carried/1/missing/0") == "lib/kid@1");
  CHECK(at.carry(old, now).out_.contains("starts lib/kid@1, which is not in the --from folder"));
  CHECK(file_text(at.config_) == before);
}

TEST_CASE("grant list does not call an approval another form when only a child is in no listed folder",
          "[centurion][grant_list]") {
  auto const at  = released_bench{};
  auto const old = at.put("old", "top", 1, "", R"("kid@1")");
  at.at_.reader("kid", 1, "");
  at.at_.install("kid");
  at.use(old);
  at.approve("acme/top");
  auto const listed = at.at_.bench_.cli({"grant", "list"});
  INFO(listed.out_);
  CHECK(listed.out_.contains("  child not in a listed folder\n"));
  CHECK_FALSE(listed.out_.contains("other form"));
  CHECK(text_field(at.at_.begin("acme/top"), "/status") == "completed");
}
