/// @file
/// @brief The host's one `log stream` child: starts it, reads it as it arrives and ends it, and closes each call's window.
module;

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <os/log.h>
#endif

module centurion.capabilities.sandbox_stream;

import std;
import centurion.capabilities.sandbox_log;
import centurion.process_identity;

namespace centurion::capabilities::sandbox_stream {

using namespace std::chrono_literals;

namespace {

auto now_us() -> std::int64_t {
  return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

auto at_of(sandbox_log::denial const& each) -> std::int64_t {
  return each.time_us_ != 0 ? each.time_us_ : each.received_us_;
}

}

namespace {

constexpr auto system_supported =
#if defined(__APPLE__)
    true;
#else
    false;
#endif

auto predicate() -> std::string {
  return std::format(R"((sender == "Sandbox" AND eventMessage CONTAINS " deny(") OR (subsystem == "{}"))", sandbox_log::mark_subsystem);
}

/// Starts `log stream` with its output in a pipe, in a process group of its own.
auto launch_log() -> std::optional<hooks::child> {
#if defined(__APPLE__)
  auto ends = std::array<int, 2>{};
  if (::pipe(ends.data()) != 0) {
    return std::nullopt;
  }
  for (auto const end : ends) {
    ::fcntl(end, F_SETFD, FD_CLOEXEC);
  }
  auto actions = posix_spawn_file_actions_t{};
  auto attrs   = posix_spawnattr_t{};
  ::posix_spawn_file_actions_init(&actions);
  ::posix_spawnattr_init(&attrs);
  ::posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
  ::posix_spawn_file_actions_adddup2(&actions, ends[1], 1);
  ::posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
  ::posix_spawnattr_setpgroup(&attrs, 0);
  ::posix_spawnattr_setflags(&attrs, static_cast<short>(POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_CLOEXEC_DEFAULT));
  auto const wanted = predicate();
  auto       args   = std::vector<std::string>{"log", "stream", "--style", "ndjson", "--predicate", wanted};
  auto       argv   = std::vector<char*>{};
  for (auto& each : args) {
    argv.push_back(each.data());
  }
  argv.push_back(nullptr);
  auto       empty   = std::array<char*, 1>{nullptr};
  auto       pid     = pid_t{};
  auto const started = ::posix_spawn(&pid, "/usr/bin/log", &actions, &attrs, argv.data(), empty.data());
  ::posix_spawn_file_actions_destroy(&actions);
  ::posix_spawnattr_destroy(&attrs);
  ::close(ends[1]);
  if (started != 0) {
    ::close(ends[0]);
    return std::nullopt;
  }
  return hooks::child{.pid_ = static_cast<int>(pid), .output_ = ends[0]};
#else
  return std::nullopt;
#endif
}

auto reap_child(int pid, std::chrono::milliseconds wait) -> bool {
  auto const until = std::chrono::steady_clock::now() + wait;
  while (true) {
    auto       status = 0;
    auto const done   = ::waitpid(static_cast<pid_t>(pid), &status, WNOHANG);
    if (done == static_cast<pid_t>(pid) || (done < 0 && errno == ECHILD)) {
      return true;
    }
    if (std::chrono::steady_clock::now() >= until) {
      return false;
    }
    std::this_thread::sleep_for(5ms);
  }
}

auto identify_process(int pid) -> std::optional<sandbox_log::who> {
  auto const read = process_identity::read(pid);
  if (!read) {
    return std::nullopt;
  }
  auto seen = sandbox_log::who{.unique_ = read->unique_, .start_us_ = read->start_us_, .group_ = read->group_, .session_ = read->session_};
  if (read->responsible_) {
    seen.responsible_        = *read->responsible_;
    seen.responsible_unique_ = process_identity::unique_id(*read->responsible_).value_or(0);
  }
  return seen;
}

void write_mark(std::uint64_t sequence) {
#if defined(__APPLE__)
  static auto const subject = std::string{sandbox_log::mark_subsystem};
  static auto const log     = ::os_log_create(subject.c_str(), "window");
  os_log_with_type(log, OS_LOG_TYPE_DEFAULT, "mark %{public}llu", static_cast<unsigned long long>(sequence));
#else
  static_cast<void>(sequence);
#endif
}

} // namespace

/// One call's entry in the host's list.
struct entry {
  std::uint64_t             id_{};
  std::int64_t              began_us_{};
  bool                      running_{true};
  int                       group_{};
  std::optional<sandbox_log::call_marks> marks_{};
};

struct host::state {
  /// The stream's child as the host started it.
  struct stream {
    int pid_{};
    int output_{};
  };
  /// A time the stream was up.
  struct interval {
    std::int64_t from_{};
    std::int64_t to_{}; ///< 0 while it is up.
  };

