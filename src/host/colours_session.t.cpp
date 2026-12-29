// The same frozen Colours workflow consumes replay receipts for all four profile identities.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.client;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.store;
import centurion.host.colours_session;
import centurion.capabilities.live_terminal;
import centurion.capabilities.session_replay;
import centurion.host.session_run;

namespace {

namespace colours = centurion::host::colours_session;
namespace replay  = centurion::capabilities::session_replay;
namespace json    = centurion::engine::json;
namespace cap     = centurion::engine::capability;
namespace client  = centurion::engine::client;
using namespace std::chrono_literals;

class paused_replay final : public centurion::capability::forwarding {
public:
  std::promise<std::string> running_;
  std::promise<void>        resume_;

  explicit paused_replay(std::shared_ptr<centurion::capability::declared_capability> replay) : forwarding(std::move(replay)) {
  }

  auto call(cap::capability_context context, json::value input, json::value limits)
      -> centurion::engine::async::task<cap::call_outcome> override {
    running_.set_value(context.run_id_);
    if (resume_.get_future().wait_for(10s) != std::future_status::ready) {
      co_return std::unexpected(cap::capability_failure{.code_ = "fixture_timeout", .message_ = "query test never resumed"});
    }
    co_return co_await inner()->call(std::move(context), input, limits);
  }
};

// These are the approved synthetic inputs, pinned independently of the workflow emitting its requests.
struct approved_profile {
  colours::profile                selected_;
  std::string_view                name_;
  std::array<std::string_view, 3> request_digests_;
};

constexpr auto codex_interactive  = approved_profile{colours::profile::codex_interactive,
                                                     "codex-interactive",
                                                     {"70bd4f7e068680ae27138b14ebf71781fdfb75afe7394ec76df181f50c973397",
                                                      "f6cceda2a4c88359f99314fd5bac11f9300817c4096a163fd823e54a71adc130",
                                                      "b819898d455767429bb1f918220e85a17a324356ff6eb07f3e01617570b372b5"}};
constexpr auto claude_interactive = approved_profile{colours::profile::claude_interactive,
                                                     "claude-interactive",
                                                     {"a6b483c7ccc0077ae5d0aa5071d83bf465ad375e48466f53a8133696172c4fd8",
                                                      "d82bde136ecff4134872db299679999f76cd067722297c7ec8229dd55196b1d6",
                                                      "cdfb8e899cba7bd2ef6aea01ba0e927eaaf6b8cfd9e7557e9820ae5ce4e3944e"}};
constexpr auto codex_exec         = approved_profile{colours::profile::codex_exec,
                                                     "codex-exec",
                                                     {"bde299fdefa41be7a44902cd8865a8bbdf6c533d80735303820ab929046d39e0",
                                                      "72be60807e7fd1a3b5fa2dceb276829897cd64679b8cf27ce38fe5db2c801788",
                                                      "033b1211697fd128c7797c76b59c09b11bdc4f50428477335a21de3d0c4cd1bc"}};
constexpr auto claude_print       = approved_profile{colours::profile::claude_print,
                                                     "claude-print",
                                                     {"72d7a9032b368471a436f2c9d52dfa5646ebbe6fdd209a6ca725d738ce668629",
                                                      "7929273e14cd50c78320378beeb8bd926c79ec68bf252346a4e4636c99542e68",
                                                      "7104ecb984ee10b845563603651857f31fb9f3e3713d8ed35325033a562b741c"}};
constexpr auto task_digests = std::array<std::string_view, 3>{"3fa301da09d85853d277fff846931ede111c4b0a3bd66e797312ddb5e037157e",
                                                              "db2e73e4995f72a7a7b5d67191c9255dda860f7a1f555d13274817a439cbab12",
                                                              "a57443d46d9b4aa52a31a1832f7c7d9e0116e00e616f0075969c40742fafd007"};

auto step_field(json::value value, std::string_view key) -> std::string {
  return value.at_key(key).and_then([](json::value field) { return field.get<std::string>(); }).value();
}

class scratch {
  std::filesystem::path _path =
      std::filesystem::temp_directory_path() / ("centurion-colours-replay-" + centurion::engine::crypto::random_hex_token());

public:
  ~scratch() {
    auto error = std::error_code{};
    std::filesystem::remove_all(_path, error);
  }
  auto path() const -> std::filesystem::path const& {
    return _path;
  }
};

} // namespace

