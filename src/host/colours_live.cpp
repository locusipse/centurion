/// @file
/// @brief Attests the Colours guest and runs only the frozen profile with verified file effects.
module centurion.host.colours_live;

import std;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.capabilities.colours_fixture;
import centurion.host.colours_session;
import centurion.capabilities.retained_artifact;
import centurion.capabilities.session_docker;
import centurion.capabilities.session_guest;
import centurion.capabilities.session_process;
import centurion.capabilities.session_profile;
import centurion.capabilities.session_stdout;

namespace centurion::host::colours_live {
namespace {

namespace async = engine::async;
namespace cap   = engine::capability;
namespace json  = engine::json;
using namespace std::chrono_literals;
using capabilities::colours_fixture::count;
using capabilities::colours_fixture::notes;
using capabilities::session_guest::checkpoint;
using time = std::chrono::steady_clock;
constexpr auto parallel_names =
    std::array{"centurion-colours-codex-red", "centurion-colours-codex-count", "centurion-colours-codex-green"};
constexpr auto parallel_tasks = std::array{"T-001", "T-003", "T-004"};

auto codex(request const& guest) -> bool {
  return guest.client_ != client::claude_print;
}

auto interactive(request const& guest) -> bool {
  return guest.client_ == client::codex_interactive;
}

auto guest_name(request const& guest) -> std::string_view {
  return codex(guest) ? "centurion-colours-codex-exec" : "centurion-colours-claude";
}
auto profile(request const& guest) -> std::string_view {
  return interactive(guest) ? "codex-interactive" : codex(guest) ? "codex-exec" : "claude-print";
}
auto vendor(request const& guest) -> std::string_view {
  return codex(guest) ? "codex" : "claude";
}
auto implementation(request const& guest) -> std::string_view {
  return interactive(guest) ? "docker-codex-interactive" : codex(guest) ? "docker-codex-exec" : "docker-claude-print";
}

auto read_text(json::value input, std::string_view key) -> std::string_view {
  return input.at_key(key).and_then([](json::value value) { return value.get<std::string_view>(); }).value_or("");
}

auto read_deadline(json::value input) -> std::uint64_t {
  return input.at_key("deadline_ms").and_then([](json::value value) { return value.get<std::uint64_t>(); }).value_or(0);
}

auto safe_exit(std::string_view table) -> bool {
  // Docker top's pinned output has a header and exactly the two expected lifecycle processes.
  auto lines = table | std::views::split('\n');
  auto seen  = std::vector<std::string_view>{};
  for (auto const& line : lines) {
    auto view = std::string_view(line.begin(), line.end());
    if (auto const last = view.find_last_not_of(" \t\r"); last != view.npos) {
      view             = view.substr(0, last + 1);
      auto const split = view.find_last_of(" \t");
      seen.push_back(view.substr(split == view.npos ? 0 : split + 1));
    }
  }
  return seen == std::vector<std::string_view>{"COMMAND", "docker-init", "sleep"};
}

auto idle(request const& guest, time::time_point deadline) -> bool {
  auto const args   = std::array{std::string{"top"}, guest.guest_, std::string{"-eo"}, std::string{"pid,comm"}};
  auto const result = capabilities::session_docker::command(guest.socket_, args, deadline, 2048);
  return result && safe_exit(*result);
}

auto stop_guest(request const& guest) -> bool {
  auto const deadline = time::now() + 5s;
  auto const kill     = std::array{std::string{"kill"}, guest.guest_};
  static_cast<void>(capabilities::session_docker::command(guest.socket_, kill, deadline, 128));
  auto const inspect = std::array{std::string{"inspect"}, std::string{"--type=container"}, std::string{"--format"},
                                  std::string{"{{.State.Running}}"}, guest.guest_};
  auto const state   = capabilities::session_docker::command(guest.socket_, inspect, deadline, 128);
  return state && *state == "false\n";
}

auto valid_change(std::string_view task, checkpoint before, checkpoint after) -> bool {
  if (task == "T-001" || task == "T-004") {
    return (before.notes_ == notes::empty || before.notes_ == notes::absent) &&
           after.notes_ == (task == "T-004" ? notes::green : notes::red) && before.count_ == after.count_;
  }
  if (task == "T-002") {
    return before.notes_ == notes::red && after.notes_ == notes::red_blue && before.count_ == after.count_;
  }
  return task == "T-003" && before.count_ == count::absent && after.count_ == count::written && before.notes_ == after.notes_;
}

auto outcome_name(capabilities::session_process::outcome result) -> std::string_view {
  using enum capabilities::session_process::outcome;
  switch (result) {
  case completed:
    return "completed";
  case blocked:
    return "blocked";
  case timed_out:
    return "timed_out";
  case cancelled:
    return "cancelled";
  case output_limit:
    return "output_limit";
  case evidence_failure:
    return "evidence_failure";
  case launch_failure:
    return "launch_failure";
  case unknown:
    return "unknown";
  case invalid_stdout:
    return "invalid_stdout";
  case vendor_failed:
    return "vendor_failed";
  case nonzero_exit:
    return "nonzero_exit";
  }
  return "unknown";
}

auto receipt(request const& guest, std::string_view task, std::string_view outcome, std::optional<std::string> const& digest,
             capabilities::session_stdout::measurements const&                  usage = {},
             std::optional<capabilities::session_process::turn_evidence> const& turn  = {}) -> cap::call_outcome {
  auto writer = json::writer{};
  writer.begin_object()
      .key("outcome")
      .value(outcome)
      .key("vendor")
      .value(vendor(guest))
      .key("mode")
      .value(interactive(guest) ? "interactive" : "headless")
      .key("profile")
      .value(profile(guest))
      .key("fixture")
      .value(capabilities::session_profile::fixture_id(guest.fixture_revision_))
      .key("task")
      .value(task)
      .key("implementation")
      .value(implementation(guest));
  if (digest) {
    writer.key("recording").value(std::string(task) + ".cast").key("recording_sha256").value(*digest);
  }
  if (turn) {
    writer.key("vendor_session_id")
        .value(turn->session_)
        .key("vendor_turn_id")
        .value(turn->turn_)
        .key("prompt_sha256")
        .value(turn->prompt_sha256_);
    if (turn->timing_) {
      writer.key("turn_started_unix_ms")
          .value(turn->timing_->started_unix_ms_)
          .key("turn_finished_unix_ms")
          .value(turn->timing_->finished_unix_ms_);
    }
  }
  if (usage.input_tokens_ || usage.output_tokens_ || usage.cache_read_tokens_ || usage.cache_write_tokens_ || usage.cost_usd_) {
    writer.key("model_usage").begin_object();
    auto add = [&](std::string_view key, auto value) {
      if (value) {
        writer.key(key).value(*value);
      }
    };
    add("input_tokens", usage.input_tokens_);
    add("output_tokens", usage.output_tokens_);
    add("cache_read_tokens", usage.cache_read_tokens_);
    add("cache_write_tokens", usage.cache_write_tokens_);
    add("cost_usd", usage.cost_usd_);
    writer.end_object();
  }
  if (outcome == "completed") {
    // The trusted census matched these bytes exactly before reporting completion.
    auto const file    = capabilities::session_profile::output_name(task, guest.fixture_revision_).value();
    auto const content = task == "T-003" ? "2\n" : task == "T-002" ? "red\nblue\n" : task == "T-004" ? "green\n" : "red\n";
    if (auto artifact = capabilities::retained_artifact::publish(guest.directory_, file, content)) {
      writer.key("artifacts_v1")
          .begin_array()
          .begin_object()
          .key("name")
          .value(artifact->name_)
          .key("sha256")
          .value(artifact->sha256_)
          .key("size_bytes")
          .value(artifact->size_)
          .end_object()
          .end_array();
    } else {
      writer.key("artifact_status").value("unavailable");
    }
  }
  auto bytes = writer.end_object().finish();
  if (bytes) {
    auto result   = json::document::parse(*bytes);
    auto recorded = json::document::parse(*bytes);
    if (result && recorded) {
      return cap::capability_result{.value_ = std::move(*result), .recorded_ = std::move(*recorded)};
    }
  }
  return std::unexpected(cap::capability_failure{.code_ = "receipt_error", .message_ = "could not encode the session receipt"});
}

class live {
  request                                 _guest;
  std::string_view                        _name;
  std::unique_ptr<async::thread_executor> _executor;
  std::mutex                              _mutex;
  bool                                    _halted{};
  bool                                    _reserved{};
  cap::capability_descriptor              _descriptor{
      .name_    = "session.run",
      .version_ = 1,
      .input_schema_digest_ =
          engine::crypto::sha256_hex("session.run:v1:vendor,mode,fixture,profile,task,task_sha256,deadline_ms"),
      .output_schema_digest_ = engine::crypto::sha256_hex("session.run:v1:bounded terminal receipt"),
      .limits_schema_digest_ = engine::crypto::sha256_hex("session.run:v1:bound vendor,mode,fixture,profile,deadline_ms"),
      .default_              = cap::call_default::once,
      .implementation_       = "docker-claude-print"};

public:
  static constexpr auto admission_policy = capability::admission::open(
      "it calls only the one reviewed guest it was built for, and refuses any grant that does not name that guest's profile");
  using limits = json::value;