  settings                how_;
  hooks                   through_;
  bool                    supported_{};
  std::mutex              mutex_;
  std::condition_variable wake_;
  bool                    stopping_{false};
  std::thread             thread_;
  std::optional<stream>   child_{};
  std::atomic<int>        pid_{0};
  bool                    up_{false};
  std::uint64_t           failures_{0};
  std::vector<interval>   ups_{};
  bool                    unplanned_{false};
  std::int64_t            next_start_us_{0};
  std::int64_t            last_restart_us_{0};
  std::vector<entry>      entries_{};
  std::uint64_t           next_id_{1};
  int                     running_{0};
  std::int64_t            idle_since_us_{0};
  std::deque<sandbox_log::denial>      buffer_{};
  std::int64_t            lost_after_us_{0};
  std::uint64_t           marks_written_{0};
  std::uint64_t           marks_seen_{0};

  state(settings how, hooks through) : how_(how), through_(std::move(through)) {
    supported_ = through_.supported_.value_or(system_supported);
    if (!through_.launch_) {
      through_.launch_ = launch_log;
    }
    if (!through_.send_) {
      through_.send_ = [](int pid, int signal) { return ::kill(static_cast<pid_t>(pid), signal) == 0; };
    }
    if (!through_.reap_) {
      through_.reap_ = reap_child;
    }
    if (!through_.identify_) {
      through_.identify_ = identify_process;
    }
    if (!through_.mark_) {
      through_.mark_ = write_mark;
    }
  }

  /// Whether a start of the stream may be made now.
  [[nodiscard]] auto may_start(std::int64_t now) const -> bool {
    return !unplanned_ || now >= next_start_us_;
  }

  void schedule_restart(std::int64_t now) {
    unplanned_       = true;
    auto const after = std::chrono::duration_cast<std::chrono::microseconds>(how_.restart_after_).count();
    auto const every = std::chrono::duration_cast<std::chrono::microseconds>(how_.restart_interval_).count();
    next_start_us_   = std::max(now + after, last_restart_us_ == 0 ? std::int64_t{0} : last_restart_us_ + every);
  }

  void ensure_thread(std::unique_lock<std::mutex>&) {
    if (!thread_.joinable()) {
      stopping_ = false;
      thread_   = std::thread([this] { run(); });
    }
  }

  /// Ends the child by its own id, and only while it is not reaped.
  void end_child(std::unique_lock<std::mutex>& lock, bool planned) {
    if (!child_) {
      return;
    }
    auto const mine = *child_;
    lock.unlock();
    auto reaped = through_.reap_(mine.pid_, 0ms);
    if (!reaped) {
      static_cast<void>(through_.send_(mine.pid_, SIGTERM));
      reaped = through_.reap_(mine.pid_, how_.stop_wait_);
      if (!reaped) {
        static_cast<void>(through_.send_(mine.pid_, SIGKILL));
        static_cast<void>(through_.reap_(mine.pid_, how_.stop_wait_));
      }
    }
    ::close(mine.output_);
    lock.lock();
    auto const now = now_us();
    if (up_ && !ups_.empty() && ups_.back().to_ == 0) {
      ups_.back().to_ = now;
    }
    up_ = false;
    child_.reset();
    pid_ = 0;
    if (!planned) {
      schedule_restart(now);
    }
    wake_.notify_all();
  }

  void start_child(std::unique_lock<std::mutex>& lock) {
    auto const restarting = unplanned_;
    lock.unlock();
    auto launched = through_.launch_();
    lock.lock();
    auto const now = now_us();
    if (!launched) {
      ++failures_;
      schedule_restart(now);
      wake_.notify_all();
      return;
    }
    child_ = stream{.pid_ = launched->pid_, .output_ = launched->output_};
    pid_   = launched->pid_;
    if (restarting) {
      last_restart_us_ = now;
    }
    unplanned_ = false;
    wake_.notify_all();
  }

  /// What one read of the stream gave, parsed before the host takes its lock.
  struct event {
    enum class kind { first_output, mark, denial } kind_{kind::first_output};
    std::uint64_t sequence_{};
    sandbox_log::denial denial_{};
  };

