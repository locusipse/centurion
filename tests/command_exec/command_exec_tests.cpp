// @file command_exec_tests.cpp
// @brief The stock command.exec activity (task 6703).
//
// The load-bearing claim is that a CALLER cannot choose the effect class. Two
// descriptors are registered from one implementation, and an entry may only
// run under a contract at least as strict as its own declaration — so picking
// the read descriptor cannot make a reconcilable command look safe to repeat.
// Most of these cases attack that rule from one side or the other.

#include <catch2/catch_test_macros.hpp>

import centurion.activity;
import centurion.async;
import centurion.command_exec;
import centurion.extension;
import centurion.exec;
import centurion.store;
import std;

namespace {

using centurion::command_exec::admits;
using centurion::command_exec::build_request;
using centurion::command_exec::descriptor_effect;
using centurion::command_exec::descriptor_kind;
using centurion::command_exec::descriptor_type;
using centurion::command_exec::handler_settings;
using centurion::command_exec::invocation;
using centurion::command_exec::parse_invocation;
using centurion::command_exec::registration;
using centurion::command_exec::result_json;
using centurion::exec::policy_effect;

class scratch_directory {
  std::filesystem::path _root;

public:
  scratch_directory()
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-cmdexec-{}", std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root);
  }
  ~scratch_directory() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }
  scratch_directory(const scratch_directory&)                    = delete;
  auto operator=(const scratch_directory&) -> scratch_directory& = delete;

  [[nodiscard]] auto path() const -> const std::filesystem::path& {
    return _root;
  }
};

/** @brief A policy granting one entry per effect class, all pointing at /bin/echo. */
auto policy_with_every_effect() -> centurion::exec::command_policy {
  auto parsed = centurion::exec::parse_command_policy(R"json({
    "entries": [
      {"name": "pure.entry",         "binary": "/bin/echo", "verb": ["p"], "effect": "pure",         "workspace_cwd": false},
      {"name": "idempotent.entry",   "binary": "/bin/echo", "verb": ["i"], "effect": "idempotent",   "workspace_cwd": false},
      {"name": "reconcilable.entry", "binary": "/bin/echo", "verb": ["r"], "effect": "reconcilable", "workspace_cwd": false},
      {"name": "at_most_once.entry", "binary": "/bin/echo", "verb": ["a"], "effect": "at_most_once", "workspace_cwd": false},
      {"name": "unsafe.entry",       "binary": "/bin/echo", "verb": ["u"], "effect": "unsafe",       "workspace_cwd": false},
      {"name": "in.workspace",       "binary": "/bin/pwd",  "verb": [],    "effect": "idempotent",   "workspace_cwd": true}
    ]
  })json");
  REQUIRE(parsed.has_value());
  return std::move(*parsed);
}

auto settings_in(const scratch_directory& scratch) -> handler_settings {
  return handler_settings{.policy_           = policy_with_every_effect(),
                          .daemon_directory_ = scratch.path(),
                          .deadline_         = std::chrono::seconds{15},
                          .output_limit_     = 1U << 16U};
}

} // namespace

TEST_CASE("a caller cannot make a command look safer than its entry declares", "[command_exec][6703]") {
  // The rule the two descriptors exist to enforce. Running a `reconcilable`
  // entry under the `idempotent` contract would tell the runtime that
  // repeating it is safe, and the runtime would then retry a command whose
  // repetition needs a reconciler.
  CHECK_FALSE(admits(descriptor_kind::read, policy_effect::reconcilable));
  CHECK(admits(descriptor_kind::write, policy_effect::reconcilable));

  SECTION("a stricter contract than the entry needs is allowed") {
    // It only gives up automatic retries, which costs throughput rather than
    // correctness — so the rule is deliberately one-directional.
    CHECK(admits(descriptor_kind::read, policy_effect::pure));
    CHECK(admits(descriptor_kind::read, policy_effect::idempotent));
    CHECK(admits(descriptor_kind::write, policy_effect::pure));
    CHECK(admits(descriptor_kind::write, policy_effect::idempotent));
  }

  SECTION("neither descriptor admits an entry it implements no recovery for") {
    // `at_most_once` and `unsafe` have no stock recovery contract. Admitting
    // one under `reconcilable` would promise a reconciler that does not exist.
    for (const auto effect : {policy_effect::at_most_once, policy_effect::unsafe}) {
      CHECK_FALSE(admits(descriptor_kind::read, effect));
      CHECK_FALSE(admits(descriptor_kind::write, effect));
    }
  }
}

