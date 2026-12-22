/// @file
/// @brief Runs bounded vendor processes through Impulsor and finalizes their evidence.
module;

#include <errno.h>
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

// How the call's processes are named: through an anchor program that the system holds responsible for them, or, where that
// cannot be, through the descendants the host sees start. Gives the mark and, for the second, why.
struct choice {
  call_processes::mark mark_{call_processes::mark::none};
  std::string          reason_{};
};

auto choose_mark(request const& profile) -> choice {
#if defined(__APPLE__)
  if (!profile.end_group_) {
    return {};
  }
  if (profile.mark_ == call_processes::mark::none) {
    return {};
  }
  auto const fallback = [](std::string_view reason) { return choice{call_processes::mark::descendant, std::string{reason}}; };
  if (profile.mark_ == call_processes::mark::descendant) {
    return fallback("forced");
  }
  if (!call_processes::responsibility_available()) {
    return fallback("symbols_missing");
  }
  if (profile.anchor_.empty() || !profile.anchor_.is_absolute() || ::access(profile.anchor_.c_str(), X_OK) != 0) {
    return fallback("anchor_missing");
  }
  if (profile.report_.empty() || !profile.report_.is_absolute()) {
    return fallback("report_missing");
  }
  if (profile.argv_.size() > 1000) {
    return fallback("argv_too_long");
  }
  return {call_processes::mark::responsibility, {}};
#else
  static_cast<void>(profile);
  return {};
#endif
}

// The anchor's arguments in front of the vendor program's own, ending at the call's deadline and 300 seconds, so that an anchor
// the host never ends does not stay for good.
auto anchored_argv(request const& profile) -> std::vector<std::string> {
  auto const left  = std::chrono::duration_cast<std::chrono::seconds>(profile.deadline_ - std::chrono::steady_clock::now());
  auto const until = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()) +
                     std::max(left, std::chrono::seconds{0}) + std::chrono::seconds{300};
  auto       words = std::vector<std::string>{profile.anchor_.string(),   "--report", profile.report_.string(),      "--host",
                                              std::to_string(::getpid()), "--until",  std::to_string(until.count()), "--"};
  words.insert(words.end(), profile.argv_.begin(), profile.argv_.end());
  return words;
}

auto vendor_outcome(outcome value) -> bool {
  return value == outcome::completed || value == outcome::blocked || value == outcome::vendor_failed ||
         value == outcome::invalid_stdout || value == outcome::nonzero_exit;
}

// Whether the anchor program failed before it could have started the vendor program, so that nothing of the call ran: no report
// file at all (@p written says whether one is there), a report without the anchor's line, or one that names a step before the
// program's own.
auto anchor_failed_before_vendor(std::optional<call_processes::anchor_report> const& report, bool written) -> bool {
  if (!report) {
    // A report that is there and cannot be read says nothing of whether the program ran: it is not run a second time.
    return !written;
  }
  if (report->vendor_exit_ || report->lost_) {
    return false;
  }
  if (!report->anchor_) {
    return true;
  }
  if (!report->failed_) {
    return false;
  }
  auto const step = report->failed_->substr(0, report->failed_->find(' '));
  return step == "pipe" || step == "spawn-anchor" || step == "disclaim" || step == "report" || step == "go";
}

/// One launch of the call, and whether it is to be made again without the anchor.
struct attempt {
  result result_;
  bool   relaunch_{false};
};

auto launch_call(request const& profile, std::optional<choice> const& forced) -> attempt;

} // namespace

auto run(request const& profile) -> result {
  auto first = launch_call(profile, std::nullopt);
  if (!first.relaunch_) {
    return std::move(first.result_);
  }
  // The anchor could not be started, so the vendor program never ran: start the call again with its descendants watched, as
  // when there is no anchor program, and say why. What the first launch recorded was the trampoline's alone.
  auto error = std::error_code{};
  std::filesystem::remove(profile.recording_, error);
  return std::move(launch_call(profile, choice{call_processes::mark::descendant, "anchor_failed"}).result_);
}