  void apply(event const& each, std::int64_t now) {
    switch (each.kind_) {
    case event::kind::first_output:
      if (!up_) {
        up_ = true;
        ups_.push_back({.from_ = now, .to_ = 0});
        if (ups_.size() > 32) {
          ups_.erase(ups_.begin());
        }
      }
      break;
    case event::kind::mark:
      marks_seen_ = std::max(marks_seen_, each.sequence_);
      break;
    case event::kind::denial:
      if (running_ == 0) {
        break;
      }
      buffer_.push_back(each.denial_);
      while (buffer_.size() > how_.buffer_) {
        lost_after_us_ = std::max(lost_after_us_, buffer_.front().received_us_);
        buffer_.pop_front();
      }
      break;
    }
    wake_.notify_all();
  }

  void run() {
    auto carry = std::string{};
    auto lock  = std::unique_lock{mutex_};
    while (!stopping_) {
      auto const now  = now_us();
      auto const idle = std::chrono::duration_cast<std::chrono::microseconds>(how_.idle_).count();
      if (child_ && running_ == 0 && idle_since_us_ != 0 && now - idle_since_us_ >= idle) {
        end_child(lock, true);
        carry.clear();
        continue;
      }
      if (!child_) {
        if (running_ > 0 && may_start(now)) {
          start_child(lock);
          carry.clear();
          continue;
        }
        wake_.wait_for(lock, how_.poll_);
        continue;
      }
      auto const output = child_->output_;
      lock.unlock();
      auto events  = std::vector<event>{};
      auto ended   = false;
      auto waiting = pollfd{.fd = output, .events = POLLIN, .revents = 0};
      if (::poll(&waiting, 1, static_cast<int>(how_.poll_.count())) > 0 &&
          (waiting.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        auto       buffer = std::array<char, 16384>{};
        auto const got    = ::read(output, buffer.data(), buffer.size());
        auto const seen   = now_us();
        if (got > 0) {
          events.push_back({});
          carry.append(buffer.data(), static_cast<std::size_t>(got));
          for (auto newline = carry.find('\n'); newline != std::string::npos; newline = carry.find('\n')) {
            auto const text = std::string_view{carry}.substr(0, newline);
            if (auto const sequence = sandbox_log::parse_mark(text)) {
              events.push_back({.kind_ = event::kind::mark, .sequence_ = *sequence});
            } else if (auto const parsed = sandbox_log::parse(text)) {
              auto made = sandbox_log::denial{.time_us_     = parsed->time_us_ != 0 ? parsed->time_us_ : seen,
                                 .received_us_ = seen,
                                 .pid_         = parsed->pid_,
                                 .operation_   = parsed->operation_,
                                 .count_       = parsed->count_,
                                 .who_         = through_.identify_(parsed->pid_)};
              events.push_back({.kind_ = event::kind::denial, .denial_ = std::move(made)});
            }
            carry.erase(0, newline + 1);
          }
          if (carry.size() > 65536) {
            carry.clear();
          }
        } else if (got == 0 || (errno != EINTR && errno != EAGAIN)) {
          ended = true;
        }
      }
      lock.lock();
      auto const applied = now_us();
      for (auto const& each : events) {
        apply(each, applied);
      }
      if (ended) {
        end_child(lock, false);
        carry.clear();
      }
    }
    if (child_) {
      end_child(lock, true);
    }
  }
};

struct host::call::data {
  std::shared_ptr<host::state> state_{};
  std::uint64_t                id_{};
  std::int64_t                 began_us_{};
  bool                         done_{false};

