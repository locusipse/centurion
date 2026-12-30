// Centurion's composition runs a Lua workflow through an activity registered on its registry: the registry
// `make_extensions` builds accepts an activity, the runtime opened with `runtime_options` serves it, and a bundle
// that calls it completes with its result.
#include <catch2/catch_test_macros.hpp>

import centurion.host.workflow_folders;
import centurion.host.grant_list;
import centurion.capabilities.workspace_read;
import centurion.capabilities.workspace_changes;
import centurion.capabilities.turn_contract;
import centurion.capabilities.store_read_capability;
import centurion.capabilities.store_capability;
import centurion.capabilities.spec_annotations;
import centurion.capabilities.git_publish;
import centurion.capabilities.agent_contract;
import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.host;
import centurion.capabilities.agent_run;

namespace {

namespace engine = centurion::engine;

constexpr std::string_view echo_activity = "test.echo@1";
constexpr std::string_view echo_schema   = R"({"type":"object","required":["text"],"properties":{"text":{"type":"string"}}})";

// A stand-in for a Centurion activity: returns its input's `text`.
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

// Registers and authorizes `test.echo@1` on @p registry.
auto add_echo(engine::extension::registry& registry, engine::async::executor& on) -> void {
  auto const descriptor = engine::extension::activity_descriptor{.namespace_            = "test",
                                                                 .name_                 = "echo",
                                                                 .contract_version_     = 1,
                                                                 .input_schema_digest_  = engine::crypto::sha256_hex(echo_schema),
                                                                 .result_schema_digest_ = engine::crypto::sha256_hex(echo_schema),
                                                                 .result_nullable_      = false,
                                                                 .effect_               = engine::store::activity_effect::pure,
                                                                 .required_capabilities_   = {},
                                                                 .max_concurrent_attempts_ = 1};
  REQUIRE(registry.register_extension(descriptor, [] { return std::make_unique<echo_handler>(); }, on).has_value());
  REQUIRE(registry.authorize(descriptor.qualified_name(), {}).has_value());
  REQUIRE(descriptor.qualified_name() == echo_activity);
}

auto call_into(engine::capability::capability& capability, engine::capability::capability_context context,
               engine::json::value input, std::optional<engine::capability::call_outcome>& outcome) -> engine::async::task<void> {
  outcome.emplace(co_await capability.call(std::move(context), input, input));
}

// The failure code of a call of @p capability made by a bundle's own step, with an empty input.
auto called_from_step(engine::capability::capability& capability) -> std::string {
  auto const empty = engine::json::document::parse("{}");
  REQUIRE(empty.has_value());
  auto context           = engine::capability::capability_context{};
  context.activity_type_ = "bundle_step@1";
  auto outcome           = std::optional<engine::capability::call_outcome>{};
  auto executor          = engine::async::thread_executor{};
  auto scope             = engine::async::task_scope{executor};
  REQUIRE(scope.spawn(call_into(capability, std::move(context), empty->root(), outcome)));
  CHECK(scope.join().failures_.empty());
  REQUIRE(outcome.has_value());
  return outcome->has_value() ? std::string{} : outcome->error().code_;
}

} // namespace

TEST_CASE("a Lua workflow calls an activity on Centurion's registry and completes with its result", "[host]") {
  auto executor   = engine::async::thread_executor{};
  auto extensions = centurion::host::make_extensions(executor);
  REQUIRE(extensions.has_value());
  add_echo(**extensions, executor);

  auto host = engine::runtime::runtime::open(centurion::host::runtime_options(":memory:", *extensions));
  REQUIRE(host.has_value());
  REQUIRE(host->recover().has_value());
  REQUIRE(
      engine::runtime::install_bundles(
          host->bundles(), CENTURION_HOST_TEST_BUNDLES, [&host] { return host->new_identifier(); }, engine::runtime::utc_now())
          .has_value());

  auto run = engine::runtime::start_bundle_run(*host, engine::runtime::bundle_start{.name_        = "echo",
                                                                                    .input_json_  = R"({"text":"hello"})",
                                                                                    .principal_   = "local",
                                                                                    .request_key_ = host->new_identifier()});
  REQUIRE(run.has_value());
  auto const waited = host->run_until_settled(run->id_, std::chrono::seconds{30});
  REQUIRE(waited.has_value());
  REQUIRE(waited->outcome_ == engine::scheduler::wait_outcome::settled);
  REQUIRE(waited->run_.has_value());
  CHECK(waited->run_->status_ == engine::store::run_status::completed);
  CHECK(waited->run_->result_json_ == R"({"echoed":"hello"})");
}