TEST_CASE("the two descriptors differ only in the contract they promise", "[command_exec][6703]") {
  CHECK(descriptor_type(descriptor_kind::read) == "command.exec.read");
  CHECK(descriptor_type(descriptor_kind::write) == "command.exec.write");
  CHECK(descriptor_effect(descriptor_kind::read) == centurion::store::activity_effect::idempotent);
  CHECK(descriptor_effect(descriptor_kind::write) == centurion::store::activity_effect::reconcilable);

  SECTION("and both register from one implementation") {
    const scratch_directory scratch;
    auto                    read  = registration(descriptor_kind::read, settings_in(scratch));
    auto                    write = registration(descriptor_kind::write, settings_in(scratch));
    CHECK(read.activity_type_ == "command.exec.read");
    CHECK(write.activity_type_ == "command.exec.write");
    CHECK(read.effect_ == centurion::store::activity_effect::idempotent);
    CHECK(write.effect_ == centurion::store::activity_effect::reconcilable);
    CHECK(read.handler_ != nullptr);
    CHECK(write.handler_ != nullptr);
  }
}

TEST_CASE("a refused entry names the reason without leaking a host path", "[command_exec][6703]") {
  const scratch_directory scratch;
  const auto              settings = settings_in(scratch);

  auto ungranted = build_request(descriptor_kind::read, settings,
                                 invocation{.entry_name_ = "not.in.policy", .arguments_ = {}, .workspace_root_ = std::nullopt});
  REQUIRE_FALSE(ungranted.has_value());
  CHECK(ungranted.error().contains("not.in.policy"));

  auto too_lax =
      build_request(descriptor_kind::read, settings,
                    invocation{.entry_name_ = "reconcilable.entry", .arguments_ = {}, .workspace_root_ = std::nullopt});
  REQUIRE_FALSE(too_lax.has_value());
  CHECK(too_lax.error().contains("reconcilable"));
  CHECK(too_lax.error().contains("command.exec.read"));

  auto never = build_request(descriptor_kind::write, settings,
                             invocation{.entry_name_ = "unsafe.entry", .arguments_ = {}, .workspace_root_ = std::nullopt});
  REQUIRE_FALSE(never.has_value());
}

TEST_CASE("the caller's arguments follow the verb path and never replace it", "[command_exec][6703]") {
  // The reason the verb path is fixed by the entry: an entry for `task show`
  // must not be turnable into `task delete` by a caller.
  const scratch_directory scratch;
  auto                    built = build_request(
      descriptor_kind::read, settings_in(scratch),
      invocation{.entry_name_ = "idempotent.entry", .arguments_ = {"--force", "x"}, .workspace_root_ = std::nullopt});
  REQUIRE(built.has_value());

  REQUIRE(built->arguments_.size() == 3U);
  CHECK(built->arguments_[0] == "i"); // the entry's verb, first
  CHECK(built->arguments_[1] == "--force");
  CHECK(built->arguments_[2] == "x");
  CHECK(built->executable_ == std::filesystem::path("/bin/echo"));
}

TEST_CASE("an entry that runs in the workspace requires one", "[command_exec][6703]") {
  // Defaulting to somewhere else would run a workspace command against the
  // wrong tree, which is worse than refusing.
  const scratch_directory scratch;
  const auto              settings = settings_in(scratch);

  auto without = build_request(descriptor_kind::read, settings,
                               invocation{.entry_name_ = "in.workspace", .arguments_ = {}, .workspace_root_ = std::nullopt});
  REQUIRE_FALSE(without.has_value());
  CHECK(without.error().contains("workspace"));

  const auto tree = scratch.path() / "tree";
  std::filesystem::create_directories(tree);
  auto with = build_request(descriptor_kind::read, settings,
                            invocation{.entry_name_ = "in.workspace", .arguments_ = {}, .workspace_root_ = tree});
  REQUIRE(with.has_value());
  CHECK(with->working_directory_ == tree);

  SECTION("an entry that does not ask for the workspace ignores one") {
    auto elsewhere = build_request(descriptor_kind::read, settings,
                                   invocation{.entry_name_ = "idempotent.entry", .arguments_ = {}, .workspace_root_ = tree});
    REQUIRE(elsewhere.has_value());
    CHECK(elsewhere->working_directory_ != tree);
  }
}