  data()                               = default;
  data(data const&)                    = delete;
  auto operator=(data const&) -> data& = delete;
  /// A part that was never finished lets the stream go.
  ~data() {
    if (!state_ || done_) {
      return;
    }
    auto&      shared = *state_;
    auto const lock   = std::scoped_lock{shared.mutex_};
    std::erase_if(shared.entries_, [&](entry const& each) { return each.id_ == id_; });
    if (--shared.running_ == 0) {
      shared.idle_since_us_ = now_us();
      shared.buffer_.clear();
      shared.entries_.clear();
    }
    shared.wake_.notify_all();
  }
};

host::call::call(std::unique_ptr<data> state) : _data(std::move(state)) {
}

host::call::call(call&&) noexcept = default;

auto host::call::operator=(call&&) noexcept -> call& = default;

host::call::~call() = default;

void host::call::note_group(int group) {
  if (!_data || !_data->state_ || _data->done_) {
    return;
  }
  auto const lock = std::scoped_lock{_data->state_->mutex_};
  for (auto& each : _data->state_->entries_) {
    if (each.id_ == _data->id_) {
      each.group_ = group;
    }
  }
}

auto host::call::began_us() const -> std::int64_t {
  return _data ? _data->began_us_ : 0;
}

auto host::call::finish(sandbox_log::call_marks marks) -> sandbox_log::record {
  if (!_data || !_data->state_ || _data->done_) {
    return {};
  }
  auto& shared        = *_data->state_;
  _data->done_        = true;
  auto       lock     = std::unique_lock{shared.mutex_};
  auto const id       = _data->id_;
  auto const began    = _data->began_us_;
  auto const sequence = ++shared.marks_written_;
  auto const until    = now_us();
  auto const was_up   = shared.up_;
  lock.unlock();
  shared.through_.mark_(sequence);
  lock.lock();
  if (was_up || shared.up_) {
    shared.wake_.wait_for(lock, shared.how_.mark_wait_,
                          [&] { return shared.marks_seen_ >= sequence || !shared.up_ || shared.stopping_; });
  }
  auto const arrived = shared.marks_seen_ >= sequence;
  marks.began_us_    = began;
  marks.until_us_    = until;
  for (auto& each : shared.entries_) {
    if (each.id_ == id) {
      each.running_ = false;
      each.marks_   = marks;
    }
  }
  auto calls = std::vector<sandbox_log::call_marks>{marks};
  for (auto const& each : shared.entries_) {
    if (each.id_ == id) {
      continue;
    }
    auto const end = each.marks_ ? each.marks_->until_us_ : until;
    if (each.began_us_ > until || end < began) {
      continue;
    }
    calls.push_back(each.marks_ ? *each.marks_
                                : sandbox_log::call_marks{.began_us_ = each.began_us_, .until_us_ = until, .group_ = each.group_});
  }
  auto window = std::vector<sandbox_log::denial>{};
  for (auto const& each : shared.buffer_) {
    if (at_of(each) >= began && at_of(each) <= until) {
      window.push_back(each);
    }
  }
  auto const ran = std::ranges::any_of(
      shared.ups_, [&](host::state::interval const& up) { return up.from_ <= until && (up.to_ == 0 || up.to_ >= began); });
  auto const covered = std::ranges::any_of(
      shared.ups_, [&](host::state::interval const& up) { return up.from_ <= began && (up.to_ == 0 || up.to_ >= until); });
  auto const whole = covered && arrived && shared.lost_after_us_ < began;
  auto const how = !ran ? sandbox_log::state::unavailable : (whole ? sandbox_log::state::streamed : sandbox_log::state::partial);
  auto const placed = sandbox_log::place(calls, 0, window);
  auto const made   = sandbox_log::summarize(how, placed, static_cast<std::int64_t>(calls.size()));
  if (--shared.running_ == 0) {
    shared.idle_since_us_ = now_us();
    shared.buffer_.clear();
    shared.entries_.clear();
  } else {
    auto earliest = std::numeric_limits<std::int64_t>::max();
    for (auto const& each : shared.entries_) {
      if (each.running_) {
        earliest = std::min(earliest, each.began_us_);
      }
    }
    std::erase_if(shared.entries_,
                  [&](entry const& each) { return !each.running_ && each.marks_ && each.marks_->until_us_ < earliest; });
  }
  shared.wake_.notify_all();
  return made;
}

host::host(settings how, hooks through) : _state(std::make_shared<state>(how, std::move(through))) {
}

host::~host() {
  stop();
}

void host::stop() {
  auto lock = std::unique_lock{_state->mutex_};
  if (!_state->thread_.joinable()) {
    return;
  }
  _state->stopping_ = true;
  _state->wake_.notify_all();
  auto thread = std::move(_state->thread_);
  lock.unlock();
  thread.join();
}

auto host::stream_pid() const -> std::optional<int> {
  auto const pid = _state->pid_.load();
  return pid == 0 ? std::nullopt : std::optional<int>{pid};
}

auto host::begin() -> call {
  auto made = std::make_unique<call::data>();
  if (!_state->supported_) {
    return call{std::move(made)};
  }
  auto lock = std::unique_lock{_state->mutex_};
  _state->ensure_thread(lock);
  ++_state->running_;
  _state->idle_since_us_ = 0;
  _state->wake_.notify_all();
  if (!_state->up_ && (_state->child_ || _state->may_start(now_us()))) {
    auto const failures = _state->failures_;
    _state->wake_.wait_for(lock, _state->how_.ready_wait_,
                           [&] { return _state->up_ || _state->failures_ != failures || _state->stopping_; });
  }
  made->state_    = _state;
  made->id_       = _state->next_id_++;
  made->began_us_ = now_us();
  _state->entries_.push_back({.id_ = made->id_, .began_us_ = made->began_us_});
  return call{std::move(made)};
}

auto shared() -> host& {
  static auto instance = host{};
  return instance;
}

} // namespace centurion::capabilities::sandbox_stream
