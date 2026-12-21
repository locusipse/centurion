/// @file
/// @brief Runs bounded vendor processes through Impulsor and finalizes their evidence.
module;

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

module centurion.capabilities.session_process;

import std;
import centurion.engine.crypto;
import centurion.capabilities.call_processes;
import centurion.capabilities.session_stdout;
import centurion.capabilities.session_turn;
import centurion.capabilities.session_codex_observer;
import centurion.capabilities.session_codex_rollout;
import impulsor.session;
import impulsor.session.local;

namespace centurion::capabilities::session_process {
namespace {

namespace session = impulsor::session;
using namespace std::chrono_literals;

constexpr std::size_t evidence_ceiling = 2U * 1024U * 1024U;
// A vendor event stream may reach 8 MiB; the cast keeps the evidence ceiling.
constexpr std::size_t stdout_ceiling = 8U * 1024U * 1024U;

auto cast_digest(std::filesystem::path const& path, std::size_t limit) -> std::optional<std::string> {
  auto const fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (fd == -1) {
    return std::nullopt;
  }
  auto* const stream = ::fdopen(fd, "rb");
  if (!stream) {
    ::close(fd);
    return std::nullopt;
  }
  auto const  file = std::unique_ptr<std::FILE, decltype(&std::fclose)>(stream, std::fclose);
  struct stat metadata{};
  if (::fstat(fd, &metadata) != 0 || !S_ISREG(metadata.st_mode) || metadata.st_size <= 0 ||
      static_cast<std::uintmax_t>(metadata.st_size) > limit) {
    return std::nullopt;
  }
  auto data = std::string(static_cast<std::size_t>(metadata.st_size), '\0');
  if (std::fread(data.data(), 1, data.size(), file.get()) != data.size() || std::fgetc(file.get()) != EOF ||
      std::ferror(file.get())) {
    return std::nullopt;
  }
  return engine::crypto::sha256_hex(data);
}

// A process's end as one status, as a shell reports it: its exit code, or 128 + N when signal N ended it. None when the
// end names neither.
auto status_of(session::exit_status const& exit) -> std::optional<int> {
  if (exit.code_) {
    return *exit.code_;
  }
  if (exit.signal_) {
    return 128 + *exit.signal_;
  }
  return std::nullopt;
}

void update_screen(session::local::local_host& terminal, std::string_view id, observation const& observer,
                   live_terminal::registration const& registration) {
  try {
    auto const rendered = terminal.take_snapshot(id);
    if (rendered && rendered->size_) {
      auto text = observer.project_(rendered->text_);
      if (text && registration.publish({rendered->size_->cols_, rendered->size_->rows_, std::move(*text)})) {
        return;
      }
    }
  } catch (...) {
    // A native projection failure can neither expose the last frame nor change the running task.
  }
  registration.withdraw();
}

auto wait(session::local::local_host& terminal, std::string_view id, request const& profile,
          std::optional<live_terminal::registration>& registration) -> result {
  auto next_screen = std::chrono::steady_clock::time_point::min();
  while (true) {
    if (profile.stop_.stop_requested()) {
      return {outcome::cancelled};
    }
    auto const now       = std::chrono::steady_clock::now();
    auto const remaining = profile.deadline_ - now;
    if (remaining <= std::chrono::steady_clock::duration::zero()) {
      return {outcome::timed_out};
    }
    auto const exit = terminal.exit_status_of(id);
    if (!exit) {
      return {outcome::unknown};
    }
    if (exit->has_value()) {
      registration.reset();
      auto const code = status_of(**exit);
      if (!code) {
        return {outcome::unknown};
      }
      auto const output = terminal.take_stdout(id);
      if (output && output->state_ == session::stdout_state::limit_exceeded) {
        return {outcome::output_limit, code};
      }
      if (profile.stdout_sink_) {
        // The caller classifies its own stdout: report only the lifecycle.
        if (output && output->state_ == session::stdout_state::running) {
          std::this_thread::sleep_for(5ms);
          continue;
        }
        auto const complete = output && output->state_ == session::stdout_state::complete;
        if (complete) {
          profile.stdout_sink_(output->bytes_);
        }
        return {code != 0 ? outcome::nonzero_exit : complete ? outcome::completed : outcome::invalid_stdout, code};
      }
      if (code != 0) {
        return {outcome::nonzero_exit, code};
      }
      if (!output || output->state_ == session::stdout_state::incomplete) {
        return {outcome::invalid_stdout, code};
      }
      if (output->state_ == session::stdout_state::complete) {
        session_stdout::measurements usage;
        auto                         thread = std::string{};
        switch (session_stdout::classify(profile.vendor_, output->bytes_, &usage, &thread)) {
        case session_stdout::outcome::completed:
          return {outcome::completed, code, {}, usage, {}, std::move(thread)};
        case session_stdout::outcome::blocked:
          return {outcome::blocked, code};
        case session_stdout::outcome::failed:
          return {outcome::vendor_failed, code};
        case session_stdout::outcome::invalid:
          return {outcome::invalid_stdout, code};
        }
      }
    } else if (registration && profile.live_->project_ && now >= next_screen) {
      update_screen(terminal, id, *profile.live_, *registration);
      next_screen = now + 100ms;
    }
    std::this_thread::sleep_for(std::min(remaining, std::chrono::steady_clock::duration{5ms}));
  }
}

// Stops the session with SIGKILL and waits up to two seconds for its end: its status, or none when the end is not seen.
auto stop_and_confirm(session::local::local_host& terminal, std::string_view id) -> std::optional<int> {
  static_cast<void>(terminal.kill(id, session::stop_signal::kill));
  auto const deadline = std::chrono::steady_clock::now() + 2s;
  do {
    auto const exit = terminal.exit_status_of(id);
    if (!exit || exit->has_value()) {
      return exit && exit->has_value() ? status_of(**exit) : std::nullopt;
    }
    std::this_thread::sleep_for(5ms);
  } while (std::chrono::steady_clock::now() < deadline);
  return std::nullopt;
}

auto observe_codex(session::local::local_host& terminal, std::string const& id, codex_request const& profile,
                   std::optional<live_terminal::registration>& registration, session_codex_rollout::evidence& final_proof)
    -> result {
  namespace codex   = session_codex_observer;
  namespace turn    = session_turn;
  auto const digest = engine::crypto::sha256_hex(profile.prompt_);
  auto       gate   = turn::gate{id, "", digest};
  gate.observe({.kind_ = turn::kind::session_start, .session_ = id});
  auto readiness        = codex::readiness{};
  auto vendor_session   = std::string{};
  auto next_observation = std::chrono::steady_clock::time_point::min();

  while (!profile.launch_.stop_.stop_requested()) {
    auto const now = std::chrono::steady_clock::now();
    if (now >= profile.launch_.deadline_) {
      return {outcome::timed_out};
    }
    auto const exit  = terminal.exit_status_of(id);
    auto const frame = terminal.take_snapshot(id);
    if (!exit || exit->has_value() || !frame || !frame->size_) {
      return {outcome::unknown};
    }
    auto const visible = frame->cursor_ && frame->cursor_->visible_;
    auto const column  = visible ? std::optional<std::size_t>{frame->cursor_->x_} : std::nullopt;
    auto const row     = visible ? std::optional<std::size_t>{frame->cursor_->y_} : std::nullopt;
    auto const screen  = codex::classify(frame->text_, column, row, gate.status() == turn::state::waiting_for_return);
    auto const ready   = readiness.observe(screen, true, now);
    if (readiness.blocked()) {
      return {outcome::blocked};
    }
    if (registration) {
      auto projected = codex::project(frame->text_, profile.prompt_);
      if (!projected || !registration->publish({frame->size_->cols_, frame->size_->rows_, std::move(*projected)})) {
        registration->withdraw();
      }
    }

    if (ready && gate.status() == turn::state::waiting_for_composer) {
      gate.observe({.kind_ = turn::kind::composer_ready, .session_ = id});
      if (!gate.submit(profile.prompt_, [&](std::string_view prompt) { return terminal.prompt(id, prompt).has_value(); })) {
        return {outcome::unknown};
      }
      readiness = {};
    }
    if ((gate.status() == turn::state::waiting_for_submit || gate.status() == turn::state::waiting_for_stop) &&
        now >= next_observation) {
      auto const proof =
          session_codex_rollout::collect(profile.socket_, profile.guest_, std::min(profile.launch_.deadline_, now + 2s));
      if (!proof || (!vendor_session.empty() && proof->session_ != vendor_session) ||
          (!proof->prompt_sha256_.empty() && proof->prompt_sha256_ != digest)) {
        return {outcome::unknown};
      }
      vendor_session = proof->session_;
      if (gate.status() == turn::state::waiting_for_submit && !proof->prompt_sha256_.empty()) {
        gate.observe({.kind_          = turn::kind::prompt_submitted,
                      .session_       = id,
                      .turn_          = proof->turn_,
                      .prompt_sha256_ = proof->prompt_sha256_});
      }
      if (gate.status() == turn::state::waiting_for_stop && proof->completed_) {
        gate.observe({.kind_ = turn::kind::stop, .session_ = id, .turn_ = proof->turn_});
        final_proof = *proof;
        readiness   = {};
      }
      if (gate.status() >= turn::state::trust_blocked) {
        return {outcome::unknown};
      }
      next_observation = now + 150ms;
    } else if (ready && gate.status() == turn::state::waiting_for_return) {
      gate.observe({.kind_ = turn::kind::composer_ready, .session_ = id});
      return {outcome::completed};
    }
    std::this_thread::sleep_for(40ms);
  }
  return {outcome::cancelled};
}

} // namespace

auto run(request const& profile) -> result {
  if (profile.stop_.stop_requested()) {
    return {outcome::cancelled};
  }
  if (std::chrono::steady_clock::now() >= profile.deadline_) {
    return {outcome::timed_out};
  }
  if ((profile.vendor_ != "codex" && profile.vendor_ != "claude") || profile.stdout_limit_ == 0 ||
      profile.stdout_limit_ > stdout_ceiling || profile.recording_limit_ == 0 || profile.recording_limit_ > evidence_ceiling ||
      !profile.fixture_.is_absolute() || !profile.recording_.is_absolute() || profile.argv_.empty() ||
      !std::filesystem::path{profile.argv_.front()}.is_absolute()) {
    return {outcome::launch_failure};
  }

  auto terminal = session::local::local_host{};
  auto group    = terminal.open_empty_group("Centurion headless session");
  if (!group) {
    return {outcome::launch_failure};
  }
  // Before the child exists: every process of the call began after this moment.
  auto const call_began = std::chrono::system_clock::now();
  auto const launched   = terminal.spawn({.group_id_            = group->group_id_,
                                          .label_               = "Centurion headless session",
                                          .cwd_                 = profile.fixture_,
                                          .command_             = {},
                                          .env_                 = profile.environment_,
                                          .size_                = session::size{.cols_ = 80, .rows_ = 24},
                                          .recording_path_      = profile.recording_,
                                          .argv_                = profile.argv_,
                                          .stdout_limit_        = profile.stdout_limit_,
                                          .recording_policy_    = session::recording_policy{.max_bytes_ = profile.recording_limit_},
                                          .terminal_replies_    = false,
                                          .inherit_environment_ = false});
  if (!launched) {
    auto closed = terminal.close_group(group->group_id_);
    return {closed && !launched.error().opened_ ? outcome::launch_failure : outcome::unknown};
  }
  auto registration = std::optional<live_terminal::registration>{};
  if (profile.live_ && profile.live_->feed_) {
    registration = profile.live_->feed_->activate(profile.live_->owner_, static_cast<bool>(profile.live_->project_));
  }
  // The child leads its own group, so its pid names the group. It is read now, while the session runs.
  auto group_leader = std::optional<pid_t>{};
  if (profile.end_group_) {
    if (auto const running = terminal.list_processes(launched->session_id_); running && running->shell_pid_) {
      group_leader = static_cast<pid_t>(*running->shell_pid_);
    }
  }
  if (profile.leader_) {
    auto const seen = group_leader ? std::optional<int>{*group_leader} : std::nullopt;
    auto const used = profile.leader_(seen);
    group_leader    = used ? std::optional<pid_t>{static_cast<pid_t>(*used)} : std::nullopt;
  }
  auto result = wait(terminal, launched->session_id_, profile, registration);
  // Without the leader's id nothing of the call's group is looked for: say so, so a process of the call that is still
  // running is never taken for gone.
  result.leader_unread_ = profile.end_group_ && !group_leader;
  registration.reset();
  // The group outlives its leader when a command left a process in it. The leader's pid names the group as long as one
  // member is there; once none is, another process may take the number. So only processes that began before this moment
  // are ended, and a process that began after it is never signalled.
  if (group_leader) {
    auto ending = call_processes::end_counted(
        {.group_ = *group_leader, .started_ = call_began, .ended_ = std::chrono::system_clock::now()}, profile.end_process_);
    result.found_ = std::move(ending.found_);
    result.left_  = std::move(ending.left_);
  }
  if (result.outcome_ == outcome::timed_out || result.outcome_ == outcome::cancelled) {
    // The host ends it here, by SIGKILL: the status says so, so a reader can tell this end from the vendor's own.
    result.exit_code_ = stop_and_confirm(terminal, launched->session_id_);
    if (!result.exit_code_) {
      result.outcome_ = outcome::unknown;
    }
  }
  if (!terminal.close_group(group->group_id_)) {
    if (result.outcome_ != outcome::unknown) {
      result.outcome_ = outcome::evidence_failure;
    }
    return result;
  }
  result.recording_sha256_ = cast_digest(profile.recording_, profile.recording_limit_);
  if (!result.recording_sha256_ && result.outcome_ != outcome::unknown) {
    result.outcome_ = outcome::evidence_failure;
  }
  return result;
}

auto run_reviewed_exec(codex_request const& profile) -> result {
  using session_codex_rollout::launch_source;
  auto const& launch            = profile.launch_;
  auto const  evidence_deadline = [&] { return std::min(launch.deadline_, std::chrono::steady_clock::now() + 2s); };
  if (launch.stop_.stop_requested() || std::chrono::steady_clock::now() >= launch.deadline_) {
    return {launch.stop_.stop_requested() ? outcome::cancelled : outcome::timed_out};
  }
  auto const before = session_codex_rollout::collect(profile.socket_, profile.guest_, evidence_deadline(), launch_source::exec);
  if (!before || before->present_ || profile.prompt_.empty()) {
    return {outcome::launch_failure};
  }
  auto result = run(launch);
  if (result.outcome_ == outcome::completed) {
    auto const observed =
        session_codex_rollout::collect(profile.socket_, profile.guest_, evidence_deadline(), launch_source::exec);
    if (!observed ||
        !session_codex_rollout::corroborates_exec(*observed, result.codex_thread_, engine::crypto::sha256_hex(profile.prompt_)) ||
        !session_codex_rollout::archive(profile.socket_, profile.guest_, profile.attempt_, evidence_deadline())) {
      result.outcome_ = outcome::evidence_failure;
    } else {
      result.turn_ = turn_evidence{observed->session_, observed->turn_, observed->prompt_sha256_, observed->timing_};
    }
  }
  result.codex_thread_.clear();
  return result;
}

auto run_codex(codex_request const& profile) -> result {
  auto const& launch = profile.launch_;
  auto const  before = session_codex_rollout::collect(profile.socket_, profile.guest_,
                                                      std::min(launch.deadline_, std::chrono::steady_clock::now() + 3s));
  if (!before || before->present_ || profile.prompt_.empty()) {
    return {outcome::launch_failure};
  }
  if (launch.stop_.stop_requested() || std::chrono::steady_clock::now() >= launch.deadline_) {
    return {launch.stop_.stop_requested() ? outcome::cancelled : outcome::timed_out};
  }
  auto terminal = session::local::local_host{};
  auto group    = terminal.open_empty_group("Centurion interactive Codex");
  if (!group) {
    return {outcome::launch_failure};
  }
  auto launched = terminal.spawn({.group_id_            = group->group_id_,
                                  .label_               = "Centurion interactive Codex",
                                  .cwd_                 = launch.fixture_,
                                  .command_             = {},
                                  .env_                 = launch.environment_,
                                  .size_                = session::size{.cols_ = 100, .rows_ = 30},
                                  .recording_path_      = launch.recording_,
                                  .argv_                = launch.argv_,
                                  .recording_policy_    = session::recording_policy{.max_bytes_ = launch.recording_limit_},
                                  .terminal_replies_    = true,
                                  .inherit_environment_ = false});
  if (!launched) {
    auto closed = terminal.close_group(group->group_id_);
    return {closed && !launched.error().opened_ ? outcome::launch_failure : outcome::unknown};
  }
  auto registration = std::optional<live_terminal::registration>{};
  if (launch.live_ && launch.live_->feed_) {
    registration = launch.live_->feed_->activate(launch.live_->owner_, true);
  }
  auto final_proof = session_codex_rollout::evidence{};
  auto result      = observe_codex(terminal, launched->session_id_, profile, registration, final_proof);
  registration.reset();
  auto const deadline = std::chrono::steady_clock::now() + 3s;
  auto const stopped  = session_codex_rollout::stop(profile.socket_, profile.guest_, profile.attempt_, deadline);
  auto       exit     = terminal.exit_status_of(launched->session_id_);
  while (exit && !exit->has_value() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(25ms);
    exit = terminal.exit_status_of(launched->session_id_);
  }
  auto const closed = terminal.close_group(group->group_id_);
  if (!stopped || !exit || !exit->has_value() || !closed) {
    return {outcome::unknown};
  }
  result.recording_sha256_ = cast_digest(launch.recording_, launch.recording_limit_);
  if (result.outcome_ == outcome::completed) {
    auto const verified = session_codex_rollout::collect(profile.socket_, profile.guest_, std::chrono::steady_clock::now() + 2s);
    if (!verified || !verified->completed_ || *verified != final_proof) {
      return {outcome::unknown};
    }
    if (!result.recording_sha256_ || !session_codex_rollout::archive(profile.socket_, profile.guest_, profile.attempt_,
                                                                     std::chrono::steady_clock::now() + 2s)) {
      result.outcome_ = outcome::evidence_failure;
    } else {
      result.turn_ = turn_evidence{std::move(final_proof.session_), std::move(final_proof.turn_),
                                   std::move(final_proof.prompt_sha256_), final_proof.timing_};
    }
  }
  return result;
}

} // namespace centurion::capabilities::session_process