TEST_CASE("the runtime options carry the database, the registry and Centurion's worker identity", "[host]") {
  auto executor   = engine::async::thread_executor{};
  auto extensions = centurion::host::make_extensions(executor);
  REQUIRE(extensions.has_value());
  auto const options = centurion::host::runtime_options("centurion.db", *extensions);
  CHECK(options.database_.path_ == "centurion.db");
  CHECK(options.extensions_ == *extensions);
  CHECK(options.worker_id_ == centurion::host::worker_id);
}

TEST_CASE("the regular Centurion runtime denies the reserved session grant", "[host]") {
  auto const options  = centurion::host::runtime_options(":memory:", nullptr);
  auto const reserved = std::array{engine::store::capability_grant{.capability_ = "session.run", .limits_json_ = "{}"}};
  auto const ordinary = std::array{engine::store::capability_grant{.capability_ = "test.echo", .limits_json_ = "{}"}};
  REQUIRE(options.grant_policy_);
  CHECK_FALSE(options.grant_policy_("local", reserved).has_value());
  CHECK(options.grant_policy_("local", ordinary).has_value());
}

TEST_CASE("the worktree resolver names the directory agent.run makes for a root run, and only for a UUID", "[host][agent]") {
  auto settings            = centurion::capabilities::agent_run::options{};
  settings.worktrees_root_ = "/var/centurion-test/worktrees";
  auto const resolve       = centurion::host::worktree_resolver(settings);
  auto const id            = std::string{"01a2595a-7588-7988-8083-c03b5c56b70a"};
  REQUIRE(resolve(id).has_value());
  CHECK(*resolve(id) == std::filesystem::path{"/var/centurion-test/worktrees"} / id);
  CHECK(*resolve(id) == *centurion::capabilities::agent_run::worktree_path(id, settings));
  CHECK_FALSE(resolve("").has_value());
  CHECK_FALSE(resolve("../../etc").has_value());
  CHECK_FALSE(resolve(id + "/x").has_value());
}

TEST_CASE("the agent activity is registered, authorized and served over the agent.run capability", "[host][agent]") {
  auto executor   = engine::async::thread_executor{};
  auto extensions = centurion::host::make_extensions(executor);
  REQUIRE(extensions.has_value());
  REQUIRE(centurion::host::add_agent_activity(**extensions).has_value());
  // Registering it twice is refused: the contract is frozen.
  CHECK_FALSE(centurion::host::add_agent_activity(**extensions).has_value());
  auto const options = centurion::host::runtime_options(":memory:", *extensions);
  REQUIRE(options.capabilities_.size() == 9);
  CHECK(options.capabilities_.front()->descriptor().name_ == "agent.run");
  CHECK(options.capabilities_.front()->descriptor().default_ == engine::capability::call_default::once);
  // The read-only workspace capability is served beside it, and a read repeats safely.
  CHECK(options.capabilities_[1]->descriptor().name_ == "workspace.changes");
  CHECK(options.capabilities_[1]->descriptor().default_ == engine::capability::call_default::run_again);
  // So is the read-only spec capability.
  CHECK(options.capabilities_[2]->descriptor().name_ == "store.document");
  CHECK(options.capabilities_[2]->descriptor().default_ == engine::capability::call_default::run_again);
  // The store capability writes to Centurion's own store; the same record again changes nothing, so it repeats safely.
  CHECK(options.capabilities_[3]->descriptor().name_ == "store.put");
  CHECK(options.capabilities_[3]->descriptor().default_ == engine::capability::call_default::run_again);
  // The store reader reads what the CLI recorded and changes nothing, so it repeats safely too.
  CHECK(options.capabilities_[4]->descriptor().name_ == "store.read");
  CHECK(options.capabilities_[4]->descriptor().default_ == engine::capability::call_default::run_again);
  // The file read of `centurion.read_file@1` writes nothing, so it repeats safely.
  CHECK(options.capabilities_[5]->descriptor().name_ == "workspace.read");
  CHECK(options.capabilities_[5]->descriptor().default_ == engine::capability::call_default::run_again);
  // A publish reads the remote and the pull requests before it writes, so the same call again finds its work done.
  CHECK(options.capabilities_[6]->descriptor().name_ == "git.publish");
  CHECK(options.capabilities_[6]->descriptor().default_ == engine::capability::call_default::run_again);
  // Taking an isolated call's kept work changes the root's worktree, and the same take again finds it done, so it repeats safely.
  CHECK(options.capabilities_[7]->descriptor().name_ == "workspace.take");
  CHECK(options.capabilities_[7]->descriptor().default_ == engine::capability::call_default::run_again);
  // A model turn runs at most once, as an agent call does.
  CHECK(options.capabilities_.back()->descriptor().name_ == "turn.call");
  CHECK(options.capabilities_.back()->descriptor().default_ == engine::capability::call_default::once);
  auto host = engine::runtime::runtime::open(options);
  CHECK(host.has_value());
}

