/**
 * @file
 * @brief A separate out-of-tree caller: starts the fixture bundle and validates the result over the wire.
 *
 * This is the other half of the independent-consumer acceptance fixture (scenario 2687). It is a
 * genuinely separate process that links exactly one Centurion target, `centurion::client`, and shares
 * nothing with the host: no address space, no store handle, no extension registry, no Lua VM.
 *
 * Every assertion here is falsifiable by removing the behavior it protects. If the runtime composed no
 * consumer extension, the bundle's `lua-5.5-v3` definition has no registered evaluator and the run never
 * completes; if the extension were adapted but unauthorized, the workflow's `workflow.activity` call is
 * refused and the run fails; if the handler ran but its result were discarded, the payload check below
 * fails on content rather than on status alone.
 *
 * Given a fifth argument it also starts the host's provider bundle (task 6603): the fixture vendor edits a
 * registered workspace through `provider.agent.fixture@1`, `filesystem.workspace.read@1` reads back the file
 * it wrote, and `ListRunExecutions` must report exactly the one supervised launch that did it.
 * @see tests/source_consumer/extension_fixture/host_main.cpp
 */
import centurion.client;
import std;

namespace {

/** @brief Exit codes this caller reports; each names exactly one failed assertion. */
enum class exit_code : int {
  ok                     = 0,
  usage                  = 64,
  capability_unprobed    = 65,
  capability_unsupported = 66,
  start_refused          = 67,
  run_never_terminal     = 68,
  run_not_completed      = 69,
  result_absent          = 70,
  result_not_consumer    = 71,
  bundle_mismatch        = 72,
  agent_result_wrong     = 73,
  executions_unlisted    = 74,
  executions_wrong       = 75,
};

constexpr std::string_view subject = "independent-consumer";

/** @brief Start a published bundle and poll it to a terminal state, requiring completion with a result. */
auto run_to_completion(const centurion::client::endpoint& target, const std::string& bundle_name, std::string input_json,
                       std::string request_id) -> std::expected<centurion::client::run_snapshot, exit_code> {
  auto started = centurion::client::start_bundle_run(target, centurion::client::start_bundle_run_input{
                                                                 .bundle_name_           = bundle_name,
                                                                 .bundle_version_        = 0,
                                                                 .use_published_version_ = true,
                                                                 .input_json_            = std::move(input_json),
                                                                 .request_id_            = std::move(request_id),
                                                             });
  if (!started) {
    std::println("consumer client: start_bundle_run {} refused: {}", bundle_name, started.error().message_);
    return std::unexpected(exit_code::start_refused);
  }
  if (started->bundle_.name_ != bundle_name || !started->bundle_.published_) {
    std::println("consumer client: admitted an unexpected bundle {}@{} (published={})", started->bundle_.name_,
                 started->bundle_.version_, started->bundle_.published_);
    return std::unexpected(exit_code::bundle_mismatch);
  }

  const auto                      run_id   = started->run_.run_id_;
  const auto                      deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  centurion::client::run_snapshot observed = started->run_;
  while (std::chrono::steady_clock::now() < deadline && observed.status_ != "RUN_STATUS_COMPLETED" &&
         observed.status_ != "RUN_STATUS_FAILED" && observed.status_ != "RUN_STATUS_CANCELLED" &&
         observed.status_ != "RUN_STATUS_NONDETERMINISTIC") {
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    auto current = centurion::client::get_run(target, run_id);
    if (!current) {
      std::println("consumer client: get_run failed: {}", current.error().message_);
      return std::unexpected(exit_code::run_never_terminal);
    }
    observed = std::move(*current);
  }
  if (observed.status_ != "RUN_STATUS_COMPLETED") {
    std::println("consumer client: run {} ended as {} (error {})", run_id, observed.status_,
                 observed.error_json_.value_or("<none>"));
    return std::unexpected(observed.status_ == "RUN_STATUS_FAILED" || observed.status_ == "RUN_STATUS_CANCELLED"
                               ? exit_code::run_not_completed
                               : exit_code::run_never_terminal);
  }
  if (!observed.result_json_) {
    std::println("consumer client: completed run {} carried no result", run_id);
    return std::unexpected(exit_code::result_absent);
  }
  return observed;
}

/**
 * @brief Run the provider bundle and check both what the vendor left behind and how the launch was recorded.
 *
 * The file content is only in the result because the vendor wrote it inside the registered workspace and the
 * stock read activity found it there; the ledger row proves a supervised provider launch did the writing.
 */
auto check_agent_bundle(const centurion::client::endpoint& target, const std::string& bundle_name) -> exit_code {
  auto observed = run_to_completion(target, bundle_name, "{}", "01930000-0000-7000-8000-0000000000a2");
  if (!observed) {
    return observed.error();
  }
  const auto& result = *observed->result_json_;
  if (result.find(R"("content":"written by the fixture vendor)") == std::string::npos) {
    std::println("consumer client: the workspace read did not return the vendor's file: {}", result);
    return exit_code::agent_result_wrong;
  }
  auto listed =
      centurion::client::list_run_executions(target, centurion::client::list_run_executions_input{.run_id_ = observed->run_id_});
  if (!listed) {
    std::println("consumer client: list_run_executions failed: {}", listed.error().message_);
    return exit_code::executions_unlisted;
  }
  const auto& executions = listed->executions_;
  if (executions.size() != 1U || executions.front().kind_ != "provider_agent" ||
      executions.front().vendor_.value_or("") != "fixture" || executions.front().terminal_class_.value_or("") != "completed" ||
      !executions.front().workspace_id_) {
    std::println("consumer client: run {} recorded {} execution(s); expected one completed fixture provider launch",
                 observed->run_id_, executions.size());
    for (const auto& execution : executions) {
      std::println("  {} kind={} vendor={} terminal={}", execution.execution_id_, execution.kind_,
                   execution.vendor_.value_or("<none>"), execution.terminal_class_.value_or("<running>"));
    }
    return exit_code::executions_wrong;
  }
  std::println("consumer client: run {} read back the vendor's file through one recorded provider launch: {}", observed->run_id_,
               result);
  return exit_code::ok;
}

} // namespace

