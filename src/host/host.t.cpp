// Centurion's composition runs a Lua workflow through an activity registered on its registry: the registry
// `make_extensions` builds accepts an activity, the runtime opened with `runtime_options` serves it, and a bundle
// that calls it completes with its result.
#include <catch2/catch_test_macros.hpp>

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