  /// The grant is compared with the reviewed profile at each call.
  static auto parse_limits(json::value granted) -> std::expected<json::value, std::string> {
    return granted;
  }

  explicit live(request guest, std::string_view name, bool dedicated = false)
      : _guest(std::move(guest)), _name(name), _executor(dedicated ? std::make_unique<async::thread_executor>() : nullptr) {
    _descriptor.implementation_ = implementation(_guest);
  }

  auto descriptor() const -> cap::capability_descriptor const& {
    return _descriptor;
  }

  auto run(cap::capability_context context, json::value input, json::value const& granted) -> async::task<cap::call_outcome> {
    auto const request      = capabilities::session_profile::request{.vendor_      = read_text(input, "vendor"),
                                                                     .mode_        = read_text(input, "mode"),
                                                                     .fixture_     = read_text(input, "fixture"),
                                                                     .profile_     = read_text(input, "profile"),
                                                                     .task_        = read_text(input, "task"),
                                                                     .task_sha256_ = read_text(input, "task_sha256"),
                                                                     .deadline_ms_ = read_deadline(input)};
    auto const keys         = std::array{"vendor", "mode", "fixture", "profile"};
    auto const input_object = input.get_object();
    auto const limit_object = granted.get_object();
    if (!input_object || input_object->size() != 7 || !limit_object || limit_object->size() != 5 ||
        request.profile_ != profile(_guest) ||
        request.fixture_ != capabilities::session_profile::fixture_id(_guest.fixture_revision_) ||
        request.deadline_ms_ > read_deadline(granted) ||
        !std::ranges::all_of(keys, [&](std::string_view key) { return read_text(input, key) == read_text(granted, key); })) {
      co_return std::unexpected(
          cap::capability_failure{.code_ = "profile_denied", .message_ = "the grant did not allow the profile"});
    }
    auto launch = capabilities::session_profile::resolve(request);
    if (!launch) {
      co_return std::unexpected(cap::capability_failure{.code_ = "profile_denied", .message_ = "unknown session request"});
    }
    if (_executor) {
      co_await async::resume_on(*_executor);
    }
    auto const guard    = std::lock_guard{_mutex};
    auto const deadline = std::min(time::now() + launch->deadline_, context.deadline_.value_or(time::time_point::max()));
    if (_halted || context.cancellation_.stop_requested() ||
        !capabilities::session_docker::verify_guest(_guest.socket_, _guest.guest_, _name, deadline) || !idle(_guest, deadline)) {
      co_return receipt(_guest, request.task_, "preflight_refused", {});
    }
    if (!_reserved) {
      // Retain the lease for the lifetime of the disposable guest, including after an ambiguous launch.
      auto const lease = std::vector<std::string>{"exec",
                                                  _guest.guest_,
                                                  "/usr/bin/env",
                                                  "-i",
                                                  "/usr/local/bin/node",
                                                  "-e",
                                                  "require('node:fs').mkdirSync('/tmp/centurion-colours-run',{mode:0o700})"};
      if (!capabilities::session_docker::command(_guest.socket_, lease, deadline, 32)) {
        _halted = true;
        co_return receipt(_guest, request.task_, "guest_already_reserved", {});
      }
      _reserved = true;
    }
    auto const before =
        capabilities::session_guest::inspect_fixture(_guest.socket_, _guest.guest_, deadline, _guest.fixture_revision_);
    if (!before ||
        ((request.task_ == "T-001" || request.task_ == "T-004") && before->notes_ != notes::empty &&
         before->notes_ != notes::absent) ||
        (request.task_ == "T-002" && before->notes_ != notes::red) ||
        (request.task_ == "T-003" && before->count_ != count::absent)) {
      _halted = true;
      co_return receipt(_guest, request.task_, "fixture_refused", {});
    }

    auto argv = std::vector<std::string>{
        "/opt/homebrew/bin/docker", "--config", "/var/empty", "--host", "unix://" + _guest.socket_.string(), "exec",
    };
    if (interactive(_guest)) {
      argv.emplace_back("-it");
    }
    argv.insert(argv.end(), {"--workdir", launch->cwd_.string(), _guest.guest_, "/usr/bin/env", "-i"});
    for (auto const& [name, value] : launch->environment_) {
      argv.push_back(name + "=" + value);
    }
    if (codex(_guest)) {
      argv.emplace_back("SSL_CERT_FILE=/home/node/codex-ca-bundle.pem");
      argv.emplace_back("CODEX_CA_CERTIFICATE=/home/node/codex-ca-bundle.pem");
    }
    auto const reviewed_exec = _guest.client_ == client::codex_exec &&
                               _guest.fixture_revision_ == capabilities::session_profile::fixture_revision::workbench;
    if (interactive(_guest) || reviewed_exec) {
      argv.insert(argv.end(), {"TERM=xterm-256color", "CENTURION_CODEX_ATTEMPT=" + context.attempt_id_, "/usr/bin/timeout",
                               "--foreground", "--kill-after=1s", "60s"});
    }
    argv.insert(argv.end(), launch->argv_.begin(), launch->argv_.end());
    if (interactive(_guest)) {
      argv.emplace_back("--no-alt-screen");
    }
    auto process = capabilities::session_process::request{
        .vendor_          = std::string{vendor(_guest)},
        .fixture_         = _guest.directory_,
        .recording_       = _guest.directory_ / (std::string(request.task_) + ".cast"),
        .argv_            = std::move(argv),
        .environment_     = {},
        .deadline_        = deadline,
        .stop_            = context.cancellation_,
        .stdout_limit_    = 1024 * 1024,
        .recording_limit_ = 32 * 1024,
        .live_            = capabilities::session_process::observation{
            .feed_ = _guest.terminals_, .owner_ = {context.run_id_, context.activity_id_, context.attempt_id_}}};
    auto const result = [&] {
      if (!interactive(_guest) && !reviewed_exec) {
        return capabilities::session_process::run(process);
      }
      auto owned = capabilities::session_process::codex_request{
          .launch_  = std::move(process),
          .socket_  = _guest.socket_,
          .guest_   = _guest.guest_,
          .attempt_ = context.attempt_id_,
          .prompt_  = capabilities::session_profile::approved_task(request.task_, _guest.fixture_revision_).value()};
      return interactive(_guest) ? capabilities::session_process::run_codex(owned)
                                 : capabilities::session_process::run_reviewed_exec(owned);
    }();
    if (result.outcome_ != capabilities::session_process::outcome::completed || !idle(_guest, time::now() + 3s)) {
      _halted            = true;
      auto const stopped = stop_guest(_guest);
      auto const name =
          result.outcome_ == capabilities::session_process::outcome::completed ? "guest_stopped" : outcome_name(result.outcome_);
      co_return receipt(_guest, request.task_, stopped ? name : "unknown", result.recording_sha256_, result.usage_);
    }
    auto const after =
        capabilities::session_guest::inspect_fixture(_guest.socket_, _guest.guest_, deadline, _guest.fixture_revision_);
    if (!after || !valid_change(request.task_, *before, *after)) {
      _halted = true;
      co_return receipt(_guest, request.task_, "fixture_mismatch", result.recording_sha256_, result.usage_);
    }
    co_return receipt(_guest, request.task_, "completed", result.recording_sha256_, result.usage_, result.turn_);
  }
};

class parallel_live {
  std::array<std::unique_ptr<live>, 3> _workers;

public:
  static constexpr auto admission_policy = capability::admission::open(
      "it hands each call to the one reviewed guest of its task, which refuses a grant that does not name that guest's profile");
  using limits = json::value;