TEST_CASE("the take activity is registered, authorized and refused a second time", "[host][workspace][take]") {
  auto executor   = engine::async::thread_executor{};
  auto extensions = centurion::host::make_extensions(executor);
  REQUIRE(extensions.has_value());
  REQUIRE(centurion::host::add_take_activity(**extensions).has_value());
  CHECK_FALSE(centurion::host::add_take_activity(**extensions).has_value());
  auto host = engine::runtime::runtime::open(centurion::host::runtime_options(":memory:", *extensions));
  CHECK(host.has_value());
}

TEST_CASE("the regular Centurion runtime checks workspace.take's limits", "[host][workspace][take]") {
  auto const options = centurion::host::runtime_options(":memory:", nullptr);
  REQUIRE(options.grant_policy_);
  auto const grant = [](std::string limits) {
    return std::array{engine::store::capability_grant{.capability_ = "workspace.take", .limits_json_ = std::move(limits)}};
  };
  auto const base = std::filesystem::canonical(std::filesystem::temp_directory_path()) /
                    std::format("host-take-grant-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  std::filesystem::create_directories(base / "work" / ".git");
  auto const repo = [&](std::string_view path) { return R"({"repository":")" + std::string{path} + R"("})"; };
  CHECK(options.grant_policy_("local", grant(repo((base / "work").string()))).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant("{}")).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant(repo("relative"))).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant(repo((base / "missing").string()))).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant(R"({"repository":")" + (base / "work").string() + R"(","tools":["Read"]})"))
                  .has_value());
  std::filesystem::remove_all(base);
}

TEST_CASE("the workspace activity is registered, authorized and refused a second time", "[host][workspace]") {
  auto executor   = engine::async::thread_executor{};
  auto extensions = centurion::host::make_extensions(executor);
  REQUIRE(extensions.has_value());
  REQUIRE(centurion::host::add_workspace_activity(**extensions).has_value());
  CHECK_FALSE(centurion::host::add_workspace_activity(**extensions).has_value());
  // Both activities live in one registry.
  REQUIRE(centurion::host::add_agent_activity(**extensions).has_value());
  auto host = engine::runtime::runtime::open(centurion::host::runtime_options(":memory:", *extensions));
  CHECK(host.has_value());
}

TEST_CASE("the regular Centurion runtime checks workspace.changes' limits", "[host][workspace]") {
  auto const options = centurion::host::runtime_options(":memory:", nullptr);
  REQUIRE(options.grant_policy_);
  auto const grant = [](std::string limits) {
    return std::array{engine::store::capability_grant{.capability_ = "workspace.changes", .limits_json_ = std::move(limits)}};
  };
  auto const base = std::filesystem::canonical(std::filesystem::temp_directory_path()) /
                    std::format("host-workspace-grant-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  std::filesystem::create_directories(base / "work" / ".git");
  auto const repo = [&](std::string_view path) { return R"({"repository":")" + std::string{path} + R"("})"; };
  CHECK(options.grant_policy_("local", grant(repo((base / "work").string()))).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant("{}")).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant(repo("relative"))).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant(repo((base / "missing").string()))).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant(R"({"repository":")" + (base / "work").string() + R"(","tools":["Read"]})"))
                  .has_value());
  std::filesystem::remove_all(base);
}

