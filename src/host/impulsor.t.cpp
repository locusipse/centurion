// The Centurion host exercises its pinned Impulsor library through a granted test capability.
#ifdef CENTURION_IMPULSOR_SESSION
#include <catch2/catch_test_macros.hpp>

import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.transport;
import centurion.engine.workflow;
import centurion.host;
import centurion.capabilities.session_turn;
import impulsor.session;
import impulsor.session.local;
import impulsor.session.recording;
import std;

namespace {

namespace act     = centurion::engine::activity;
namespace cap     = centurion::engine::capability;
namespace ext     = centurion::engine::extension;
namespace json    = centurion::engine::json;
namespace rt      = centurion::engine::runtime;
namespace st      = centurion::engine::store;
namespace session = impulsor::session;
namespace turn    = centurion::capabilities::session_turn;
using namespace std::chrono_literals;

constexpr auto capability_name = "test.session_fixture";
constexpr auto receipt_file    = "session.cast";
constexpr auto fixture_text    = "centurion-session: literal;$fixture";
constexpr auto fixture_input   = R"({"fixture":"printf"})";
constexpr auto fixture_schema  = R"({"type":"object","required":["fixture"],"properties":{"fixture":{"type":"string"}}})";
constexpr auto receipt_schema  = R"({"type":"object","required":["outcome","exit_code","recording","sha256"],)"
                                 R"("properties":{"outcome":{"type":"string"},"exit_code":{"type":"integer"},)"
                                 R"("recording":{"type":"string"},"sha256":{"type":"string"}}})";

auto field(json::value value, std::string_view name) -> std::optional<std::string> {
  auto result = value.at_key(name).and_then([](json::value item) { return item.get<std::string>(); });
  return result ? std::optional{std::move(*result)} : std::nullopt;
}

auto read_cast(std::filesystem::path const& path) -> std::string {
  auto file = std::ifstream{path, std::ios::binary};
  return {std::istreambuf_iterator<char>{file}, {}};
}

class scratch_directory {
  std::filesystem::path _path;

public:
  scratch_directory()
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-session-{}", centurion::engine::crypto::random_hex_token())) {
    REQUIRE(std::filesystem::create_directory(_path));
    auto failure = std::error_code{};
    std::filesystem::permissions(_path, std::filesystem::perms::owner_all, failure);
    if (failure) {
      auto ignored = std::error_code{};
      std::filesystem::remove(_path, ignored);
    }
    INFO(failure.message());
    REQUIRE_FALSE(failure);
  }
  ~scratch_directory() {
    auto ignored = std::error_code{};
    std::filesystem::remove_all(_path, ignored);
  }
  scratch_directory(scratch_directory const&)                    = delete;
  auto operator=(scratch_directory const&) -> scratch_directory& = delete;

  auto path() const -> std::filesystem::path const& {
    return _path;
  }
};

auto refused(std::string code, std::string message) -> std::unexpected<cap::capability_failure> {
  return std::unexpected(cap::capability_failure{.code_ = std::move(code), .message_ = std::move(message), .retryable_ = false});
}

// The fixture chooses the executable and arguments. The workflow supplies only the grant-checked fixture name.
class session_fixture final : public cap::capability {
  std::filesystem::path      _scratch;
  bool                       _retry;
  bool                       _metadata;
  unsigned                   _invocations{};
  cap::capability_descriptor _descriptor{.name_                 = capability_name,
                                         .version_              = 1,
                                         .input_schema_digest_  = centurion::engine::crypto::sha256_hex(fixture_schema),
                                         .output_schema_digest_ = centurion::engine::crypto::sha256_hex(receipt_schema),
                                         .limits_schema_digest_ = centurion::engine::crypto::sha256_hex(fixture_schema),
                                         .default_              = cap::call_default::once,
                                         .implementation_       = "fixture-impulsor"};

public:
  explicit session_fixture(std::filesystem::path scratch, bool retry = false, bool metadata = false)
      : _scratch(std::move(scratch)), _retry(retry), _metadata(metadata) {
    if (retry)
      _descriptor.default_ = cap::call_default::run_again;
  }

  auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  auto call(cap::capability_context context, json::value input, json::value limits)
      -> centurion::engine::async::task<cap::call_outcome> override {
    if (field(input, "fixture") != "printf" || field(limits, "fixture") != "printf") {
      co_return refused("fixture_not_allowed", "the grant does not allow the requested fixture");
    }
    auto const bound    = std::chrono::steady_clock::now() + 5s;
    auto const deadline = std::min(bound, context.deadline_.value_or(bound));
    auto       terminal = session::local::local_host{};
    auto const group    = terminal.open_group("Centurion fixture", _scratch);
    if (!group) {
      co_return refused("fixture_group", group.error().message_);
    }
    auto const name    = _retry ? std::format("{}.{}.{}.cast", context.run_id_, context.attempt_id_, context.position_)
                                : std::string{receipt_file};
    auto const cast    = _scratch / name;
    auto       command = std::vector<std::string>{"/usr/bin/printf", "%s\n", fixture_text};
    if (_retry) {
      auto const first = ++_invocations == 1;
      command          = {"/bin/sh", "-c",
                          first ? "echo 'Checking build output'; sleep 0.4; echo 'Missing report' >&2; exit 1"
                                : "echo 'Checking build output'; sleep 0.4; echo 'Report ready'"};
    }
    if (_retry && !_metadata && std::getenv("CENTURION_OUTPUT_LIVE_FIXTURE")) {
      command.back().replace(command.back().find("sleep 0.4"), 9, "sleep 2.5");
    }
    if (_retry && !_metadata) {
      command.insert(command.begin(), {"/usr/bin/python3", CENTURION_OUTPUT_PUBLISHER, "--directory", _scratch.string(), "--run",
                                       context.run_id_, "--activity", context.activity_id_, "--attempt", context.attempt_id_,
                                       "--position", std::to_string(context.position_), "--allow-line", "Checking build output",
                                       "--allow-line", "Missing report", "--allow-line", "Report ready", "--"});
    }
    auto const spawned = terminal.spawn(
        {.group_id_         = group->group_id_,
         .label_            = "printf",
         .cwd_              = _scratch,
         .command_          = {},
         .env_              = {},
         .size_             = session::size{.cols_ = 60, .rows_ = 12},
         .recording_path_   = cast,
         .argv_             = std::move(command),
         .recording_policy_ = _metadata ? std::optional{session::recording_policy{.max_bytes_ = 4096}} : std::nullopt});
    if (!spawned) {
      co_return refused("fixture_spawn", spawned.error().error_.message_);
    }

    auto const& id   = spawned->session_id_;
    auto        exit = terminal.exit_status_of(id);
    while (exit && !*exit) {
      if (context.cancellation_.stop_requested() || std::chrono::steady_clock::now() >= deadline) {
        co_return refused("fixture_timeout", "the synthetic process did not exit before the deadline");
      }
      std::this_thread::sleep_for(5ms);
      exit = terminal.exit_status_of(id);
    }
    if (!exit || !(**exit).code_ || !terminal.recording_status(id)) {
      co_return refused("fixture_incomplete", "the synthetic process exited without a completed recording");
    }
    auto const digest  = centurion::engine::crypto::sha256_hex(read_cast(cast));
    auto const receipt = json::writer{}
                             .begin_object()
                             .key("outcome")
                             .value("exited")
                             .key("exit_code")
                             .value(*(**exit).code_)
                             .key("recording")
                             .value(name)
                             .key("sha256")
                             .value(digest)
                             .end_object()
                             .finish();
    if (!receipt) {
      co_return refused("fixture_result", "could not build the synthetic receipt");
    }
    auto value    = json::document::parse(*receipt);
    auto recorded = json::document::parse(*receipt);
    if (!value || !recorded) {
      co_return refused("fixture_result", "could not parse the synthetic receipt");
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
  }
};

auto activity_failure(std::string code, std::string message) -> act::execution_result {
  return {.status_        = act::execution_status::failed,
          .result_json_   = std::nullopt,
          .error_class_   = std::move(code),
          .error_message_ = std::move(message),
          .error_json_    = std::nullopt,
          .retry_after_   = std::nullopt};
}

class capture_fixture final : public ext::activity_handler {
  rt::runtime*& _runtime;

public:
  explicit capture_fixture(rt::runtime*& runtime) : _runtime(runtime) {
  }