TEST_CASE("Colours runs its frozen session workflow against the four approved response profiles", "[host][colours][replay]") {
  auto selected = codex_interactive;
  SECTION("Codex interactive") {
  }
  SECTION("Claude interactive") {
    selected = claude_interactive;
  }
  SECTION("Codex exec") {
    selected = codex_exec;
  }
  SECTION("Claude print") {
    selected = claude_print;
  }
  auto records = std::vector<replay::record>{};
  for (std::size_t index = 0; index < task_digests.size(); ++index) {
    records.push_back({.input_sha256_ = std::string(selected.request_digests_[index]),
                       .task_sha256_  = std::string(task_digests[index]),
                       .fixture_      = "colours-v1",
                       .profile_      = std::string(selected.name_)});
  }
  auto const expected_profile = records.front().profile_;
  auto       implementation   = replay::make(std::move(records));
  REQUIRE(implementation);
  auto const directory = scratch{};
  auto       result    = colours::run(directory.path(), selected.selected_, *implementation);
  if (!result) {
    INFO(result.error());
  }
  REQUIRE(result);
  INFO(result->error_json_.value_or(""));
  REQUIRE(result->status_ == centurion::engine::store::run_status::completed);
  REQUIRE(result->result_json_);
  auto reply = json::document::parse(*result->result_json_);
  REQUIRE(reply);
  auto const tasks = std::array{std::pair{"red", "T-001"}, std::pair{"blue", "T-002"}, std::pair{"count", "T-003"}};
  for (auto const& [lane, task] : tasks) {
    auto receipt = reply->at_key(lane);
    REQUIRE(receipt);
    CHECK(step_field(*receipt, "implementation") == "replay");
    CHECK(step_field(*receipt, "profile") == expected_profile);
    CHECK(step_field(*receipt, "task") == task);
  }
}

TEST_CASE("The Codex qualification settles from exactly one approved replay record", "[host][colours_session]") {
  auto implementation = replay::make({{.input_sha256_ = std::string(codex_exec.request_digests_.front()),
                                       .task_sha256_  = std::string(task_digests.front()),
                                       .fixture_      = "colours-v1",
                                       .profile_      = "codex-exec"}});
  REQUIRE(implementation);
  auto const directory = scratch{};
  auto       result    = colours::run(directory.path(), colours::profile::codex_exec, *implementation, {}, true);
  REQUIRE(result);
  REQUIRE(result->status_ == centurion::engine::store::run_status::completed);
  REQUIRE(result->result_json_);
  auto receipt = json::document::parse(*result->result_json_);
  REQUIRE(receipt);
  CHECK(step_field(receipt->root(), "task") == "T-001");
  CHECK(step_field(receipt->root(), "implementation") == "replay");
}

TEST_CASE("Colours exposes scoped read-only queries while a task is active", "[host][colours_session]") {
  auto replay = replay::make({{.input_sha256_ = std::string(codex_exec.request_digests_.front()),
                               .task_sha256_  = std::string(task_digests.front()),
                               .fixture_      = "colours-v1",
                               .profile_      = "codex-exec"}});
  REQUIRE(replay);
  auto implementation = std::make_shared<paused_replay>(*replay);
  auto running        = implementation->running_.get_future();
  // Use a short path for the Unix socket names, including on macOS.
  auto const directory = std::filesystem::path{"/tmp"} / ("centurion-colours-" + centurion::engine::crypto::random_hex_token());
  auto       session   = std::async(std::launch::async, [&] {
    auto terminals = std::make_shared<centurion::capabilities::live_terminal::registry>(
        [](std::string_view, std::string_view) { return centurion::capabilities::live_terminal::access::metadata; });
    return colours::run(directory, colours::profile::codex_exec, implementation, std::move(terminals), true);
  });
  auto const cleanup   = [&] {
    auto error = std::error_code{};
    std::filesystem::remove_all(directory, error);
  };
  auto const resume = [&] { implementation->resume_.set_value(); };
  try {
    REQUIRE(running.wait_for(5s) == std::future_status::ready);
    auto const id     = running.get();
    auto const socket = directory / "run.sock";
    CHECK(std::filesystem::is_socket(directory / "terminals.sock"));
    auto owner = client::connection::open(socket, {.scope_ = "centurion.session"});
    REQUIRE(owner);
    auto const args = std::format(R"({{"run_id":"{}"}})", id);
    CHECK(owner->call("run.get", args, 1s).has_value());
    auto cancel = owner->call("run.cancel", args, 1s);
    REQUIRE_FALSE(cancel);
    CHECK(cancel.error().code() == client::error_code::unsupported);
    auto other = client::connection::open(socket);
    REQUIRE(other);
    auto hidden = other->call("run.get", args, 1s);
    REQUIRE_FALSE(hidden);
    CHECK(hidden.error().code() == client::error_code::not_found);
  } catch (...) {
    resume();
    session.wait();
    cleanup();
    throw;
  }
  resume();
  auto result = session.get();
  CHECK_FALSE(std::filesystem::exists(directory / "terminals.sock"));
  CHECK_FALSE(std::filesystem::exists(directory / "run.sock"));
  CHECK(std::filesystem::is_regular_file(directory / "run.db"));
  cleanup();
  REQUIRE(result);
  CHECK(result->status_ == centurion::engine::store::run_status::completed);
}

