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
};

constexpr std::string_view subject = "independent-consumer";

} // namespace

auto main(int argc, char** argv) -> int {
  if (argc != 4) {
    std::println("consumer client: usage: <socket> <bundle-name> <expected-principal>");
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

  auto started =
      centurion::client::start_bundle_run(target, centurion::client::start_bundle_run_input{
                                                      .bundle_name_           = bundle_name,
                                                      .bundle_version_        = 0,
                                                      .use_published_version_ = true,
                                                      .input_json_ = std::format(R"json({{"subject":"{}"}})json", subject),
                                                      .request_id_ = std::string("01930000-0000-7000-8000-0000000000a1"),
                                                  });
  if (!started) {
    std::println("consumer client: start_bundle_run refused: {}", started.error().message_);
    return static_cast<int>(exit_code::start_refused);
  }
  if (started->bundle_.name_ != bundle_name || !started->bundle_.published_) {
    std::println("consumer client: admitted an unexpected bundle {}@{} (published={})", started->bundle_.name_,
                 started->bundle_.version_, started->bundle_.published_);
    return static_cast<int>(exit_code::bundle_mismatch);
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
      return static_cast<int>(exit_code::run_never_terminal);
    }
    observed = std::move(*current);
  }
  if (observed.status_ != "RUN_STATUS_COMPLETED") {
    std::println("consumer client: run {} ended as {} (error {})", run_id, observed.status_,
                 observed.error_json_.value_or("<none>"));
    return static_cast<int>(observed.status_ == "RUN_STATUS_FAILED" || observed.status_ == "RUN_STATUS_CANCELLED"
                                ? exit_code::run_not_completed
                                : exit_code::run_never_terminal);
  }
  if (!observed.result_json_) {
    std::println("consumer client: completed run {} carried no result", run_id);
    return static_cast<int>(exit_code::result_absent);
  }

  // The payload must be the one only the consumer's own handler produces, carrying back the subject this
  // caller supplied. A stock Centurion activity produces neither field.
  const auto& result = *observed.result_json_;
  if (result.find(R"("produced_by":"acme.transform@1")") == std::string::npos ||
      result.find(std::format(R"("subject":"{}")", subject)) == std::string::npos) {
    std::println("consumer client: result did not come from the consumer's contract: {}", result);
    return static_cast<int>(exit_code::result_not_consumer);
  }
  std::println("consumer client: run {} completed with a consumer-produced result: {}", run_id, result);
  return static_cast<int>(exit_code::ok);
}
