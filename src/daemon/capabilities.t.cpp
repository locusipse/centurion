// What the composed runtimes' capabilities are: their descriptors, which every caller and every recorded call depend on, as
// the three compositions (`centuriond`'s, an eval's live and its replay) hold them.
#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.capability;
import centurion.daemon;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.host.colours_live;
import centurion.capabilities.session_replay;

namespace {

namespace daemon = centurion::daemon;
namespace cap    = centurion::engine::capability;
namespace fs     = std::filesystem;

/// A directory of its own, removed at the end.
class scratch {
  fs::path _root;

public:
  scratch() {
    auto pattern = (fs::temp_directory_path() / "centurion-capabilities-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
    ::unsetenv("CENTURION_STORE");
  }
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;
  ~scratch() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  [[nodiscard]] auto database() const -> fs::path {
    return _root / "centurion.db";
  }
  [[nodiscard]] auto path(std::string_view name) const -> fs::path {
    return _root / name;
  }
};

// Taken from the code before the capabilities moved onto the shared base.
constexpr auto live_table = std::string_view{
    R"table(agent.run v2 once agent.run/claude-headless@1 in=968e22e07db5d80289e1a0f80269071d692d4e0ef50501a0bb3fc44e05fbb34b out=ff512950f02f6e30a95c49cac8bdde9762af1704d724dd0c2a2bbc43346c1faa limits=cd71621f1e0672bd4a226cf52733039489202b4abeff5ffbb5049e0e59920b69
clock v1 run_again real in=17ab3cf4814ccd19320929e3a1e9aa4fee8eef87c8dcfd986f33e5fae267dbfc out=f173872916cfe539bd21cbee6b6f9e7563c00bc891a583d55b7ea8420cf630d2 limits=38cb70e12ef73da3e365ec55ea8e4bf53705613f4aef6600c4838453f2c77deb
git.publish v1 run_again git.publish/git-gh@1 in=239a51dc2e75d8ce1f93adfc529d6f630f59ea53f26c236916d469e77cda3119 out=44588c8b72a5edd918e3f1cffff2953b34d9a9abc1c9242c964fdfce1eb9e947 limits=e76e99aa449f847c45802321271d4922139c6d7d05d989840c092f120ef103d6
process.exec v1 once real in=9c24ab358d2a89a29757ce65288dc200b3c7db80b9caaf76b6c57405809e6c7b out=22fb577a9f1cbc3fd26cce914d1620299afc810722da1e40beb33d2e7524fa97 limits=e31d1df906d64737b4a38a3d3ccb154e7709aff17a0badcc83d1dede5cfd7fd8
spec.review v1 run_again real in=83aa369d8bc1473c1f9ae8eed4a18123a96e414bddbeefa323001ba5ca120fe8 out=6f106bfe05480ecffff15004b7aefe590a50094e246a4945633aa2f3b6144957 limits=44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a
store.document v1 run_again store.document/git@1 in=8a7cf85b390b301f6a3f4261a7455497ee46a6d5ddbb1234c0225bcf7f62a0f4 out=292420d1b642774546c1dfb6b6e46bcbf959f23acc7917026f085ae986f1a9b9 limits=961b110ff7b75b601dd5a6470702a3955dfddb95b37db3b892a000d9f72a72c6
store.put v1 run_again store.put/sqlite@1 in=4360ecfb938c27a0fd3ed7162aa758d8aef8e3cb03baf9195a480f20db72dfc6 out=a54447d74b528ec574b256e13e29214b52cd6a7fa2a397ccf62e093b08485edc limits=4b103d0e8a3613bfae42f00ee31b7b561d2c99bfcc994553394c68c6a82f5be9
store.read v1 run_again store.read/sqlite@1 in=1fbf12d4f66db82604c36297b351925a7610ee537c570d1cce82abad24824502 out=228f319bc7fc7bf02d2b7df20cc1c980747cdb3ea4acd62eaaa6d04d04a6dc21 limits=71bdd65948d56e741679a5cfc2d54a40ae5e8046066f25c06b47f5102f7a56b8
turn.call v1 once turn.call/headless@1 in=0c2df6db73a7bbe008e78b75a41807e9471ccd59cd475f041e04a1dfe6bf46c8 out=57f660319909db618662a099427539b91a64d7c672a705a2eaa9336fab734396 limits=c39ec4c8cc24ada5705d4f266146a33f26e9c6beeff8aec7a0e2a961ffe16a2b
workspace.changes v1 run_again workspace.changes/git@1 in=6dd795b0de564cb3a3ebc5050373f3678e72bea80d9742b30cb4175c21c28719 out=3fbc94686c9b18b6245513ef080eeed9edaaf7382bc4b4ab4490a3e67e47192f limits=961b110ff7b75b601dd5a6470702a3955dfddb95b37db3b892a000d9f72a72c6
workspace.read v1 run_again workspace.read/openat@1 in=8040d731153f0532ad3199e20904e10cd68fcc107cdb9f60e0ce7e3b93899c1c out=4b87ab8c8a1c22a66a95cf1ee26d1285009bb3fbf21d745df5f3713c2c0c85ae limits=0bf93fad0c71ecd2acfce8ffc77665d8b173474519b923f15aad98e097af4f3b
workspace.take v1 run_again workspace.take/git@1 in=dc24f86992c7a263c89a358db8ce311eb5ae44560ff2f0a4b7a1c7d5c511fdb3 out=6b46b1d893025bcc53136d3de1ab103eccb2ca47b61b4cc0cc54ec1e75b867e7 limits=961b110ff7b75b601dd5a6470702a3955dfddb95b37db3b892a000d9f72a72c6
)table"};

// Taken from the code before the capabilities moved onto the shared base.
constexpr auto eval_table = std::string_view{
    R"table(agent.run v2 once agent.run/claude-headless@1 in=968e22e07db5d80289e1a0f80269071d692d4e0ef50501a0bb3fc44e05fbb34b out=ff512950f02f6e30a95c49cac8bdde9762af1704d724dd0c2a2bbc43346c1faa limits=cd71621f1e0672bd4a226cf52733039489202b4abeff5ffbb5049e0e59920b69
clock v1 run_again real in=17ab3cf4814ccd19320929e3a1e9aa4fee8eef87c8dcfd986f33e5fae267dbfc out=f173872916cfe539bd21cbee6b6f9e7563c00bc891a583d55b7ea8420cf630d2 limits=38cb70e12ef73da3e365ec55ea8e4bf53705613f4aef6600c4838453f2c77deb
git.publish v1 run_again git.publish/git-gh@1 in=239a51dc2e75d8ce1f93adfc529d6f630f59ea53f26c236916d469e77cda3119 out=44588c8b72a5edd918e3f1cffff2953b34d9a9abc1c9242c964fdfce1eb9e947 limits=e76e99aa449f847c45802321271d4922139c6d7d05d989840c092f120ef103d6
process.exec v1 once real in=9c24ab358d2a89a29757ce65288dc200b3c7db80b9caaf76b6c57405809e6c7b out=22fb577a9f1cbc3fd26cce914d1620299afc810722da1e40beb33d2e7524fa97 limits=e31d1df906d64737b4a38a3d3ccb154e7709aff17a0badcc83d1dede5cfd7fd8
spec.review v1 run_again real in=83aa369d8bc1473c1f9ae8eed4a18123a96e414bddbeefa323001ba5ca120fe8 out=6f106bfe05480ecffff15004b7aefe590a50094e246a4945633aa2f3b6144957 limits=44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a
store.document v1 run_again store.document/git@1 in=8a7cf85b390b301f6a3f4261a7455497ee46a6d5ddbb1234c0225bcf7f62a0f4 out=292420d1b642774546c1dfb6b6e46bcbf959f23acc7917026f085ae986f1a9b9 limits=961b110ff7b75b601dd5a6470702a3955dfddb95b37db3b892a000d9f72a72c6
store.put v1 run_again store.put/sqlite@1 in=4360ecfb938c27a0fd3ed7162aa758d8aef8e3cb03baf9195a480f20db72dfc6 out=a54447d74b528ec574b256e13e29214b52cd6a7fa2a397ccf62e093b08485edc limits=4b103d0e8a3613bfae42f00ee31b7b561d2c99bfcc994553394c68c6a82f5be9
store.read v1 run_again store.read/sqlite@1 in=1fbf12d4f66db82604c36297b351925a7610ee537c570d1cce82abad24824502 out=228f319bc7fc7bf02d2b7df20cc1c980747cdb3ea4acd62eaaa6d04d04a6dc21 limits=71bdd65948d56e741679a5cfc2d54a40ae5e8046066f25c06b47f5102f7a56b8
turn.call v1 once turn.call/headless@1 in=0c2df6db73a7bbe008e78b75a41807e9471ccd59cd475f041e04a1dfe6bf46c8 out=57f660319909db618662a099427539b91a64d7c672a705a2eaa9336fab734396 limits=c39ec4c8cc24ada5705d4f266146a33f26e9c6beeff8aec7a0e2a961ffe16a2b
workspace.changes v1 run_again workspace.changes/git@1 in=6dd795b0de564cb3a3ebc5050373f3678e72bea80d9742b30cb4175c21c28719 out=3fbc94686c9b18b6245513ef080eeed9edaaf7382bc4b4ab4490a3e67e47192f limits=961b110ff7b75b601dd5a6470702a3955dfddb95b37db3b892a000d9f72a72c6
workspace.read v1 run_again workspace.read/openat@1 in=8040d731153f0532ad3199e20904e10cd68fcc107cdb9f60e0ce7e3b93899c1c out=4b87ab8c8a1c22a66a95cf1ee26d1285009bb3fbf21d745df5f3713c2c0c85ae limits=0bf93fad0c71ecd2acfce8ffc77665d8b173474519b923f15aad98e097af4f3b
workspace.take v1 run_again workspace.take/git@1 in=dc24f86992c7a263c89a358db8ce311eb5ae44560ff2f0a4b7a1c7d5c511fdb3 out=6b46b1d893025bcc53136d3de1ab103eccb2ca47b61b4cc0cc54ec1e75b867e7 limits=961b110ff7b75b601dd5a6470702a3955dfddb95b37db3b892a000d9f72a72c6
)table"};

// Taken from the code before the capabilities moved onto the shared base.
constexpr auto replay_table = std::string_view{
    R"table(agent.run v2 once replay in=968e22e07db5d80289e1a0f80269071d692d4e0ef50501a0bb3fc44e05fbb34b out=ff512950f02f6e30a95c49cac8bdde9762af1704d724dd0c2a2bbc43346c1faa limits=cd71621f1e0672bd4a226cf52733039489202b4abeff5ffbb5049e0e59920b69
clock v1 run_again real in=17ab3cf4814ccd19320929e3a1e9aa4fee8eef87c8dcfd986f33e5fae267dbfc out=f173872916cfe539bd21cbee6b6f9e7563c00bc891a583d55b7ea8420cf630d2 limits=38cb70e12ef73da3e365ec55ea8e4bf53705613f4aef6600c4838453f2c77deb
git.publish v1 run_again git.publish/git-gh@1 in=239a51dc2e75d8ce1f93adfc529d6f630f59ea53f26c236916d469e77cda3119 out=44588c8b72a5edd918e3f1cffff2953b34d9a9abc1c9242c964fdfce1eb9e947 limits=e76e99aa449f847c45802321271d4922139c6d7d05d989840c092f120ef103d6
process.exec v1 once real in=9c24ab358d2a89a29757ce65288dc200b3c7db80b9caaf76b6c57405809e6c7b out=22fb577a9f1cbc3fd26cce914d1620299afc810722da1e40beb33d2e7524fa97 limits=e31d1df906d64737b4a38a3d3ccb154e7709aff17a0badcc83d1dede5cfd7fd8
session.run v1 once replay in=8394ffa3d0799561302c14d85833db08af93adcdaab00078d0d353b17f3d1570 out=8b998f17d4b891a2602f432e896ccf7747d4eec1b2a2470f2b1aa4c27ab7e578 limits=535f476b66fadd3934a2a8852ab2be3248903f0e2b5e5a1f2b577e83d7bdcccf
spec.review v1 run_again real in=83aa369d8bc1473c1f9ae8eed4a18123a96e414bddbeefa323001ba5ca120fe8 out=6f106bfe05480ecffff15004b7aefe590a50094e246a4945633aa2f3b6144957 limits=44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a
store.document v1 run_again store.document/git@1 in=8a7cf85b390b301f6a3f4261a7455497ee46a6d5ddbb1234c0225bcf7f62a0f4 out=292420d1b642774546c1dfb6b6e46bcbf959f23acc7917026f085ae986f1a9b9 limits=961b110ff7b75b601dd5a6470702a3955dfddb95b37db3b892a000d9f72a72c6
store.put v1 run_again store.put/sqlite@1 in=4360ecfb938c27a0fd3ed7162aa758d8aef8e3cb03baf9195a480f20db72dfc6 out=a54447d74b528ec574b256e13e29214b52cd6a7fa2a397ccf62e093b08485edc limits=4b103d0e8a3613bfae42f00ee31b7b561d2c99bfcc994553394c68c6a82f5be9
store.read v1 run_again store.read/sqlite@1 in=1fbf12d4f66db82604c36297b351925a7610ee537c570d1cce82abad24824502 out=228f319bc7fc7bf02d2b7df20cc1c980747cdb3ea4acd62eaaa6d04d04a6dc21 limits=71bdd65948d56e741679a5cfc2d54a40ae5e8046066f25c06b47f5102f7a56b8
turn.call v1 once replay in=0c2df6db73a7bbe008e78b75a41807e9471ccd59cd475f041e04a1dfe6bf46c8 out=57f660319909db618662a099427539b91a64d7c672a705a2eaa9336fab734396 limits=c39ec4c8cc24ada5705d4f266146a33f26e9c6beeff8aec7a0e2a961ffe16a2b
workspace.changes v1 run_again workspace.changes/git@1 in=6dd795b0de564cb3a3ebc5050373f3678e72bea80d9742b30cb4175c21c28719 out=3fbc94686c9b18b6245513ef080eeed9edaaf7382bc4b4ab4490a3e67e47192f limits=961b110ff7b75b601dd5a6470702a3955dfddb95b37db3b892a000d9f72a72c6
workspace.read v1 run_again workspace.read/openat@1 in=8040d731153f0532ad3199e20904e10cd68fcc107cdb9f60e0ce7e3b93899c1c out=4b87ab8c8a1c22a66a95cf1ee26d1285009bb3fbf21d745df5f3713c2c0c85ae limits=0bf93fad0c71ecd2acfce8ffc77665d8b173474519b923f15aad98e097af4f3b
workspace.take v1 run_again workspace.take/git@1 in=dc24f86992c7a263c89a358db8ce311eb5ae44560ff2f0a4b7a1c7d5c511fdb3 out=6b46b1d893025bcc53136d3de1ab103eccb2ca47b61b4cc0cc54ec1e75b867e7 limits=961b110ff7b75b601dd5a6470702a3955dfddb95b37db3b892a000d9f72a72c6
)table"};

/// One line for each capability, sorted by name: everything a descriptor says.
auto table_of(cap::registry const& registry) -> std::string {
  auto out = std::string{};
  for (auto const& name : registry.names()) {
    auto const& each = registry.find(name)->descriptor();
    out += std::format("{} v{} {} {} in={} out={} limits={}\n", each.name_, each.version_,
                       each.default_ == cap::call_default::once ? "once" : "run_again", each.implementation_,
                       each.input_schema_digest_, each.output_schema_digest_, each.limits_schema_digest_);
  }
  return out;
}

auto table_of(std::vector<std::shared_ptr<cap::capability>> const& capabilities) -> std::string {
  auto registry = cap::registry{};
  for (auto const& each : capabilities) {
    REQUIRE(registry.add(each).has_value());
  }
  return table_of(registry);
}

} // namespace

TEST_CASE("the live composition's capabilities keep their descriptors", "[capability][descriptors]") {
  auto const here     = scratch{};
  auto const composed = daemon::compose(here.database());
  REQUIRE(composed.has_value());
  CHECK(table_of(composed->options_.capabilities_) == live_table);
}

TEST_CASE("a live eval's capabilities keep their descriptors", "[capability][descriptors]") {
  auto const here     = scratch{};
  auto const composed = daemon::compose_eval(
      here.database(),
      {.replay_ = false, .recordings_ = {}, .store_file_ = here.path("eval-store.db"), .models_ = {}, .children_ = {}});
  REQUIRE(composed.has_value());
  CHECK(table_of(composed->options_.capabilities_) == eval_table);
}

TEST_CASE("a replay eval's capabilities keep their descriptors", "[capability][descriptors]") {
  auto const here     = scratch{};
  auto const composed = daemon::compose_eval(here.database(), {.replay_     = true,
                                                               .recordings_ = here.path("none.jsonl"),
                                                               .store_file_ = here.path("eval-store.db"),
                                                               .models_     = {},
                                                               .children_   = {}});
  REQUIRE(composed.has_value());
  CHECK(table_of(composed->options_.capabilities_) == replay_table);
}

namespace {

/// The refusal the composed runtime's grant policy gives to @p grants, or empty when it allows them.
auto refusal_of(std::vector<std::pair<std::string, std::string>> const& grants, fs::path const& database) -> std::string {
  auto const composed = daemon::compose(database);
  REQUIRE(composed.has_value());
  auto asked = std::vector<centurion::engine::store::capability_grant>{};
  for (auto const& [name, limits] : grants) {
    asked.push_back({.capability_ = name, .limits_json_ = limits});
  }
  auto const checked = composed->options_.grant_policy_("local", asked);
  return checked ? std::string{} : checked.error();
}

} // namespace

TEST_CASE("a start with several bad grants is refused for the same one first", "[capability][grants]") {
  auto const here       = scratch{};
  auto const bad_review = std::pair<std::string, std::string>{"spec.review", R"({"actions":["begin"]})"};
  auto const bad_agent  = std::pair<std::string, std::string>{"agent.run", "{}"};
  auto const bad_read   = std::pair<std::string, std::string>{"workspace.read", "{}"};
  auto const bad_exec   = std::pair<std::string, std::string>{"process.exec", "{}"};
  auto const bad_clock  = std::pair<std::string, std::string>{"clock", R"({"a":1})"};
  auto const reserved   = std::pair<std::string, std::string>{"session.run", "{}"};

  // The reviewer's check comes first, then the host's in the order the grants are listed, then the process capabilities'.
  CHECK(refusal_of({bad_exec, bad_agent, bad_review}, here.database()) ==
        "spec.review limits refused: the grant takes no limits");
  CHECK(refusal_of({bad_exec, bad_read, bad_agent}, here.database()).starts_with("workspace.read limits refused: "));
  CHECK(refusal_of({bad_agent, bad_read, bad_exec}, here.database()).starts_with("agent.run limits refused: "));
  CHECK(refusal_of({bad_clock, bad_exec}, here.database()).starts_with("clock: "));
  CHECK(refusal_of({bad_exec, bad_clock}, here.database()).starts_with("process.exec: "));
  CHECK(refusal_of({bad_exec, reserved}, here.database()) == "session.run is reserved for the Centurion session workflow");
  CHECK(refusal_of({reserved, bad_agent}, here.database()) == "session.run is reserved for the Centurion session workflow");
  CHECK(refusal_of({{"clock", "{}"}}, here.database()).empty());
}

namespace {

namespace base = centurion::capability;
namespace st   = centurion::engine::store;

/// Opens and closes a runtime on @p options, which migrates its database: a wrapper reads the run's start from it before it
/// delegates, so a call reaches the capability only when the database is there.
void migrate(centurion::engine::runtime::runtime_options const& options) {
  auto opened = centurion::engine::runtime::runtime::open(options);
  REQUIRE(opened.has_value());
}

/// The three compositions' capabilities, each under the name of its composition.
auto compositions(fs::path const& directory)
    -> std::vector<std::pair<std::string, std::vector<std::shared_ptr<cap::capability>>>> {
  fs::create_directories(directory);
  auto result = std::vector<std::pair<std::string, std::vector<std::shared_ptr<cap::capability>>>>{};
  auto live   = daemon::compose(directory / "live.db");
  REQUIRE(live.has_value());
  migrate(live->options_);
  result.emplace_back("the live composition", live->options_.capabilities_);
  auto eval = daemon::compose_eval(
      directory / "eval.db",
      {.replay_ = false, .recordings_ = {}, .store_file_ = directory / "eval-store.db", .models_ = {}, .children_ = {}});
  REQUIRE(eval.has_value());
  migrate(eval->options_);
  result.emplace_back("a live eval", eval->options_.capabilities_);
  auto replay = daemon::compose_eval(directory / "replay.db", {.replay_     = true,
                                                               .recordings_ = directory / "none.jsonl",
                                                               .store_file_ = directory / "replay-store.db",
                                                               .models_     = {},
                                                               .children_   = {}});
  REQUIRE(replay.has_value());
  migrate(replay->options_);
  result.emplace_back("a replay eval", replay->options_.capabilities_);
  return result;
}

/// Where a call comes from: the origin of the run's code, and of the definition that fixed its grants.
struct origins {
  st::workflow_origin caller_;
  st::workflow_origin granted_by_;
};

constexpr auto both_installed = origins{st::workflow_origin::file, st::workflow_origin::file};

/// Calls @p capability once, from @p where, with the input and grant limits given as JSON text.
auto call_from(cap::capability& capability, origins where, std::string_view input_text = "{}",
               std::string_view limits_text = "{}") -> cap::call_outcome {
  auto context                = cap::capability_context{};
  context.run_id_             = "run";
  context.root_run_id_        = "run";
  context.caller_.origin_     = where.caller_;
  context.granted_by_.origin_ = where.granted_by_;
  auto const input            = centurion::engine::json::document::parse(input_text);
  auto const granted          = centurion::engine::json::document::parse(limits_text);
  REQUIRE(input.has_value());
  REQUIRE(granted.has_value());
  auto executor = centurion::engine::async::thread_executor{};
  auto scope    = centurion::engine::async::task_scope{executor};
  auto result   = std::optional<cap::call_outcome>{};
  auto consume  = [&]() -> centurion::engine::async::task<void> {
    result = co_await capability.call(std::move(context), input->root(), granted->root());
  };
  REQUIRE(scope.spawn(consume()));
  REQUIRE(scope.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

/// The `session.run` capabilities a session workflow's private runtime is served with: the live ones of a guest, and the
/// replay one, built from one approved record.
auto session_capabilities() -> std::vector<std::shared_ptr<base::declared_capability>> {
  auto       out    = centurion::host::colours_live::capabilities({});
  auto const digest = std::string(64, 'a');
  auto       replay =
      centurion::capabilities::session_replay::make({{.input_sha256_ = digest,
                                                      .task_sha256_  = digest,
                                                      .fixture_      = "fixture",
                                                      .profile_      = "profile",
                                                      .result_ = centurion::capabilities::session_replay::outcome::completed}});
  REQUIRE(replay.has_value());
  out.push_back(std::move(*replay));
  return out;
}

} // namespace

namespace {

/// Whether @p each says who may call it, as a declaration that is whole.
void check_declared(std::shared_ptr<cap::capability> const& each) {
  auto const* declared = dynamic_cast<base::declared_capability const*>(each.get());
  CAPTURE(each->descriptor().name_);
  REQUIRE(declared != nullptr);
  auto const& policy = declared->admission_policy();
  if (policy.is_open()) {
    CHECK_FALSE(policy.reason().empty());
    CHECK(policy.code().empty());
  } else {
    CHECK_FALSE(policy.code().empty());
    CHECK_FALSE(policy.message().empty());
  }
}

} // namespace

TEST_CASE("every registered capability declares who may call it", "[capability][admission]") {
  auto const here = scratch{};
  for (auto const& [composition, capabilities] : compositions(here.path("walk"))) {
    CAPTURE(composition);
    REQUIRE_FALSE(capabilities.empty());
    for (auto const& each : capabilities) {
      check_declared(each);
    }
  }
}

TEST_CASE("every session.run capability a session workflow is served with declares who may call it", "[capability][admission]") {
  auto const capabilities = session_capabilities();
  REQUIRE(capabilities.size() == 3);
  for (auto const& each : capabilities) {
    CAPTURE(each->descriptor().implementation_);
    CHECK(each->descriptor().name_ == "session.run");
    check_declared(each);
  }
}

TEST_CASE("process.exec admits installed bundles only and the clock stays open, with its reason", "[capability][admission]") {
  auto const here = scratch{};
  auto const sets = compositions(here.path("exec"));
  for (auto const& [composition, capabilities] : sets) {
    CAPTURE(composition);
    for (auto const& each : capabilities) {
      auto const& name   = each->descriptor().name_;
      auto const& policy = dynamic_cast<base::declared_capability const&>(*each).admission_policy();
      if (name == "process.exec") {
        CHECK_FALSE(policy.is_open());
        CHECK(policy.code() == "exec_admission_refused");
      }
      if (name == "clock") {
        CHECK(policy.is_open());
        CHECK(policy.reason().contains("nothing to protect"));
        CHECK_FALSE(policy.reason().contains("undecided"));
      }
    }
  }
}

TEST_CASE("every capability that admits installed bundles only refuses a call that generated code makes or granted, with its "
          "declared code",
          "[capability][admission]") {
  auto const here      = scratch{};
  auto       gated     = 0U;
  auto const generated = st::workflow_origin::generated;
  auto const installed = st::workflow_origin::file;
  auto const unwelcome = std::array{origins{generated, generated},  // a script run
                                    origins{installed, generated},  // an installed bundle under grants a script fixed
                                    origins{generated, installed}}; // generated code under an installed bundle's grants
  auto const check_one = [&](std::shared_ptr<cap::capability> const& each) {
    auto const& policy = dynamic_cast<base::declared_capability const&>(*each).admission_policy();
    if (policy.is_open()) {
      return;
    }
    CAPTURE(each->descriptor().name_);
    ++gated;
    for (auto const where : unwelcome) {
      CAPTURE(where.caller_, where.granted_by_);
      auto const refused = call_from(*each, where);
      REQUIRE_FALSE(refused.has_value());
      CHECK(refused.error().code_ == policy.code());
      CHECK(refused.error().message_ == policy.message());
      CHECK_FALSE(refused.error().retryable_);
    }
  };
  for (auto const& [composition, capabilities] : compositions(here.path("generated"))) {
    CAPTURE(composition);
    for (auto const& each : capabilities) {
      check_one(each);
    }
  }
  for (auto const& each : session_capabilities()) {
    check_one(each);
  }
  CHECK(gated > 0);
}

namespace {

/// One call and what it must be refused with. The strings are those the capabilities gave before they stood on the shared
/// base, read from the code of that time, so a refactor that changes a code, a message or a retry flag fails here.
struct refusal_row {
  std::string_view name_;      ///< The capability.
  std::string_view when_;      ///< Which call.
  origins          where_;     ///< Where it comes from.
  std::string_view input_;     ///< The call's input.
  std::string_view limits_;    ///< The grant's limits.
  std::string_view code_;      ///< The failure code.
  std::string_view message_;   ///< The failure message.
  bool             retryable_; ///< Whether the call may be repeated.
};

constexpr auto script = origins{st::workflow_origin::generated, st::workflow_origin::generated};

/// A grant the capability cannot read.
constexpr auto unreadable = std::string_view{R"({"unknown_key":1})"};

constexpr auto live_refusals = std::array{
    refusal_row{"agent.run", "a script run", script, "{}", "{}", "agent_admission_refused",
                "only an installed bundle may run the agent activity", false},
    refusal_row{"agent.run", "an installed bundle under an unreadable grant", both_installed, "{}", unreadable,
                "agent_admission_refused", "the agent.run grant is not valid", false},
    refusal_row{"turn.call", "a script run", script, "{}", "{}", "turn_admission_refused",
                "only an installed bundle may run a model turn", false},
    refusal_row{"turn.call", "an installed bundle under an unreadable grant", both_installed, "{}", unreadable,
                "turn_admission_refused", "the turn.call grant is not valid", false},
    refusal_row{"workspace.read", "a script run", script, "{}", "{}", "read_admission_refused",
                "only an installed bundle may read the repository", false},
    refusal_row{"workspace.read", "an installed bundle under an unreadable grant", both_installed, "{}", unreadable,
                "read_admission_refused", "the workspace.read grant is not valid", false},
    refusal_row{"workspace.changes", "a script run", script, "{}", "{}", "workspace_admission_refused",
                "only an installed bundle may read the workspace", false},
    refusal_row{"workspace.changes", "an installed bundle under an unreadable grant", both_installed, "{}", unreadable,
                "workspace_admission_refused", "the workspace.changes grant is not valid", false},
    refusal_row{"workspace.take", "a script run", script, "{}", "{}", "take_admission_refused",
                "only an installed bundle may take the kept work of a call", false},
    refusal_row{"workspace.take", "an installed bundle under an unreadable grant", both_installed, "{}", unreadable,
                "take_admission_refused", "the workspace.take grant is not valid", false},
    refusal_row{"store.put", "a script run", script, "{}", "{}", "store_admission_refused",
                "only an installed bundle may write to the store", false},
    refusal_row{"store.put", "an installed bundle under an unreadable grant", both_installed, "{}", unreadable,
                "store_admission_refused", "the store.put grant is not valid", false},
    refusal_row{"store.read", "a script run", script, "{}", "{}", "store_admission_refused",
                "only an installed bundle may read the store", false},
    refusal_row{"store.read", "an installed bundle under an unreadable grant", both_installed, "{}", unreadable,
                "store_admission_refused", "the store.read grant is not valid", false},
    refusal_row{"store.document", "a script run", script, "{}", "{}", "spec_admission_refused",
                "only an installed bundle may read a spec", false},
    refusal_row{"store.document", "an installed bundle under an unreadable grant", both_installed, "{}", unreadable,
                "spec_admission_refused", "the store.document grant is not valid", false},
    refusal_row{"spec.review", "a script run", script, "{}", "{}", "review_admission_refused",
                "only an installed bundle acts as a reviewer workflow", false},
    refusal_row{"spec.review", "an installed bundle under a grant with limits", both_installed, "{}", unreadable,
                "review_admission_refused", "the spec.review grant takes no limits", false},
    // Open: a script run is not refused at admission, and meets the capability's own checks as any other run does.
    refusal_row{"clock", "a script run, whose grant is unreadable", script, "{}", unreadable, "invalid_grant",
                "the limits of clock must be {}", false},
    refusal_row{"clock", "an installed bundle under an unreadable grant", both_installed, "{}", unreadable, "invalid_grant",
                "the limits of clock must be {}", false},
    refusal_row{"clock", "a script run with an input that is not {}", script, unreadable, "{}", "invalid_input",
                "the input of clock must be {}", false},
    // Installed bundles only for the commands a grant lists: a script run is refused whatever its grant says, and a bad
    // grant of an installed bundle keeps the code and the text the contract gave it.
    refusal_row{"process.exec", "a script run", script, "{}", "{}", "exec_admission_refused",
                "only an installed bundle may run granted commands", false},
    refusal_row{"process.exec", "a script run, whose grant is unreadable", script, "{}", unreadable, "exec_admission_refused",
                "only an installed bundle may run granted commands", false},
    refusal_row{"process.exec", "an installed bundle under an unreadable grant", both_installed, "{}", unreadable,
                "invalid_grant", "the limits have the unknown key 'unknown_key'", false},
    // Installed bundles only for a branch that leaves the machine: a script run is refused whatever its grant says, and a bad
    // grant of an installed bundle keeps the code `invalid_grant` and the parser's text.
    refusal_row{"git.publish", "a script run", script, "{}", "{}", "publish_admission_refused",
                "only an installed bundle may publish a branch", false},
    refusal_row{"git.publish", "a script run, whose grant is unreadable", script, "{}", unreadable, "publish_admission_refused",
                "only an installed bundle may publish a branch", false},
    refusal_row{"git.publish", "an installed bundle under an unreadable grant", both_installed, "{}", unreadable, "invalid_grant",
                "limits must have exactly repository, remote_url, github, base, branch_prefix, draft, git, gh, max_title_bytes "
                "and max_body_bytes",
                false},
    refusal_row{"process.exec", "an installed bundle with a grant that names nothing", both_installed, "{}", "{}",
                "invalid_grant", "the limits must give worktree, programs, max_deadline_ms and max_output_bytes", false},
};

constexpr auto replay_refusals = std::array{
    refusal_row{"turn.call", "a script run", script, "{}", "{}", "turn_admission_refused",
                "only an installed bundle may run a model turn", false},
    refusal_row{"turn.call", "an installed bundle under an unreadable grant", both_installed, "{}", unreadable,
                "turn_admission_refused", "the turn.call grant is not valid", false},
    refusal_row{"agent.run", "any call", script, "{}", "{}", "not_replayable",
                "agent.run cannot be replayed: it changes a worktree, and a recording cannot; evaluate a workflow that makes "
                "such calls live",
                false},
    refusal_row{"session.run", "any call", both_installed, "{}", "{}", "not_replayable",
                "session.run cannot be replayed: it changes a worktree, and a recording cannot; evaluate a workflow that makes "
                "such calls live",
                false},
};

/// The `session.run` capabilities, by the name their implementation gives them.
constexpr auto session_refusals = std::array{
    refusal_row{"docker-claude-print", "a script run", script, "{}", "{}", "profile_denied",
                "the grant did not allow the profile", false},
    refusal_row{"docker-claude-print", "an installed bundle with nothing granted", both_installed, "{}", "{}", "profile_denied",
                "the grant did not allow the profile", false},
    refusal_row{"docker-claude-print", "a parallel call with no task", script, "{}", "{}", "profile_denied",
                "task has no parallel Colours guest", false},
    refusal_row{"replay", "a script run", script, "{}", "{}", "replay_not_authorized",
                "the replay input does not satisfy its grant", false},
    refusal_row{"replay", "an installed bundle with nothing granted", both_installed, "{}", "{}", "replay_not_authorized",
                "the replay input does not satisfy its grant", false},
};

/// Calls the capability that @p row names among @p capabilities and checks what it is refused with.
void expect_refusal(refusal_row const& row, std::vector<std::shared_ptr<cap::capability>> const& capabilities) {
  CAPTURE(row.name_, row.when_);
  auto const found = std::ranges::find(capabilities, row.name_, [](auto const& each) { return each->descriptor().name_; });
  REQUIRE(found != capabilities.end());
  auto const refused = call_from(**found, row.where_, row.input_, row.limits_);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == row.code_);
  CHECK(refused.error().message_ == row.message_);
  CHECK(refused.error().retryable_ == row.retryable_);
}

} // namespace

TEST_CASE("every capability refuses a call with the code, message and retry flag it gave before the base",
          "[capability][refusals]") {
  auto const here = scratch{};
  auto const sets = compositions(here.path("refusals"));
  for (auto const& row : live_refusals) {
    expect_refusal(row, sets[0].second);
  }
  for (auto const& row : replay_refusals) {
    expect_refusal(row, sets[2].second);
  }
  // The same table applies to the live eval's capabilities, which are the live composition's without the reviewer's.
  for (auto const& row : live_refusals) {
    if (row.name_ != "spec.review") {
      expect_refusal(row, sets[1].second);
    }
  }
}

TEST_CASE("the session.run capabilities refuse a call with the code and message they gave before the base",
          "[capability][refusals]") {
  auto const capabilities = session_capabilities();
  auto       as_base      = std::vector<std::shared_ptr<cap::capability>>{};
  for (auto const& each : capabilities) {
    as_base.push_back(each);
  }
  auto const live     = std::vector<std::shared_ptr<cap::capability>>{as_base[0]};
  auto const parallel = std::vector<std::shared_ptr<cap::capability>>{as_base[1]};
  auto const replayed = std::vector<std::shared_ptr<cap::capability>>{as_base[2]};
  for (auto const& row : session_refusals) {
    auto const& set = row.name_ == "replay" ? replayed : row.when_.starts_with("a parallel") ? parallel : live;
    // The names are of implementations here, so each capability is called by position.
    auto const refused = call_from(*set.front(), row.where_, row.input_, row.limits_);
    CAPTURE(row.name_, row.when_);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code_ == row.code_);
    CHECK(refused.error().message_ == row.message_);
    CHECK(refused.error().retryable_ == row.retryable_);
  }
}