  static auto parse_limits(json::value granted) -> std::expected<json::value, std::string> {
    return granted;
  }

  explicit parallel_live(std::array<request, 3> guests) {
    for (std::size_t index = 0; index < _workers.size(); ++index) {
      _workers[index] = std::make_unique<live>(std::move(guests[index]), parallel_names[index], true);
    }
  }

  auto descriptor() const -> cap::capability_descriptor const& {
    return _workers.front()->descriptor();
  }

  auto run(cap::capability_context context, json::value input, json::value const& granted) -> async::task<cap::call_outcome> {
    auto const selected = std::ranges::find(parallel_tasks, read_text(input, "task"));
    if (selected == parallel_tasks.end()) {
      co_return std::unexpected(
          cap::capability_failure{.code_ = "profile_denied", .message_ = "task has no parallel Colours guest"});
    }
    co_return co_await _workers[static_cast<std::size_t>(selected - parallel_tasks.begin())]->run(context, input, granted);
  }
};

auto preflight(request const& invocation, std::string_view name) -> std::expected<void, std::string> {
  auto const deadline = time::now() + 8s;
  if (!capabilities::session_docker::verify_guest(invocation.socket_, invocation.guest_, name, deadline) ||
      !idle(invocation, deadline)) {
    return std::unexpected("the prepared Colours guest could not be verified as idle");
  }
  auto const authentication = std::vector<std::string>{
      "exec",
      invocation.guest_,
      "/usr/bin/env",
      "-i",
      "PATH=/usr/local/bin:/usr/bin:/bin",
      "HOME=/home/node",
      codex(invocation) ? "CODEX_HOME=/home/node/codex" : "CLAUDE_CONFIG_DIR=/home/node/claude",
      "/usr/local/bin/node",
      "-e",
      codex(invocation)
          ? "require('node:child_process').execFileSync('/usr/local/bin/codex',['login','status'],{stdio:'ignore'})"
          : "require('node:child_process').execFileSync('/usr/local/bin/claude',['auth','status'],{stdio:'ignore'})"};
  if (!capabilities::session_docker::command(invocation.socket_, authentication, deadline, 32)) {
    return std::unexpected("authenticate the isolated guest profile before running Colours");
  }
  auto const fixture_before =
      capabilities::session_guest::inspect_fixture(invocation.socket_, invocation.guest_, deadline, invocation.fixture_revision_);
  if (!fixture_before || fixture_before->count_ != count::absent ||
      (fixture_before->notes_ != notes::empty && fixture_before->notes_ != notes::absent)) {
    return std::unexpected("the Colours guest does not contain a fresh Colours fixture");
  }
  return {};
}

auto checked_parallel_guests(request const& invocation) -> std::expected<std::array<request, 3>, std::string> {
  auto guests      = std::array{invocation, invocation, invocation};
  guests[1].guest_ = (*invocation.parallel_guests_)[0];
  guests[2].guest_ = (*invocation.parallel_guests_)[1];
  if (guests[0].guest_ == guests[1].guest_ || guests[0].guest_ == guests[2].guest_ || guests[1].guest_ == guests[2].guest_) {
    return std::unexpected("parallel Colours requires three distinct full guest IDs");
  }
  for (std::size_t index = 0; index < guests.size(); ++index) {
    if (auto checked = preflight(guests[index], parallel_names[index]); !checked) {
      return std::unexpected(std::format("{}: {}", parallel_names[index], checked.error()));
    }
  }
  return guests;
}

} // namespace

auto capabilities(request const& invocation) -> std::vector<std::shared_ptr<capability::declared_capability>> {
  auto out = std::vector<std::shared_ptr<capability::declared_capability>>{};
  out.push_back(capability::make<live>(invocation, guest_name(invocation)));
  out.push_back(capability::make<parallel_live>(std::array{invocation, invocation, invocation}));
  return out;
}

auto run(request const& invocation) -> std::expected<engine::store::workflow_run, std::string> {
  if (invocation.parallel_guests_) {
    if (!interactive(invocation)) {
      return std::unexpected("parallel Colours requires interactive Codex");
    }
    auto guests = checked_parallel_guests(invocation);
    if (!guests) {
      return std::unexpected(guests.error());
    }
    return colours_session::run(invocation.directory_, colours_session::profile::codex_interactive,
                                capability::make<parallel_live>(std::move(*guests)), invocation.terminals_, false, true);
  }
  if (auto checked = preflight(invocation, guest_name(invocation)); !checked) {
    return std::unexpected(std::move(checked.error()));
  }
  return colours_session::run(invocation.directory_,
                              interactive(invocation) ? colours_session::profile::codex_interactive
                              : codex(invocation)     ? colours_session::profile::codex_exec
                                                      : colours_session::profile::claude_print,
                              capability::make<live>(invocation, guest_name(invocation)), invocation.terminals_,
                              codex(invocation) && !invocation.all_tasks_);
}

auto run_reviewed(request const& invocation, reviewed_launch review) -> std::expected<engine::store::workflow_run, std::string> {
  auto const parallel = review.variant_ == colours_session::scenario::parallel;
  if (!codex(invocation) || parallel != invocation.parallel_guests_.has_value()) {
    return std::unexpected("authored Colours requires a reviewed Codex profile and the guest count for its scenario");
  }
  if (review.estimated_cost_cents_ > review.approved_cost_cents_) {
    return std::unexpected("the estimated cost exceeds the approved budget");
  }
  if (review.submission_json_.empty() || engine::crypto::sha256_hex(review.submission_json_) != review.submission_sha256_) {
    return std::unexpected("submission differs from the approved SHA-256");
  }
  auto prepared              = invocation;
  prepared.fixture_revision_ = capabilities::session_profile::fixture_revision::workbench;
  auto const factory         = [&](colours_session::preflight_report const& checked)
      -> std::expected<std::shared_ptr<capability::declared_capability>, std::string> {
    auto approval = json::writer{}
                        .begin_object()
                        .key("submission_sha256")
                        .value(review.submission_sha256_)
                        .key("candidate_sha256")
                        .value(checked.candidate_sha256_)
                        .key("estimated_cost_usd_cents")
                        .value(review.estimated_cost_cents_)
                        .key("approved_cost_usd_cents")
                        .value(review.approved_cost_cents_)
                        .end_object()
                        .finish();
    auto output   = std::ofstream{invocation.directory_ / "launch-approval.json", std::ios::binary};
    if (!approval) {
      return std::unexpected("could not encode the launch approval");
    }
    output << *approval << '\n';
    output.close();
    if (!output) {
      return std::unexpected("could not retain the launch approval");
    }
    auto package = std::ofstream{invocation.directory_ / "submission.json", std::ios::binary};
    package << review.submission_json_;
    package.close();
    if (!package) {
      return std::unexpected("could not retain the reviewed submission");
    }
    if (!parallel) {
      auto name = guest_name(prepared);
      if (auto checked_guest = preflight(prepared, name); !checked_guest) {
        return std::unexpected(checked_guest.error());
      }
      return capability::make<live>(prepared, name);
    }

    auto guests = checked_parallel_guests(prepared);
    if (!guests) {
      return std::unexpected(guests.error());
    }
    return capability::make<parallel_live>(std::move(*guests));
  };
  auto const selected =
      interactive(invocation) ? colours_session::profile::codex_interactive : colours_session::profile::codex_exec;
  return colours_session::run_after_preflight(invocation.directory_, std::move(review.candidate_), review.worker_,
                                              review.variant_, selected, factory, invocation.terminals_,
                                              prepared.fixture_revision_);
}

} // namespace centurion::host::colours_live