TEST_CASE("the regular Centurion runtime checks agent.run's limits against their closed schema", "[host][agent]") {
  auto const options = centurion::host::runtime_options(":memory:", nullptr);
  REQUIRE(options.grant_policy_);
  auto const grant = [](std::string limits) {
    return std::array{engine::store::capability_grant{.capability_ = "agent.run", .limits_json_ = std::move(limits)}};
  };
  auto const base = std::filesystem::canonical(std::filesystem::temp_directory_path()) /
                    std::format("host-grant-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  std::filesystem::create_directories(base / "work" / ".git");
  auto const closed = [&](std::string_view tools, std::string_view budget, std::string_view repository = {}) {
    auto const repo = repository.empty() ? (base / "work").string() : std::string{repository};
    return R"({"repository":")" + repo + R"(","vendors":["claude"],"models":["haiku"],"efforts":["low"],"tools":)" +
           std::string{tools} + R"(,"max_budget_usd":)" + std::string{budget} + R"(,"max_deadline_ms":1200000})";
  };
  CHECK(options.grant_policy_("local", grant(closed(R"(["Read","Grep"])", "2"))).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant(closed(R"(["Bash"])", "2"))).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant(closed(R"(["Read"])", "50"))).has_value());
  CHECK_FALSE(options.grant_policy_("local", grant("{}")).has_value());
  // The repository is checked on disk: it must exist as a non-bare work tree at its own real path.
  CHECK_FALSE(options.grant_policy_("local", grant(closed(R"(["Read"])", "2", (base / "missing").string()))).has_value());
  std::filesystem::remove_all(base);
}

// A loop of model calls, or a publication, inside one step would show as one step of the run.
TEST_CASE("a bundle's own step may not call a model or publish", "[host][bundle_step]") {
  auto executor = engine::async::thread_executor{};
  auto made     = centurion::host::make_extensions(executor);
  REQUIRE(made.has_value());
  auto const database = std::filesystem::temp_directory_path() / "centurion-host-unused.db";
  auto       live     = centurion::host::runtime_options(database, *made);
  auto       replayed = centurion::host::replay_runtime_options(database, *made, nullptr);
  for (auto const* options : {&live, &replayed}) {
    auto seen = 0;
    for (auto const& each : options->capabilities_) {
      auto const& name = each->descriptor().name_;
      if (name != "agent.run" && name != "turn.call" && name != "git.publish") {
        continue;
      }
      ++seen;
      INFO(name);
      CHECK(called_from_step(*each) == "not_in_bundle_step");
    }
    CHECK(seen == 3);
  }
}