auto main(int argc, char** argv) -> int {
  if (argc != 4 && argc != 5) {
    std::println("consumer client: usage: <socket> <bundle-name> <expected-principal> [agent-bundle-name]");
    return static_cast<int>(exit_code::usage);
  }
  const std::string socket_path{argv[1]};
  const std::string bundle_name{argv[2]};

  // A Unix caller constructs its endpoint directly; `resolve_endpoint` reads a `client.json` this fixture
  // deliberately does not have, because a library consumer must not need Centurion's own config layout.
  const centurion::client::endpoint target{.target_ = std::format("unix:{}", socket_path), .deadline_ = std::chrono::seconds{20}};

  // Missing adapter support must be reported, never inferred from the proto declaration.
  auto capability = centurion::client::probe_bundle_capability(target);
  if (!capability) {
    std::println("consumer client: capability probe failed: {}", capability.error().message_);
    return static_cast<int>(exit_code::capability_unprobed);
  }
  if (*capability != centurion::client::capability_readiness::ready) {
    std::println("consumer client: the host does not advertise centurion.workflow.bundles");
    return static_cast<int>(exit_code::capability_unsupported);
  }

  auto observed = run_to_completion(target, bundle_name, std::format(R"json({{"subject":"{}"}})json", subject),
                                    "01930000-0000-7000-8000-0000000000a1");
  if (!observed) {
    return static_cast<int>(observed.error());
  }

  // The payload must be the one only the consumer's own handler produces, carrying back the subject this
  // caller supplied. A stock Centurion activity produces neither field.
  const auto& result = *observed->result_json_;
  if (result.find(R"("produced_by":"acme.transform@1")") == std::string::npos ||
      result.find(std::format(R"("subject":"{}")", subject)) == std::string::npos) {
    std::println("consumer client: result did not come from the consumer's contract: {}", result);
    return static_cast<int>(exit_code::result_not_consumer);
  }
  std::println("consumer client: run {} completed with a consumer-produced result: {}", observed->run_id_, result);
  if (argc == 5) {
    return static_cast<int>(check_agent_bundle(target, argv[4]));
  }
  return static_cast<int>(exit_code::ok);
}