TEST_CASE("the invocation format is closed", "[command_exec][6703]") {
  // Same reason the policy is: a misspelled `arguments` would otherwise run
  // the command with none, silently.
  auto misspelled = parse_invocation(R"json({"entry": "e", "argument": ["x"]})json");
  REQUIRE_FALSE(misspelled.has_value());
  CHECK(misspelled.error().contains("unknown key"));

  CHECK_FALSE(parse_invocation(R"json({})json").has_value());
  CHECK_FALSE(parse_invocation(R"json({"entry": ""})json").has_value());
  CHECK_FALSE(parse_invocation(R"json({"entry": 7})json").has_value());
  CHECK_FALSE(parse_invocation(R"json({"entry": "e", "arguments": "x"})json").has_value());
  CHECK_FALSE(parse_invocation(R"json({"entry": "e", "arguments": [1]})json").has_value());
  CHECK_FALSE(parse_invocation(R"json({"entry": "e", "workspace_root": ""})json").has_value());
  CHECK_FALSE(parse_invocation("not json").has_value());

  SECTION("and arguments are optional") {
    auto minimal = parse_invocation(R"json({"entry": "e"})json");
    REQUIRE(minimal.has_value());
    CHECK(minimal->entry_name_ == "e");
    CHECK(minimal->arguments_.empty());
    CHECK_FALSE(minimal->workspace_root_.has_value());
  }
}

TEST_CASE("the result carries what the command did, encoded", "[command_exec][6703]") {
  centurion::exec::command_outcome outcome;
  outcome.disposition_      = centurion::exec::disposition::exited;
  outcome.exit_status_      = 3;
  outcome.standard_output_  = "hello\n";
  outcome.standard_error_   = "warned\n";
  outcome.duration_         = std::chrono::milliseconds{42};
  outcome.output_truncated_ = true;

  const auto rendered = result_json(outcome);
  INFO(rendered);
  CHECK(rendered.contains("\"exit_status\":3"));
  CHECK(rendered.contains("\"duration_ms\":42"));
  CHECK(rendered.contains("hello"));
  CHECK(rendered.contains("warned"));
  CHECK(rendered.contains("\"standard_output_truncated\":true"));
  CHECK(rendered.contains("\"standard_error_truncated\":false"));
  CHECK(rendered.contains("\"disposition\":\"exited\""));

  SECTION("invalid output is encoded, never dropped") {
    // The result must satisfy `result_json`'s json_valid CHECK however the
    // command behaved, and say whether the text is faithful or repaired.
    centurion::exec::command_outcome noisy;
    noisy.standard_output_ = std::string("ok\xff\xfe"
                                         "bad");
    const auto repaired    = result_json(noisy);
    INFO(repaired);
    CHECK(repaired.contains("\"standard_output_encoding\":\"lossy_utf8\""));
    CHECK(repaired.contains("\"standard_error_encoding\":\"utf8\""));
  }

  SECTION("keys ascend, so two runs are comparable") {
    std::vector<std::string> keys;
    for (std::size_t offset = 0U; (offset = rendered.find('"', offset)) != std::string::npos;) {
      const auto end = rendered.find('"', offset + 1U);
      if (end == std::string::npos) {
        break;
      }
      if (end + 1U < rendered.size() && rendered[end + 1U] == ':') {
        keys.push_back(rendered.substr(offset + 1U, end - offset - 1U));
      }
      offset = end + 1U;
    }
    REQUIRE(keys.size() >= 8U);
    CHECK(std::ranges::is_sorted(keys));
  }
}