// A blank is taken only where the approval question shows what a start gives, in every field of every capability there
// is. A new capability or a new field of a grant is refused until it is named here and in the rule.
TEST_CASE("a blank stands only for a program or a folder that the approval shows", "[host][blanks]") {
  namespace capabilities = centurion::capabilities;
  auto const schemas     = std::map<std::string, std::string, std::less<>>{
      {"agent.run", std::string{capabilities::agent_contract::capability_limits_schema_json()}},
      {"git.publish", std::string{capabilities::git_publish::limits_schema_json()}},
      {"spec.review", std::string{capabilities::spec_annotations::limits_schema_json()}},
      {"store.document", std::string{capabilities::spec_annotations::limits_schema_json()}},
      {"store.put", std::string{capabilities::store_capability::limits_schema_json()}},
      {"store.read", std::string{capabilities::store_read_capability::limits_schema_json()}},
      {"turn.call", std::string{capabilities::turn_contract::limits_schema_json()}},
      {"workspace.changes", std::string{capabilities::workspace_changes::limits_schema_json()}},
      {"workspace.read", std::string{capabilities::workspace_read::limits_schema_json()}},
      {"workspace.take", std::string{capabilities::workspace_changes::limits_schema_json()}},
      // These two have no schema as JSON: their members, as their grants read them.
      {"process.exec", R"({"properties":{"worktree":{"properties":{"root_run":{},"repository":{}}},"programs":{"items":{}},)"
                       R"("env":{"properties":{"allow":{"items":{}},"pass":{"items":{}},"secret":{"items":{}}}},)"
                       R"("max_deadline_ms":{},"max_output_bytes":{}}})"},
      {"clock", R"({"properties":{}})"},
  };

  auto executor = centurion::engine::async::thread_executor{};
  auto made     = centurion::host::make_extensions(executor);
  REQUIRE(made.has_value());
  auto const options =
      centurion::host::runtime_options(std::filesystem::temp_directory_path() / "centurion-host-unused.db", *made);
  for (auto const& each : options.capabilities_) {
    INFO(each->descriptor().name_);
    CHECK(schemas.contains(each->descriptor().name_));
  }

  // Every place of a schema, as the limits that hold a blank there and nothing else.
  auto found = std::set<std::string>{};
  for (auto const& [capability, schema] : schemas) {
    auto const document = centurion::engine::json::document::parse(schema);
    REQUIRE(document.has_value());
    auto const walk = [&](this auto const& self, centurion::engine::json::value node, std::string const& open,
                          std::string const& close, std::string const& path) -> void {
      if (auto const any = node.at_key("anyOf").and_then([](centurion::engine::json::value v) { return v.get_array(); })) {
        for (auto const each : *any) {
          self(each, open, close, path);
        }
        return;
      }
      if (!path.empty()) {
        for (std::string_view const type : {"string", "array"}) {
          auto const refused = centurion::host::workflow_folders::unshown_blank(
              capability, open + R"({"from_input":"given"})" + close, std::format(R"({{"required":{{"given":"{}"}}}})", type));
          if (!refused) {
            found.insert(std::format("{} {} {}", capability, path, type));
          }
        }
      }
      auto members = 0;
      if (auto const list = node.at_key("properties").and_then([](centurion::engine::json::value v) { return v.get_object(); })) {
        for (auto const [key, value] : *list) {
          ++members;
          self(value, std::format(R"({}{{"{}":)", open, key), "}" + close,
               path.empty() ? std::string{key} : std::format("{}.{}", path, key));
        }
      }
      if (auto const items = node.at_key("items")) {
        // The first and the second item: in a command they are not the same.
        self(*items, open + "[", "]" + close, path + "[0]");
        self(*items, open + R"([0,)", "]" + close, path + "[1]");
      } else if (members == 0 && node.at_key("type")
                                         .and_then([](centurion::engine::json::value v) { return v.get<std::string_view>(); })
                                         .value_or("") == "object") {
        // An object whose members the schema does not name.
        self(centurion::engine::json::document::parse("{}")->root(), open + R"({"any":)", "}" + close, path + ".any");
      }
    };
    walk(document->root(), "", "", "");
  }

  auto const shown = std::set<std::string>{
      "agent.run commands.claude.prefixes[0][0] string",
      "agent.run commands.claude.prefixes[1][0] string",
      "agent.run read_dirs[0] string",
      "agent.run read_dirs[1] string",
      "agent.run repository string",
      "git.publish gh string",
      "git.publish git string",
      "git.publish repository string",
      "process.exec programs array",
      "process.exec programs string",
      "process.exec programs[0] string",
      "process.exec programs[1] string",
      "process.exec worktree string",
      "process.exec worktree.repository string",
      "store.document repository string",
      "workspace.changes repository string",
      "workspace.read repository string",
      "workspace.take repository string",
  };
  CHECK(found == shown);

  // Each of those places shows its value in the question. A place added to the list needs its case here.
  auto const root = std::filesystem::temp_directory_path() /
                    std::format("centurion-shown-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  std::filesystem::create_directories(root / "other" / ".git");
  auto const other = std::filesystem::canonical(root / "other").string();
  struct shown_case {
    std::string place_;
    std::string capability_;
    std::string limits_; // `@` stands where the value goes
    bool        program_;
  };
  auto const exec = [&](std::string const& worktree, std::string const& programs) {
    return std::format(R"({{"worktree":{},"programs":[{}],"max_deadline_ms":1000,"max_output_bytes":1024}})", worktree, programs);
  };
  auto const agent = [&](std::string const& repository, std::string const& more) {
    return std::format(R"({{"repository":{},"vendors":["claude"],"models":{{"claude":["haiku"]}},)"
                       R"("efforts":{{"claude":["low"]}},"tools":["Read"],"max_budget_usd":0.5,"max_deadline_ms":20000{}}})",
                       repository, more);
  };
  auto const publish = [&](std::string const& repository, std::string const& git, std::string const& gh) {
    return std::format(R"({{"repository":{},"remote_url":"https://github.com/me/one.git","github":{{"owner":"me","name":"one"}},)"
                       R"("base":"main","branch_prefix":"bot/","draft":true,"git":{},"gh":{},"max_title_bytes":100,)"
                       R"("max_body_bytes":1000}})",
                       repository, git, gh);
  };
  auto const dir    = std::format(R"("{}")", other);
  auto const beside = std::filesystem::path{other}.parent_path() / "beside";
  std::filesystem::create_directories(beside);
  auto const bin   = std::string{R"("/bin/ls")"};
  auto const only  = std::string{R"({"repository":@})"};
  auto const cases = std::vector<shown_case>{
      {"process.exec worktree", "process.exec", exec("@", bin), false},
      {"process.exec worktree.repository", "process.exec", exec(R"({"root_run":"fresh","repository":@})", bin), false},
      {"process.exec programs", "process.exec", exec(dir, "@"), true},
      {"process.exec programs[0]", "process.exec", exec(dir, R"(@,"/bin/ls")"), true},
      {"process.exec programs[1]", "process.exec", exec(dir, R"("/bin/ls",@)"), true},
      {"agent.run repository", "agent.run", agent("@", ""), false},
      {"agent.run read_dirs[0]", "agent.run", agent(dir, R"(,"read_dirs":[@])"), false},
      {"agent.run read_dirs[1]", "agent.run", agent(dir, std::format(R"(,"read_dirs":["{}",@])", beside.string())), false},
      {"agent.run commands.claude.prefixes[0][0]", "agent.run",
       agent(dir, R"(,"commands":{"claude":{"prefixes":[[@,"status"]],"max_command_ms":1000}})"), true},
      {"agent.run commands.claude.prefixes[1][0]", "agent.run",
       agent(dir, R"(,"commands":{"claude":{"prefixes":[["ls"],[@,"status"]],"max_command_ms":1000}})"), true},
      {"workspace.read repository", "workspace.read", only, false},
      {"workspace.changes repository", "workspace.changes", only, false},
      {"workspace.take repository", "workspace.take", only, false},
      {"store.document repository", "store.document", only, false},
      {"git.publish repository", "git.publish", publish("@", bin, bin), false},
      {"git.publish git", "git.publish", publish(dir, "@", bin), true},
      {"git.publish gh", "git.publish", publish(dir, bin, "@"), true},
  };
  auto named = std::set<std::string>{};
  for (auto const& each : cases) {
    named.insert(each.place_);
    INFO(each.place_);
    auto const own   = root / std::format("value-{}", named.size());
    auto const value = std::filesystem::path{other}.parent_path() / own.filename();
    if (each.program_) {
      std::ofstream{value} << "#!/bin/sh\n";
      std::filesystem::permissions(value, std::filesystem::perms::owner_all);
    } else {
      std::filesystem::create_directories(value / ".git");
    }
    auto limits = each.limits_;
    limits.replace(limits.find('@'), 1, std::format(R"("{}")", value.string()));
    auto const grants = std::vector{centurion::engine::store::capability_grant{each.capability_, limits}};
    auto const items  = centurion::host::grant_list::asks(grants);
    INFO((items ? std::string{} : items.error()));
    REQUIRE(items.has_value());
    auto const question = centurion::host::grant_list::question(
        {.name_ = "flow", .version_ = 1, .digest_ = std::string(64, 'a'), .children_ = {}}, *items, grants, root / "config.toml");
    CHECK(question.contains(value.string()));
  }
  auto listed = std::set<std::string>{};
  for (auto const& each : shown) {
    listed.insert(each.substr(0, each.rfind(' ')));
  }
  CHECK(named == listed);
  std::filesystem::remove_all(root);
}