TEST_CASE("three-way Colours joins exactly one receipt from every independent task", "[host][colours][replay]") {
  auto records = std::vector<replay::record>{{.input_sha256_ = std::string(codex_interactive.request_digests_[0]),
                                              .task_sha256_  = std::string(task_digests[0]),
                                              .fixture_      = "colours-v1",
                                              .profile_      = "codex-interactive"},
                                             {.input_sha256_ = std::string(codex_interactive.request_digests_[2]),
                                              .task_sha256_  = std::string(task_digests[2]),
                                              .fixture_      = "colours-v1",
                                              .profile_      = "codex-interactive"},
                                             {.input_sha256_ = "1c015b97dc52f707c9ffe4db64a051f51ef8b2d924ecd00587de2060e9e14a63",
                                              .task_sha256_  = "2431705297b72316b36228ba559bce4ccfc3d01d3df35cb85239a26e1f2eeace",
                                              .fixture_      = "colours-v1",
                                              .profile_      = "codex-interactive"}};
  auto missing = false;
  SECTION("all three children join") {
  }
  SECTION("a missing receipt fails the parent") {
    missing = true;
    records.pop_back();
  }
  auto implementation = replay::make(std::move(records));
  REQUIRE(implementation);
  auto const directory = scratch{};
  auto       result    = colours::run(directory.path(), colours::profile::codex_interactive, *implementation, {}, false, true);
  REQUIRE(result);
  if (missing) {
    CHECK(result->status_ == centurion::engine::store::run_status::failed);
    return;
  }
  REQUIRE(result->status_ == centurion::engine::store::run_status::completed);
  REQUIRE(result->result_json_);
  auto joined = json::document::parse(*result->result_json_);
  REQUIRE(joined);
  auto object = joined->root().get_object();
  REQUIRE(object);
  CHECK(object->size() == 3);
  for (auto const& [lane, task] :
       std::array{std::pair{"red", "T-001"}, std::pair{"count", "T-003"}, std::pair{"green", "T-004"}}) {
    auto receipt = joined->at_key(lane);
    REQUIRE(receipt);
    CHECK(step_field(*receipt, "task") == task);
    CHECK(step_field(*receipt, "outcome") == "completed");
  }
}