TEST_CASE("a built request really runs under the supervisor", "[command_exec][6703]") {
  // The translation is only worth anything if the request it produces is one
  // the supervisor accepts, so this drives a real child rather than inspecting
  // the struct.
  const scratch_directory scratch;
  auto                    built =
      build_request(descriptor_kind::read, settings_in(scratch),
                    invocation{.entry_name_ = "idempotent.entry", .arguments_ = {"world"}, .workspace_root_ = std::nullopt});
  REQUIRE(built.has_value());

  auto outcome = centurion::exec::run(*built);
  INFO((outcome.has_value() ? std::string{} : outcome.error().message_));
  REQUIRE(outcome.has_value());
  // The entry's verb followed by the caller's argument, literally.
  CHECK(outcome->standard_output_ == "i world\n");
  CHECK(outcome->exit_status_ == 0);

  const auto rendered = result_json(*outcome);
  CHECK(rendered.contains("i world"));
}

TEST_CASE("an entry naming a binary that is gone is refused, not attempted", "[command_exec][6703]") {
  const scratch_directory scratch;
  auto                    policy = centurion::exec::parse_command_policy(R"json({
    "entries": [
      {"name": "missing", "binary": "/definitely/not/here", "verb": [], "effect": "pure", "workspace_cwd": false}
    ]
  })json");
  REQUIRE(policy.has_value());

  handler_settings settings{.policy_           = std::move(*policy),
                            .daemon_directory_ = scratch.path(),
                            .deadline_         = std::chrono::seconds{5},
                            .output_limit_     = 1024};

  auto refused = build_request(descriptor_kind::read, settings,
                               invocation{.entry_name_ = "missing", .arguments_ = {}, .workspace_root_ = std::nullopt});
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().contains("does not exist"));
}

namespace {

/** @brief A claimed activity carrying `input_json`, enough to drive a handler directly. */
auto offload_context(std::string input_json) -> centurion::activity::activity_context {
  const auto at = centurion::store::timestamp(std::chrono::milliseconds(1'770'000'000'000));
  return centurion::activity::activity_context{
      .claim_        = centurion::store::activity_claim{.activity_ =
                                                            centurion::store::activity{
                                                                .id_              = "019b0000-0000-7000-8000-000000000001",
                                                                .run_id_          = "019b0000-0000-7000-8000-000000000002",
                                                                .command_key_     = "offload",
                                                                .activity_type_   = "command.exec.write@1",
                                                                .effect_          = centurion::store::activity_effect::reconcilable,
                                                                .idempotency_key_ = std::nullopt,
                                                                .reconciliation_policy_json_ = "{}",
                                                                .late_result_policy_json_    = "{}",
                                                                .status_                  = centurion::store::activity_status::running,
                                                                .input_json_              = std::move(input_json),
                                                                .input_sha256_            = "0",
                                                                .result_json_             = std::nullopt,
                                                                .error_json_              = std::nullopt,
                                                                .retry_policy_json_       = "{}",
                                                                .timeout_at_              = std::nullopt,
                                                                .next_attempt_at_         = std::nullopt,
                                                                .lease_owner_             = "worker-1",
                                                                .lease_expires_at_        = at,
                                                                .heartbeat_at_            = std::nullopt,
                                                                .lease_generation_        = 1,
                                                                .cancellation_generation_ = 1,
                                                                .attempt_count_           = 1,
                                                                .created_at_              = at,
                                                                .started_at_              = at,
                                                                .completed_at_            = std::nullopt,
                                                                .contract_id_             = std::nullopt,
                                                            },
                                                        .attempt_ =
                                                            centurion::store::activity_attempt{
                                                                .id_               = "019b0000-0000-7000-8000-000000000003",
                                                                .activity_id_      = "019b0000-0000-7000-8000-000000000001",
                                                                .ordinal_          = 1,
                                                                .worker_id_        = "worker-1",
                                                                .lease_generation_ = 1,
                                                                .dispatch_         = centurion::store::dispatch_state::dispatched,
                                                                .status_           = centurion::store::attempt_status::running,
                                                                .error_class_      = std::nullopt,
                                                                .error_message_    = std::nullopt,
                                                                .retry_after_at_   = std::nullopt,
                                                                .started_at_       = at,
                                                                .heartbeat_at_     = std::nullopt,
                                                                .completed_at_     = std::nullopt,
                                                            },
                                                        .reservation_ = std::nullopt},
      .cancellation_ = std::stop_token(),
  };
}

auto run_to_completion(centurion::extension::activity_handler& handler, centurion::async::task_scope& owned,
                       centurion::activity::activity_context context, std::shared_ptr<std::atomic_bool> done)
    -> centurion::async::task<void> {
  auto result = co_await handler.execute(owned, std::move(context));
  static_cast<void>(result);
  done->store(true, std::memory_order_release);
}

} // namespace