  auto execute(centurion::engine::async::task_scope& /*owned_work*/, act::activity_context context)
      -> centurion::engine::async::task<act::execution_result> override {
    auto calls = _runtime->attempt_calls_for(context.claim_, context.cancellation_);
    auto input = json::document::parse(context.claim_.activity_.input_json_);
    if (!calls || !input) {
      co_return activity_failure("fixture_input", "could not open the capability call");
    }
    auto result = co_await calls->call(capability_name, input->root(), {.fresh_ = context.claim_.attempt_.ordinal_ > 1});
    if (!result) {
      co_return activity_failure(result.error().code_, result.error().message_);
    }
    auto exit = result->value_.at_key("exit_code").and_then([](json::value item) { return item.get<std::int64_t>(); });
    if (exit && *exit != 0) {
      auto failure         = activity_failure("process_exit", "the fixture exited nonzero");
      failure.error_json_  = R"({"code":"process_exit","retryable":true})";
      failure.retry_after_ = 10ms;
      co_return failure;
    }
    auto payload = json::minify(result->value_.root());
    if (!payload) {
      co_return activity_failure("fixture_result", "could not serialize the synthetic receipt");
    }
    co_return act::execution_result{.status_        = act::execution_status::succeeded,
                                    .result_json_   = std::move(*payload),
                                    .error_class_   = {},
                                    .error_message_ = {},
                                    .error_json_    = std::nullopt,
                                    .retry_after_   = std::nullopt};
  }
};

} // namespace