namespace {

auto launch_call(request const& profile, std::optional<choice> const& forced) -> attempt {
  if (profile.stop_.stop_requested()) {
    return attempt{{outcome::cancelled}};
  }
  if (std::chrono::steady_clock::now() >= profile.deadline_) {
    return attempt{{outcome::timed_out}};
  }
  if ((profile.vendor_ != "codex" && profile.vendor_ != "claude") || profile.stdout_limit_ == 0 ||
      profile.stdout_limit_ > stdout_ceiling || profile.recording_limit_ == 0 || profile.recording_limit_ > evidence_ceiling ||
      !profile.fixture_.is_absolute() || !profile.recording_.is_absolute() || profile.argv_.empty() ||
      !std::filesystem::path{profile.argv_.front()}.is_absolute()) {
    return attempt{{outcome::launch_failure}};
  }

  auto terminal = session::local::local_host{};
  auto group    = terminal.open_empty_group("Centurion headless session");
  if (!group) {
    return attempt{{outcome::launch_failure}};
  }
  // Before the child exists: every process of the call began after this moment.
  auto const call_began = std::chrono::system_clock::now();
  auto const mark       = forced ? *forced : choose_mark(profile);
  auto const through    = mark.mark_ == call_processes::mark::responsibility;
  if (through) {
    // A report left by an earlier call of the same name is not this call's.
    auto error = std::error_code{};
    std::filesystem::remove(profile.report_, error);
  }
  auto const argv     = through ? anchored_argv(profile) : profile.argv_;
  auto const launched = terminal.spawn({.group_id_            = group->group_id_,
                                        .label_               = "Centurion headless session",
                                        .cwd_                 = profile.fixture_,
                                        .command_             = {},
                                        .env_                 = profile.environment_,
                                        .size_                = session::size{.cols_ = 80, .rows_ = 24},
                                        .recording_path_      = profile.recording_,
                                        .argv_                = argv,
                                        .stdout_limit_        = profile.stdout_limit_,
                                        .recording_policy_    = session::recording_policy{.max_bytes_ = profile.recording_limit_},
                                        .terminal_replies_    = false,
                                        .inherit_environment_ = false});
  if (!launched) {
    auto closed = terminal.close_group(group->group_id_);
    return attempt{{closed && !launched.error().opened_ ? outcome::launch_failure : outcome::unknown}};
  }
  // With an anchor the processes it is responsible for are listed from the moment its report names it, for observation only.
  auto poll = std::optional<call_processes::responsibility_poll>{};
  if (through) {
    poll.emplace(profile.report_);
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
  // Without an anchor the call's descendants are watched from the moment the leader is known.
  auto tracker = std::optional<call_processes::tracker>{};
  if (mark.mark_ == call_processes::mark::descendant && group_leader) {
    tracker.emplace(*group_leader);
  }
  auto result         = wait(terminal, launched->session_id_, profile, registration);
  result.mark_        = mark.mark_;
  result.mark_reason_ = mark.reason_;
  // Without the leader's id nothing of the call's group is looked for: say so, so a process of the call that is still
  // running is never taken for gone.
  result.leader_unread_ = profile.end_group_ && !group_leader;
  registration.reset();
  if (result.outcome_ == outcome::timed_out || result.outcome_ == outcome::cancelled) {
    // The host ends it here, by SIGKILL, before it looks for what the call left: the status says so, so a reader can tell this
    // end from the vendor's own, and the call's leader and program are gone when the call's processes are looked for.
    result.exit_code_ = stop_and_confirm(terminal, launched->session_id_);
    if (!result.exit_code_) {
      result.outcome_ = outcome::unknown;
    }
  }
  // The group outlives its leader when a command left a process in it, and a command can leave one that is in no group or
  // session of the call. The leader's pid names the group as long as one member is there; once none is, another process may
  // take the number. So only processes that began before this moment are ended, and a process that began after it is never
  // signalled. The anchor stays alive until they are ended: what it is responsible for is named only while it lives.
  auto       relaunch = false;
  auto const ended    = std::chrono::system_clock::now();
  auto       marks    = call_processes::probe{.group_   = group_leader ? static_cast<int>(*group_leader) : 0,
                                              .started_ = call_began,
                                              .ended_   = ended,
                                              .program_ = through ? profile.anchor_ : std::filesystem::path{}};
  if (tracker) {
    marks.tracked_     = tracker->stop();
    marks.observed_    = marks.tracked_;
    marks.observation_ = call_processes::observation::tracked;
  }
  if (poll) {
    auto const watched = poll->stop();
    marks.observed_    = watched.seen_;
    marks.observation_ = call_processes::observation::polled;
    result.poll_       = watched.spent_;
  }
  if (through) {
    auto const report       = call_processes::read_report(profile.report_);
    auto       exists_error = std::error_code{};
    auto const written =
        std::filesystem::symlink_status(profile.report_, exists_error).type() != std::filesystem::file_type::not_found;
    if (report && report->anchor_) {
      marks.anchor_ = report->anchor_;
    }
    // Where the anchor could not be started the program never ran, and nothing of the call is left to find but the trampoline's
    // own: the call is made again, once, by the caller, unless it was ended from outside.
    relaunch = !forced && result.outcome_ != outcome::timed_out && result.outcome_ != outcome::cancelled &&
               anchor_failed_before_vendor(report, written);
    if (report && report->failed_) {
      result.anchor_ = call_processes::anchor_state::failed;
    } else if (!report || !report->anchor_) {
      result.anchor_ = call_processes::anchor_state::unread;
    } else if (report->lost_ || !call_processes::anchor_valid(marks)) {
      result.anchor_ = call_processes::anchor_state::lost;
    } else {
      result.anchor_ = call_processes::anchor_state::kept;
    }
    // A call whose program did not run, or whose anchor ended before the program did, has no outcome of its own.
    if (vendor_outcome(result.outcome_) &&
        (result.anchor_ == call_processes::anchor_state::unread || result.anchor_ == call_processes::anchor_state::failed ||
         (report && report->lost_ && !report->vendor_exit_))) {
      result.outcome_ = outcome::unknown;
    }
  }
  if (group_leader || marks.anchor_ || !marks.tracked_.empty()) {
    auto ending      = call_processes::end_counted(marks, profile.end_process_);
    result.found_    = std::move(ending.found_);
    result.found_by_ = std::move(ending.found_by_);
    result.start_us_ = std::move(ending.start_us_);
    result.end_      = std::move(ending.end_);
    result.gone_     = std::move(ending.gone_);
    result.left_     = std::move(ending.left_);
  }
  result.observation_ = marks.observation_;
  if (result.anchor_ == call_processes::anchor_state::kept && !call_processes::end_anchor(marks)) {
    result.anchor_ = call_processes::anchor_state::failed;
  }
  // Without the leader's id, or with an anchor that is not there, not everything of the call was looked for: say so, so a
  // process of the call that is still running is never taken for gone.
  if (through && result.anchor_ != call_processes::anchor_state::kept) {
    result.leader_unread_ = true;
  }
  if (!terminal.close_group(group->group_id_)) {
    if (result.outcome_ != outcome::unknown) {
      result.outcome_ = outcome::evidence_failure;
    }
    return attempt{std::move(result), relaunch};
  }
  result.recording_sha256_ = cast_digest(profile.recording_, profile.recording_limit_);
  if (!result.recording_sha256_ && result.outcome_ != outcome::unknown) {
    result.outcome_ = outcome::evidence_failure;
  }
  return attempt{std::move(result), relaunch};
}

} // namespace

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