TEST_CASE("a supervised command does not hold the executor's thread", "[command_exec][offload]") {
  // The runtime binds extension handlers to a thread_executor: ONE thread that
  // also evaluates workflows and dispatches every other activity. A handler
  // that supervises its command inline freezes all of that for as long as the
  // command runs. Work posted while a two-second command runs must not wait
  // for it.
  auto policy = centurion::exec::parse_command_policy(R"json({"entries": [
      {"name": "sleep.two", "binary": "/bin/sleep", "verb": ["2"], "effect": "reconcilable", "workspace_cwd": false}]})json");
  REQUIRE(policy.has_value());
  auto handler = centurion::command_exec::extension_factory(
      centurion::command_exec::descriptor_kind::write,
      centurion::command_exec::handler_settings{.policy_           = std::move(*policy),
                                                .daemon_directory_ = std::filesystem::temp_directory_path(),
                                                .deadline_         = std::chrono::seconds{20},
                                                .output_limit_     = 1U << 16U})();

  centurion::async::thread_executor executor;
  centurion::async::task_scope      scope(executor);
  centurion::async::task_scope      owned(executor);
  auto                              done = std::make_shared<std::atomic_bool>(false);
  REQUIRE(scope.spawn(run_to_completion(*handler, owned, offload_context(R"json({"entry":"sleep.two"})json"), done)));

  std::this_thread::sleep_for(std::chrono::milliseconds{300});
  std::promise<std::chrono::steady_clock::time_point> ran;
  const auto                                          posted_at = std::chrono::steady_clock::now();
  executor.post([&ran] { ran.set_value(std::chrono::steady_clock::now()); });
  auto served = ran.get_future();
  REQUIRE(served.wait_for(std::chrono::seconds{10}) == std::future_status::ready);
  const auto waited = served.get() - posted_at;
  INFO(std::chrono::duration_cast<std::chrono::milliseconds>(waited).count() << "ms");
  CHECK(waited < std::chrono::milliseconds{500});

  CHECK(scope.join().failures_.empty());
  CHECK(owned.join().failures_.empty());
  CHECK(done->load(std::memory_order_acquire));
}

TEST_CASE("command.exec@2 names a registered workspace, and each version accepts only its own key", "[command_exec][6937]") {
  // Decision 1155: v2 takes a workspace id to resolve and lease; v1 keeps its
  // path. Each input stays closed, so neither key is silently ignored by the
  // other version.
  auto v2 = centurion::command_exec::parse_invocation(
      R"json({"entry":"planar.read","workspace":"019a0000-0000-7000-8000-000000000001"})json", 2);
  REQUIRE(v2.has_value());
  CHECK(v2->workspace_id_ == std::optional<std::string>{"019a0000-0000-7000-8000-000000000001"});
  CHECK_FALSE(v2->workspace_root_.has_value());

  CHECK_FALSE(
      centurion::command_exec::parse_invocation(R"json({"entry":"planar.read","workspace_root":"/w"})json", 2).has_value());
  CHECK_FALSE(centurion::command_exec::parse_invocation(
                  R"json({"entry":"planar.read","workspace":"019a0000-0000-7000-8000-000000000001"})json", 1)
                  .has_value());
  CHECK_FALSE(centurion::command_exec::parse_invocation(R"json({"entry":"planar.read","workspace":""})json", 2).has_value());
  CHECK(centurion::command_exec::parse_invocation(R"json({"entry":"planar.read","workspace_root":"/w"})json").has_value());

  // Two contracts, not one: a workflow pinned to @1 resolves the same bytes it always did.
  const auto first  = centurion::command_exec::descriptor(centurion::command_exec::descriptor_kind::read, 1);
  const auto second = centurion::command_exec::descriptor(centurion::command_exec::descriptor_kind::read, 2);
  CHECK(first.qualified_name() == "command.exec.read@1");
  CHECK(second.qualified_name() == "command.exec.read@2");
  CHECK(first.input_schema_digest_ != second.input_schema_digest_);
  CHECK(first.result_schema_digest_ == second.result_schema_digest_);
  CHECK(first.effect_ == second.effect_);
}
