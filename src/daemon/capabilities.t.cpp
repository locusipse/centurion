// What the composed runtimes' capabilities are: their descriptors, which every caller and every recorded call depend on, as
// the three compositions (`centuriond`'s, an eval's live and its replay) hold them.
#include <catch2/catch_test_macros.hpp>

#include <stdlib.h>
#include <unistd.h>

import std;
import centurion.daemon;
import centurion.engine.capability;
import centurion.engine.runtime;
import centurion.engine.store;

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
process.exec v1 once real in=9c24ab358d2a89a29757ce65288dc200b3c7db80b9caaf76b6c57405809e6c7b out=22fb577a9f1cbc3fd26cce914d1620299afc810722da1e40beb33d2e7524fa97 limits=e31d1df906d64737b4a38a3d3ccb154e7709aff17a0badcc83d1dede5cfd7fd8
spec.review v1 run_again real in=83aa369d8bc1473c1f9ae8eed4a18123a96e414bddbeefa323001ba5ca120fe8 out=6f106bfe05480ecffff15004b7aefe590a50094e246a4945633aa2f3b6144957 limits=44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a
store.document v1 run_again store.document/git@1 in=8a7cf85b390b301f6a3f4261a7455497ee46a6d5ddbb1234c0225bcf7f62a0f4 out=292420d1b642774546c1dfb6b6e46bcbf959f23acc7917026f085ae986f1a9b9 limits=961b110ff7b75b601dd5a6470702a3955dfddb95b37db3b892a000d9f72a72c6
store.put v1 run_again store.put/sqlite@1 in=4360ecfb938c27a0fd3ed7162aa758d8aef8e3cb03baf9195a480f20db72dfc6 out=a54447d74b528ec574b256e13e29214b52cd6a7fa2a397ccf62e093b08485edc limits=4b103d0e8a3613bfae42f00ee31b7b561d2c99bfcc994553394c68c6a82f5be9
store.read v1 run_again store.read/sqlite@1 in=1fbf12d4f66db82604c36297b351925a7610ee537c570d1cce82abad24824502 out=228f319bc7fc7bf02d2b7df20cc1c980747cdb3ea4acd62eaaa6d04d04a6dc21 limits=71bdd65948d56e741679a5cfc2d54a40ae5e8046066f25c06b47f5102f7a56b8
turn.call v1 once turn.call/headless@1 in=0c2df6db73a7bbe008e78b75a41807e9471ccd59cd475f041e04a1dfe6bf46c8 out=240b7b2eb1da9737c0442c55f1274830c6cc779a79f27aff8182ed373978f910 limits=c39ec4c8cc24ada5705d4f266146a33f26e9c6beeff8aec7a0e2a961ffe16a2b
workspace.changes v1 run_again workspace.changes/git@1 in=6dd795b0de564cb3a3ebc5050373f3678e72bea80d9742b30cb4175c21c28719 out=3fbc94686c9b18b6245513ef080eeed9edaaf7382bc4b4ab4490a3e67e47192f limits=961b110ff7b75b601dd5a6470702a3955dfddb95b37db3b892a000d9f72a72c6
workspace.read v1 run_again workspace.read/openat@1 in=8040d731153f0532ad3199e20904e10cd68fcc107cdb9f60e0ce7e3b93899c1c out=4b87ab8c8a1c22a66a95cf1ee26d1285009bb3fbf21d745df5f3713c2c0c85ae limits=0bf93fad0c71ecd2acfce8ffc77665d8b173474519b923f15aad98e097af4f3b
)table"};

