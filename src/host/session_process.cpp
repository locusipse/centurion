/// @file
/// @brief The headless transport keeps stdout private and records only non-content terminal events.
module;

#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

module centurion.host.session_process;

import std;
import centurion.engine.crypto;
import centurion.host.session_stdout;
import impulsor.session;
import impulsor.session.local;

namespace centurion::host::session_process {
namespace {

namespace session = impulsor::session;
using namespace std::chrono_literals;

constexpr std::size_t evidence_ceiling = 2U * 1024U * 1024U;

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
      auto const code = (**exit).code_;
      if (!code && !(**exit).signal_) {
        return {outcome::unknown};
      }
      auto const output = terminal.take_stdout(id);
      if (output && output->state_ == session::stdout_state::limit_exceeded) {
        return {outcome::output_limit, code};
      }
      if (code != 0) {
        return {outcome::nonzero_exit, code};
      }
      if (!output || output->state_ == session::stdout_state::incomplete) {
        return {outcome::invalid_stdout, code};
      }
      if (output->state_ == session::stdout_state::complete) {
        session_stdout::measurements usage;
        switch (session_stdout::classify(profile.vendor_, output->bytes_, &usage)) {
        case session_stdout::outcome::completed:
          return {outcome::completed, code, {}, usage};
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

auto stop_and_confirm(session::local::local_host& terminal, std::string_view id) -> bool {
  static_cast<void>(terminal.kill(id, session::stop_signal::kill));
  auto const deadline = std::chrono::steady_clock::now() + 2s;
  do {
    auto const exit = terminal.exit_status_of(id);
    if (!exit || exit->has_value()) {
      return exit && exit->has_value() && ((**exit).code_ || (**exit).signal_);
    }
    std::this_thread::sleep_for(5ms);
  } while (std::chrono::steady_clock::now() < deadline);
  return false;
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
      profile.stdout_limit_ > evidence_ceiling || profile.recording_limit_ == 0 || profile.recording_limit_ > evidence_ceiling ||
      !profile.fixture_.is_absolute() || !profile.recording_.is_absolute() || profile.argv_.empty() ||
      !std::filesystem::path{profile.argv_.front()}.is_absolute()) {
    return {outcome::launch_failure};
  }

  auto terminal = session::local::local_host{};
  auto group    = terminal.open_empty_group("Centurion headless session");
  if (!group) {
    return {outcome::launch_failure};
  }
  auto const launched = terminal.spawn({.group_id_            = group->group_id_,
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
  auto result = wait(terminal, launched->session_id_, profile, registration);
  registration.reset();
  if ((result.outcome_ == outcome::timed_out || result.outcome_ == outcome::cancelled) &&
      !stop_and_confirm(terminal, launched->session_id_)) {
    result.outcome_ = outcome::unknown;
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

} // namespace centurion::host::session_process