TEST_CASE("Centurion calls a granted Impulsor fixture and records its terminal receipt", "[host][impulsor]") {
  auto const scratch    = scratch_directory{};
  auto       executor   = centurion::engine::async::thread_executor{};
  auto       extensions = centurion::host::make_extensions(executor);
  REQUIRE(extensions.has_value());

  bool retry    = false;
  bool metadata = false;
  auto limits   = std::string{};
  SECTION("a grant names the requested fixture") {
    limits = fixture_input;
  }
  SECTION("a grant names a different fixture") {
    limits = R"({"fixture":"another"})";
  }
  SECTION("a session fails once then succeeds") {
    retry  = true;
    limits = fixture_input;
  }
  SECTION("only metadata is retained for a retried session") {
    retry    = true;
    metadata = true;
    limits   = fixture_input;
  }
  auto directory = scratch.path();
  if (auto const* destination = std::getenv("CENTURION_PLAYBACK_FIXTURE"); retry && destination != nullptr) {
    directory = std::filesystem::path{destination} / (metadata ? "metadata" : "full");
    REQUIRE(std::filesystem::create_directory(directory));
  }
  auto*      runtime = static_cast<rt::runtime*>(nullptr);
  auto const descriptor =
      ext::activity_descriptor{.namespace_            = "test",
                               .name_                 = "session_capture",
                               .contract_version_     = 1,
                               .input_schema_digest_  = centurion::engine::crypto::sha256_hex(fixture_schema),
                               .result_schema_digest_ = centurion::engine::crypto::sha256_hex(receipt_schema),
                               .result_nullable_      = false,
                               .effect_ = retry ? st::activity_effect::idempotent : st::activity_effect::at_most_once,
                               .required_capabilities_   = {capability_name},
                               .max_concurrent_attempts_ = 1};
  REQUIRE((*extensions)
              ->register_extension(
                  descriptor, [&runtime] { return std::make_unique<capture_fixture>(runtime); }, executor)
              .has_value());
  REQUIRE((*extensions)->authorize(descriptor.qualified_name(), {capability_name}).has_value());

  auto options          = centurion::host::runtime_options(directory / "centurion.db", *extensions);
  options.capabilities_ = {std::make_shared<session_fixture>(directory, retry, metadata)};
  auto host             = rt::runtime::open(options);
  REQUIRE(host.has_value());
  runtime = &*host;
  REQUIRE(host->recover().has_value());

  namespace transport = centurion::engine::transport;
  std::optional<transport::daemon_lock> lock;
  std::optional<transport::server>      viewer;
  if (retry && !metadata && std::getenv("CENTURION_OUTPUT_LIVE_FIXTURE")) {
    auto acquired = transport::daemon_lock::acquire(directory / "centurion.db");
    REQUIRE(acquired);
    lock.emplace(std::move(*acquired));
    auto serving = transport::server::start(*host, *lock, {.socket_ = directory / "output.sock", .read_only_ = true});
    REQUIRE(serving);
    viewer.emplace(std::move(*serving));
  }
  auto const allowed = limits == fixture_input;
  auto const started = rt::start_script_run(
      *host, rt::script_start{.source_         = retry ? R"lua(
return workflow.complete(workflow.activity("capture", "test.session_capture@1", '{"fixture":"printf"}',
  {retry={max_attempts=2,initial_ms=10,jitter=false}}))
)lua"
                                                       : R"lua(
return workflow.complete(workflow.activity("capture", "test.session_capture@1", '{"fixture":"printf"}'))
)lua",
                              .name_           = "impulsor-fixture",
                              .engine_version_ = retry ? "lua-5.5-v7" : "lua-5.5-v5",
                              .principal_      = "local",
                              .request_key_    = host->new_identifier(),
                              .grants_         = {{.capability_ = capability_name, .limits_json_ = std::move(limits)}},
                              .effects_ = {.capture_ = metadata ? st::effect_capture::metadata : st::effect_capture::full}});
  REQUIRE(started.has_value());
  auto const settled = host->run_until_settled(started->id_, 15s);
  REQUIRE(settled.has_value());
  REQUIRE(settled->outcome_ == centurion::engine::scheduler::wait_outcome::settled);
  REQUIRE(settled->run_.has_value());
  auto const& run = *settled->run_;
  INFO(run.error_json_.value_or(""));
  auto const cast  = scratch.path() / receipt_file;
  auto const calls = host->effects().calls(run.id_);
  REQUIRE(calls.has_value());
  if (retry) {
    REQUIRE(run.status_ == st::run_status::completed);
    REQUIRE(calls->size() == 2);
    CHECK(calls->front().activity_id_ == calls->back().activity_id_);
    CHECK(calls->front().attempt_id_ != calls->back().attempt_id_);
    for (auto const& item : *calls) {
      auto const path   = directory / std::format("{}.{}.{}.cast", run.id_, item.attempt_id_, item.position_);
      auto       screen = session::recording::replay(path);
      REQUIRE(screen);
      if (metadata) {
        CHECK(screen->text_.empty());
      } else
        CHECK(screen->text_.contains(item.id_ == calls->front().id_ ? "Missing report" : "Report ready"));
      CHECK(item.output_json_.has_value() == !metadata);
    }
    return;
  }
  REQUIRE(calls->size() == 1);
  auto const& call = calls->front();
  if (!allowed) {
    CHECK(run.status_ == st::run_status::failed);
    CHECK(call.state_ == st::call_state::failed);
    REQUIRE(call.failure_json_.has_value());
    auto const failure = json::document::parse(*call.failure_json_);
    REQUIRE(failure.has_value());
    CHECK(field(failure->root(), "code") == "fixture_not_allowed");
    CHECK_FALSE(std::filesystem::exists(cast));
    return;
  }
  REQUIRE(run.status_ == st::run_status::completed);
  REQUIRE(run.result_json_.has_value());
  auto const receipt = json::document::parse(*run.result_json_);
  REQUIRE(receipt.has_value());
  CHECK(field(receipt->root(), "outcome") == "exited");
  CHECK(field(receipt->root(), "recording") == receipt_file);
  auto const exit_code = receipt->at_key("exit_code").and_then([](json::value value) { return value.get<std::int64_t>(); });
  REQUIRE(exit_code.has_value());
  CHECK(*exit_code == 0);

  auto const bytes = read_cast(cast);
  REQUIRE_FALSE(bytes.empty());
  CHECK(field(receipt->root(), "sha256") == centurion::engine::crypto::sha256_hex(bytes));
  auto const replayed_screen = session::recording::replay(cast);
  REQUIRE(replayed_screen.has_value());
  CHECK(replayed_screen->text_ == fixture_text);

  CHECK(call.capability_ == capability_name);
  CHECK(call.capability_version_ == 1);
  CHECK(call.implementation_ == "fixture-impulsor");
  CHECK(call.rule_ == st::call_rule::once);
  CHECK(call.state_ == st::call_state::finished);
  CHECK(call.finished_at_.has_value());
  CHECK(call.output_is_value_);
  CHECK(call.input_json_ == fixture_input);
  CHECK(call.output_json_ == run.result_json_);
  CHECK_FALSE(call.output_json_.value_or("").contains(fixture_text));

  auto const replayed_run = host->replay(run.id_);
  REQUIRE(replayed_run.has_value());
  CHECK(replayed_run->verdict_ == centurion::engine::workflow::replay_verdict::consistent);
  auto const after_replay = host->effects().calls(run.id_);
  REQUIRE(after_replay.has_value());
  CHECK(rt::effects_json(*after_replay) == rt::effects_json(*calls));
  CHECK(read_cast(cast) == bytes);
}