// Taken from the code before the capabilities moved onto the shared base.
constexpr auto eval_table = std::string_view{
    R"table(agent.run v2 once agent.run/claude-headless@1 in=968e22e07db5d80289e1a0f80269071d692d4e0ef50501a0bb3fc44e05fbb34b out=ff512950f02f6e30a95c49cac8bdde9762af1704d724dd0c2a2bbc43346c1faa limits=cd71621f1e0672bd4a226cf52733039489202b4abeff5ffbb5049e0e59920b69
clock v1 run_again real in=17ab3cf4814ccd19320929e3a1e9aa4fee8eef87c8dcfd986f33e5fae267dbfc out=f173872916cfe539bd21cbee6b6f9e7563c00bc891a583d55b7ea8420cf630d2 limits=38cb70e12ef73da3e365ec55ea8e4bf53705613f4aef6600c4838453f2c77deb
process.exec v1 once real in=9c24ab358d2a89a29757ce65288dc200b3c7db80b9caaf76b6c57405809e6c7b out=22fb577a9f1cbc3fd26cce914d1620299afc810722da1e40beb33d2e7524fa97 limits=e31d1df906d64737b4a38a3d3ccb154e7709aff17a0badcc83d1dede5cfd7fd8
spec.review v1 run_again real in=83aa369d8bc1473c1f9ae8eed4a18123a96e414bddbeefa323001ba5ca120fe8 out=6f106bfe05480ecffff15004b7aefe590a50094e246a4945633aa2f3b6144957 limits=44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a
store.document v1 run_again store.document/git@1 in=8a7cf85b390b301f6a3f4261a7455497ee46a6d5ddbb1234c0225bcf7f62a0f4 out=292420d1b642774546c1dfb6b6e46bcbf959f23acc7917026f085ae986f1a9b9 limits=961b110ff7b75b601dd5a6470702a3955dfddb95b37db3b892a000d9f72a72c6
store.put v1 run_again store.put/sqlite@1 in=4360ecfb938c27a0fd3ed7162aa758d8aef8e3cb03baf9195a480f20db72dfc6 out=a54447d74b528ec574b256e13e29214b52cd6a7fa2a397ccf62e093b08485edc limits=4b103d0e8a3613bfae42f00ee31b7b561d2c99bfcc994553394c68c6a82f5be9
store.read v1 run_again store.read/sqlite@1 in=1fbf12d4f66db82604c36297b351925a7610ee537c570d1cce82abad24824502 out=228f319bc7fc7bf02d2b7df20cc1c980747cdb3ea4acd62eaaa6d04d04a6dc21 limits=71bdd65948d56e741679a5cfc2d54a40ae5e8046066f25c06b47f5102f7a56b8
turn.call v1 once turn.call/headless@1 in=0c2df6db73a7bbe008e78b75a41807e9471ccd59cd475f041e04a1dfe6bf46c8 out=240b7b2eb1da9737c0442c55f1274830c6cc779a79f27aff8182ed373978f910 limits=c39ec4c8cc24ada5705d4f266146a33f26e9c6beeff8aec7a0e2a961ffe16a2b
workspace.changes v1 run_again workspace.changes/git@1 in=6dd795b0de564cb3a3ebc5050373f3678e72bea80d9742b30cb4175c21c28719 out=3fbc94686c9b18b6245513ef080eeed9edaaf7382bc4b4ab4490a3e67e47192f limits=961b110ff7b75b601dd5a6470702a3955dfddb95b37db3b892a000d9f72a72c6
workspace.read v1 run_again workspace.read/openat@1 in=8040d731153f0532ad3199e20904e10cd68fcc107cdb9f60e0ce7e3b93899c1c out=4b87ab8c8a1c22a66a95cf1ee26d1285009bb3fbf21d745df5f3713c2c0c85ae limits=0bf93fad0c71ecd2acfce8ffc77665d8b173474519b923f15aad98e097af4f3b
)table"};