TEST_CASE("authored Colours dispatch setup follows both checked replays", "[host][colours][replay]") {
  auto const directory = scratch{};
  auto       manifest  = [](std::string_view name, std::string_view fields) {
    return std::format(R"({{
      "schema_version":2,"name":"{}","version":1,"entry":"main.lua","lua_version":"5.5","engine_version":"lua-5.5-v7",
      "purpose":"A test workflow.","requires":[],"output_contract":{{"required":{{}}}},"needs":[],"pools":{{}},"options":{{}},"steps":[],"gates":[],"effects":{{"writes":[],"never":[]}},"slots":[],"children":[{}],
      "input_contract":{{"schema_version":1,"additional_properties":false,"required":{}}}
    }})",
                       name, name == "reviewed-colours" ? R"("reviewed-worker@1")" : "", fields);
  };
  auto candidate = centurion::host::session_run::submission{
      .root_name_    = "reviewed-colours",
      .root_version_ = 1,
      .bundles_ =
          {
              {.manifest_ = manifest("reviewed-colours", R"({"T-001":"object","T-002":"object"})"), .entry_ = R"lua(
local plan = json.decode(workflow.input())
local result = {}
for _, lane in ipairs({ { "red", "T-001" }, { "blue", "T-002" } }) do
  local receipt = json.decode(workflow.child(lane[1], "reviewed-worker@1", json.encode(plan[lane[2]])))
  if receipt.outcome ~= "completed" then
    return workflow.fail(json.encode({ code = "bad_receipt", lane = lane[1] }))
  end
  result[lane[1]] = receipt.task
end
return workflow.complete(json.encode(result))
)lua"},
              {.manifest_ = manifest(
                   "reviewed-worker",
                   R"({"vendor":"string","mode":"string","fixture":"string","profile":"string","task":"string","task_sha256":"string","deadline_ms":"number"})"),
               .entry_ = R"lua(
return workflow.complete(workflow.activity("task", "centurion.session_run@1", workflow.input()))
)lua"},
          },
      .spec_       = "Write the red note and then the blue note.",
      .acceptance_ = "Return the ordered task receipts and fail on a failed receipt.",
  };
  auto ignored_negative = false;
  auto denied_launch    = false;
  SECTION("the unchanged candidate reaches the configured dispatcher only after its two replay runs") {
  }
  SECTION("a misleading success on a failed receipt cannot configure a dispatcher") {
    ignored_negative     = true;
    auto&      source    = candidate.bundles_.front().entry_;
    auto const assertion = source.find(R"(receipt.outcome ~= "completed")");
    REQUIRE(assertion != std::string::npos);
    source.replace(assertion, std::string_view{R"(receipt.outcome ~= "completed")"}.size(), "false");
  }
  SECTION("a host that declines dispatch retains the preflight without opening a live database") {
    denied_launch = true;
  }

  auto dispatch_setups = 0U;
  auto approved        = std::string{};
  auto launch          = [&](colours::preflight_report const& checked)
      -> std::expected<std::shared_ptr<centurion::capability::declared_capability>, std::string> {
    ++dispatch_setups;
    REQUIRE(std::filesystem::is_regular_file(directory.path() / "positive.db"));
    REQUIRE(std::filesystem::is_regular_file(directory.path() / "negative.db"));
    REQUIRE_FALSE(std::filesystem::exists(directory.path() / "run.db"));
    auto evidence_file = std::ifstream{directory.path() / "preflight.json"};
    REQUIRE(evidence_file.good());
    auto const evidence = json::document::parse(std::string{std::istreambuf_iterator<char>{evidence_file}, {}});
    REQUIRE(evidence.has_value());
    CHECK(step_field(evidence->root(), "profile") == "codex-interactive");
    CHECK(step_field(evidence->root(), "positive_run_id") == checked.positive_run_id_);
    CHECK(step_field(evidence->root(), "negative_run_id") == checked.negative_run_id_);
    CHECK(checked.positive_run_id_ != checked.negative_run_id_);
    CHECK(evidence->at_key("max_tasks")->get<std::uint64_t>().value() == 2);
    approved = checked.candidate_sha256_;
    if (denied_launch) {
      return std::unexpected("native dispatch declined by test");
    }
    return replay::make({
        {.input_sha256_ = std::string{codex_interactive.request_digests_[0]},
         .task_sha256_  = std::string{task_digests[0]},
         .fixture_      = "colours-v1",
         .profile_      = "codex-interactive"},
        {.input_sha256_ = std::string{codex_interactive.request_digests_[1]},
         .task_sha256_  = std::string{task_digests[1]},
         .fixture_      = "colours-v1",
         .profile_      = "codex-interactive"},
    });
  };

  auto const result = colours::run_after_preflight(directory.path(), std::move(candidate), "reviewed-worker",
                                                   colours::scenario::ordered, colours::profile::codex_interactive, launch);
  if (ignored_negative) {
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().contains("negative preflight"));
    CHECK(dispatch_setups == 0);
    CHECK_FALSE(std::filesystem::exists(directory.path() / "run.db"));
    CHECK_FALSE(std::filesystem::exists(directory.path() / "preflight.json"));
  } else if (denied_launch) {
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == "native dispatch declined by test");
    CHECK(dispatch_setups == 1);
    CHECK_FALSE(std::filesystem::exists(directory.path() / "run.db"));
  } else {
    INFO((result ? result->error_json_.value_or("") : result.error()));
    REQUIRE(result.has_value());
    CHECK(result->status_ == centurion::engine::store::run_status::completed);
    CHECK(dispatch_setups == 1);
    for (auto const* filename : {"positive.db.submission", "negative.db.submission", "run.db.submission"}) {
      auto digest_file = std::ifstream{directory.path() / filename / "submission.sha256"};
      REQUIRE(digest_file.good());
      auto digest = std::string{};
      REQUIRE(static_cast<bool>(std::getline(digest_file, digest)));
      CHECK(digest == approved);
    }
  }
}