TEST_CASE("The native turn gate forwards one prompt through an owned terminal", "[host][impulsor]") {
  constexpr auto ready    = "fixture-ready";
  constexpr auto returned = "fixture-returned";
  constexpr auto prompt   = "fixture prompt;$literal\\end";
  auto           overlay  = std::string{};
  auto           blocked  = turn::state::ready;
  SECTION("the child is ready to read") {
  }
  SECTION("a trust observation blocks input") {
    overlay = "fixture-trust";
    blocked = turn::state::trust_blocked;
  }
  SECTION("a permission observation blocks input") {
    overlay = "fixture-permission";
    blocked = turn::state::permission_blocked;
  }

  constexpr auto script   = R"sh(
/bin/stty -echo || exit 1
printf 'fixture-ready\n'
if [ -n "$1" ]; then printf '%s\n' "$1"; fi
IFS= read -r line || exit 2
printf 'fixture-result=%s\nfixture-returned\n' "$line"
)sh";
  auto const     scratch  = scratch_directory{};
  auto           terminal = session::local::local_host{};
  auto const     group    = terminal.open_empty_group("synthetic turn");
  REQUIRE(group.has_value());
  auto const child = terminal.spawn({.group_id_            = group->group_id_,
                                     .label_               = "synthetic turn",
                                     .cwd_                 = scratch.path(),
                                     .command_             = {},
                                     .env_                 = {},
                                     .size_                = {},
                                     .argv_                = {"/bin/sh", "-c", script, "fixture", overlay},
                                     .terminal_replies_    = false,
                                     .inherit_environment_ = false});
  REQUIRE(child.has_value());
  auto const& id = child->session_id_;

  auto const watch          = [&](std::string_view marker) { REQUIRE(terminal.watch(id, marker).has_value()); };
  auto const wait_for_match = [&](std::string_view marker) {
    auto const deadline = std::chrono::steady_clock::now() + 5s;
    do {
      auto const events = terminal.events(id, 0);
      REQUIRE(events.has_value());
      if (std::ranges::any_of(*events, [&](session::event const& item) {
            return item.kind_ == session::event_kind::matched && item.session_id_ == id && item.data_ == marker;
          })) {
        return;
      }
      std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < deadline);
    FAIL("Synthetic terminal marker did not appear: " << marker);
  };
  watch(ready);
  wait_for_match(ready);

  auto const digest = centurion::engine::crypto::sha256_hex(prompt);
  auto       gate   = turn::gate{id, "fixture-turn", digest};
  // The known child's markers supply the test observations. Vendor observers are outside this fixture.
  gate.observe({.kind_ = turn::kind::session_start, .session_ = id});
  gate.observe({.kind_ = turn::kind::composer_ready, .session_ = id});
  REQUIRE(gate.status() == turn::state::ready);
  auto       sends = 0;
  auto const send  = [&](std::string_view text) {
    ++sends;
    return terminal.prompt(id, text).has_value();
  };
  if (!overlay.empty()) {
    watch(overlay);
    wait_for_match(overlay);
    gate.observe({.kind_ = blocked == turn::state::trust_blocked ? turn::kind::trust : turn::kind::permission});
    CHECK_FALSE(gate.submit(prompt, send));
    CHECK(gate.status() == blocked);
    CHECK(sends == 0);
    auto const events = terminal.events(id, 0);
    REQUIRE(events.has_value());
    CHECK(std::ranges::none_of(*events, [](session::event const& item) { return item.kind_ == session::event_kind::input; }));
    return;
  }

  auto const result = std::format("fixture-result={}", prompt);
  watch(result);
  watch(returned);
  REQUIRE(gate.submit(prompt, send));
  wait_for_match(result);
  gate.observe({.kind_ = turn::kind::prompt_submitted, .session_ = id, .turn_ = "fixture-turn", .prompt_sha256_ = digest});
  wait_for_match(returned);
  gate.observe({.kind_ = turn::kind::stop, .session_ = id, .turn_ = "fixture-turn"});
  gate.observe({.kind_ = turn::kind::composer_ready, .session_ = id});
  CHECK(gate.status() == turn::state::completed);
  CHECK_FALSE(gate.submit(prompt, send));
  CHECK(sends == 1);
  auto const events = terminal.events(id, 0);
  REQUIRE(events.has_value());
  auto inputs = *events |
                std::views::filter([](session::event const& item) { return item.kind_ == session::event_kind::input; }) |
                std::views::transform(&session::event::data_);
  CHECK(std::ranges::equal(inputs, std::array<std::string_view, 2>{prompt, "\r"}));
}
#endif