// Taken from the code before the capabilities moved onto the shared base.
constexpr auto replay_table = std::string_view{
    R"table(agent.run v2 once replay in=968e22e07db5d80289e1a0f80269071d692d4e0ef50501a0bb3fc44e05fbb34b out=ff512950f02f6e30a95c49cac8bdde9762af1704d724dd0c2a2bbc43346c1faa limits=cd71621f1e0672bd4a226cf52733039489202b4abeff5ffbb5049e0e59920b69
clock v1 run_again real in=17ab3cf4814ccd19320929e3a1e9aa4fee8eef87c8dcfd986f33e5fae267dbfc out=f173872916cfe539bd21cbee6b6f9e7563c00bc891a583d55b7ea8420cf630d2 limits=38cb70e12ef73da3e365ec55ea8e4bf53705613f4aef6600c4838453f2c77deb
process.exec v1 once real in=9c24ab358d2a89a29757ce65288dc200b3c7db80b9caaf76b6c57405809e6c7b out=22fb577a9f1cbc3fd26cce914d1620299afc810722da1e40beb33d2e7524fa97 limits=e31d1df906d64737b4a38a3d3ccb154e7709aff17a0badcc83d1dede5cfd7fd8
session.run v1 once replay in=8394ffa3d0799561302c14d85833db08af93adcdaab00078d0d353b17f3d1570 out=8b998f17d4b891a2602f432e896ccf7747d4eec1b2a2470f2b1aa4c27ab7e578 limits=535f476b66fadd3934a2a8852ab2be3248903f0e2b5e5a1f2b577e83d7bdcccf
spec.review v1 run_again real in=83aa369d8bc1473c1f9ae8eed4a18123a96e414bddbeefa323001ba5ca120fe8 out=6f106bfe05480ecffff15004b7aefe590a50094e246a4945633aa2f3b6144957 limits=44136fa355b3678a1146ad16f7e8649e94fb4fc21fe77e8310c060f61caaff8a
store.document v1 run_again store.document/git@1 in=8a7cf85b390b301f6a3f4261a7455497ee46a6d5ddbb1234c0225bcf7f62a0f4 out=292420d1b642774546c1dfb6b6e46bcbf959f23acc7917026f085ae986f1a9b9 limits=961b110ff7b75b601dd5a6470702a3955dfddb95b37db3b892a000d9f72a72c6
store.put v1 run_again store.put/sqlite@1 in=4360ecfb938c27a0fd3ed7162aa758d8aef8e3cb03baf9195a480f20db72dfc6 out=a54447d74b528ec574b256e13e29214b52cd6a7fa2a397ccf62e093b08485edc limits=4b103d0e8a3613bfae42f00ee31b7b561d2c99bfcc994553394c68c6a82f5be9
store.read v1 run_again store.read/sqlite@1 in=1fbf12d4f66db82604c36297b351925a7610ee537c570d1cce82abad24824502 out=228f319bc7fc7bf02d2b7df20cc1c980747cdb3ea4acd62eaaa6d04d04a6dc21 limits=71bdd65948d56e741679a5cfc2d54a40ae5e8046066f25c06b47f5102f7a56b8
turn.call v1 once replay in=0c2df6db73a7bbe008e78b75a41807e9471ccd59cd475f041e04a1dfe6bf46c8 out=240b7b2eb1da9737c0442c55f1274830c6cc779a79f27aff8182ed373978f910 limits=c39ec4c8cc24ada5705d4f266146a33f26e9c6beeff8aec7a0e2a961ffe16a2b
workspace.changes v1 run_again workspace.changes/git@1 in=6dd795b0de564cb3a3ebc5050373f3678e72bea80d9742b30cb4175c21c28719 out=3fbc94686c9b18b6245513ef080eeed9edaaf7382bc4b4ab4490a3e67e47192f limits=961b110ff7b75b601dd5a6470702a3955dfddb95b37db3b892a000d9f72a72c6
workspace.read v1 run_again workspace.read/openat@1 in=8040d731153f0532ad3199e20904e10cd68fcc107cdb9f60e0ce7e3b93899c1c out=4b87ab8c8a1c22a66a95cf1ee26d1285009bb3fbf21d745df5f3713c2c0c85ae limits=0bf93fad0c71ecd2acfce8ffc77665d8b173474519b923f15aad98e097af4f3b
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
