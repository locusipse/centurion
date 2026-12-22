/// @file
/// @brief Finds the processes of an agent call by its process group, session, anchor and start window, and ends them.
module;

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#include <sys/event.h>
#include <sys/proc_info.h>
#include <sys/time.h>
#endif

module centurion.capabilities.call_processes;

import std;
import centurion.process_identity;

namespace centurion::capabilities::call_processes {
namespace {

using process_identity::responsible_for;
using process_identity::unique_id;

#if defined(__APPLE__)
/// `proc_bsdinfo`'s status of a process that has ended and awaits its parent.
constexpr auto zombie = 5U;

/// The microseconds since the epoch of @p moment.
auto micros(std::chrono::system_clock::time_point moment) -> std::int64_t {
  return std::chrono::duration_cast<std::chrono::microseconds>(moment.time_since_epoch()).count();
}

auto bsd_info(int pid) -> std::optional<proc_bsdinfo> {
  auto info = proc_bsdinfo{};
  if (pid <= 1 || ::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof info) != static_cast<int>(sizeof info)) {
    return std::nullopt;
  }
  return info;
}

auto began_at(proc_bsdinfo const& info) -> std::int64_t {
  return static_cast<std::int64_t>(info.pbi_start_tvsec) * 1'000'000 + static_cast<std::int64_t>(info.pbi_start_tvusec);
}

#endif

} // namespace

#if defined(__APPLE__)
namespace {

/// The marks of a call as numbers: its group (0 for none), and the start window in microseconds since the epoch.
struct window {
  pid_t        group_;
  std::int64_t from_;
  std::int64_t to_;
};

/// The call's marks, or nothing when they name no call: a group or a session that is this process's own, or that is no real
/// one, is no mark of a call, and a call with no start, or one that ended before it began, has no window. A call with no
/// group may still have an anchor or tracked processes.
auto window_of(probe const& what) -> std::optional<window> {
  auto const group =
      what.group_ > 1 && what.group_ != ::getpgrp() && what.group_ != ::getsid(0) ? static_cast<pid_t>(what.group_) : 0;
  auto const from = micros(what.started_);
  auto const to   = micros(what.ended_);
  if ((group == 0 && !what.anchor_ && what.tracked_.empty()) || what.started_ == std::chrono::system_clock::time_point{} ||
      to < from) {
    return std::nullopt;
  }
  return window{group, from, to};
}

/// Whether @p info is a live process of the owner other than this one that began inside @p call's window.
auto ours_since_start(window const& call, proc_bsdinfo const& info) -> bool {
  return info.pbi_pid > 1 && static_cast<pid_t>(info.pbi_pid) != ::getpid() && info.pbi_uid == ::getuid() &&
         info.pbi_status != zombie && began_at(info) >= call.from_;
}

/// Whether @p info is of the owner, other than this process, and began inside the window.
auto ours_in_window(window const& call, proc_bsdinfo const& info) -> bool {
  return ours_since_start(call, info) && began_at(info) <= call.to_;
}

/// Whether the anchor is the one the report named and is still the host's own: alive, in the window, the program the host
/// started, responsible for itself.
auto anchor_ok(window const& call, probe const& what) -> bool {
  if (!what.anchor_ || what.program_.empty()) {
    return false;
  }
  auto const pid  = what.anchor_->pid_;
  auto const info = bsd_info(pid);
  if (!info || !ours_in_window(call, *info) || unique_id(pid) != std::optional{what.anchor_->unique_} ||
      responsible_for(pid) != std::optional{pid}) {
    return false;
  }
  auto       path   = std::array<char, 4096>{};
  auto const length = ::proc_pidpath(pid, path.data(), static_cast<std::uint32_t>(path.size()));
  if (length <= 0) {
    return false;
  }
  auto       error    = std::error_code{};
  auto const expected = std::filesystem::canonical(what.program_, error);
  return !error && std::filesystem::path{std::string_view{path.data(), static_cast<std::size_t>(length)}} == expected;
}

/// How @p pid is named as the call's now, as the system shows it: a process of the owner other than this one that began after
/// the call did and is the anchor's responsibility, or, if it began before the window's end, is in the call's group or session
/// or was tracked. Read afresh each time: a
/// process id may be taken by another process once the first has ended.
auto named(window const& call, probe const& what, bool anchor_valid, int pid) -> std::optional<found_by> {
  auto const info = bsd_info(pid);
  if (!info || !ours_since_start(call, *info)) {
    return std::nullopt;
  }
  // What the anchor holds responsible is named while it lives and is the one the report named, whenever the process began
  // after the call did: no process id is taken for another there, so a process a sweep round finds forked late is still ended.
  // The other marks are ids that another process may take once the first is gone, so they stop at the end of the window.
  auto const late = began_at(*info) > call.to_;
  if (what.anchor_ && what.anchor_->pid_ == pid && unique_id(pid) == std::optional{what.anchor_->unique_}) {
    return std::nullopt; // the anchor is ended by itself, after the processes it holds
  }
  if (call.group_ != 0 && !late) {
    if (static_cast<pid_t>(info->pbi_pgid) == call.group_) {
      return found_by::group;
    }
    if (::getsid(pid) == call.group_) {
      return found_by::session;
    }
  }
  if (anchor_valid && responsible_for(pid) == std::optional{what.anchor_->pid_}) {
    return found_by::responsible;
  }
  if (!what.tracked_.empty() && !late) {
    if (auto const unique = unique_id(pid)) {
      if (std::ranges::contains(what.tracked_, identity{pid, *unique})) {
        return found_by::descendant;
      }
    }
  }
  return std::nullopt;
}

} // namespace
#endif

auto name(found_by value) -> std::string_view {
  switch (value) {
  case found_by::group:
    return "group";
  case found_by::session:
    return "session";
  case found_by::responsible:
    return "responsible";
  case found_by::descendant:
    return "descendant";
  }
  return "group";
}

auto name(process_end value) -> std::string_view {
  switch (value) {
  case process_end::signalled:
    return "signalled";
  case process_end::gone_before_signal:
    return "gone_before_signal";
  case process_end::left:
    return "left";
  }
  return "left";
}

auto name(observation value) -> std::string_view {
  switch (value) {
  case observation::tracked:
    return "tracked";
  case observation::polled:
    return "polled";
  case observation::none:
    return "none";
  }
  return "none";
}

auto name(mark value) -> std::string_view {
  switch (value) {
  case mark::responsibility:
    return "responsibility";
  case mark::descendant:
    return "descendant";
  case mark::none:
    return "none";
  }
  return "none";
}

auto name(anchor_state value) -> std::string_view {
  switch (value) {
  case anchor_state::not_used:
    return "not_used";
  case anchor_state::kept:
    return "kept";
  case anchor_state::lost:
    return "lost";
  case anchor_state::unread:
    return "unread";
  case anchor_state::failed:
    return "failed";
  }
  return "not_used";
}

auto anchor_valid(probe const& what) -> bool {
#if defined(__APPLE__)
  auto const call = window_of(what);
  return call && anchor_ok(*call, what);
#else
  static_cast<void>(what);
  return false;
#endif
}

auto selected(probe const& what) -> std::vector<member> {
  auto out = std::vector<member>{};
#if defined(__APPLE__)
  auto const call = window_of(what);
  if (!call) {
    return out;
  }
  auto count = ::proc_listallpids(nullptr, 0);
  if (count <= 0) {
    return out;
  }
  auto pids = std::vector<pid_t>(static_cast<std::size_t>(count) + 64);
  count     = ::proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
  if (count <= 0) {
    return out;
  }
  pids.resize(static_cast<std::size_t>(count));
  auto const valid = anchor_ok(*call, what);
  for (auto const pid : pids) {
    if (auto const by = named(*call, what, valid, pid)) {
      auto const info = bsd_info(pid);
      out.push_back({pid, *by, info ? began_at(*info) : 0});
    }
  }
#else
  static_cast<void>(what);
#endif
  return out;
}

auto gone(probe const& what) -> std::vector<sighting> {
  auto out = std::vector<sighting>{};
#if defined(__APPLE__)
  for (auto const& seen : what.observed_) {
    auto const info = bsd_info(seen.pid_);
    if (!info || info->pbi_status == zombie || unique_id(seen.pid_) != std::optional{seen.unique_}) {
      out.push_back({seen.pid_, seen.start_us_, what.observation_});
    }
  }
#else
  static_cast<void>(what);
#endif
  return out;
}

auto members(probe const& what) -> std::vector<int> {
  auto out = std::vector<int>{};
  for (auto const& found : selected(what)) {
    out.push_back(found.pid_);
  }
  return out;
}

auto end(probe const& what, std::function<bool(int)> const& send, std::function<void()> const& after_selection)
    -> std::vector<int> {
  return end_counted(what, send, after_selection).left_;
}

auto end_counted(probe const& what, std::function<bool(int)> const& send, std::function<void()> const& after_selection)
    -> ending {
  auto const signal = send ? send : [](int pid) { return ::kill(pid, SIGKILL) == 0; };
  auto       seen   = ending{};
#if defined(__APPLE__)
  auto const call = window_of(what);
#endif
  for (auto round = 1; round <= 5; ++round) {
    auto const found = selected(what);
    if (round == 1) {
      // Read right after the first selection, so that a process is in one list: one still there was selected if the call's
      // marks name it, and one that ended since is gone and not found.
      seen.gone_ = gone(what);
      std::erase_if(seen.gone_, [&](sighting const& each) {
        return std::ranges::any_of(found, [&](member const& entry) { return entry.pid_ == each.pid_; });
      });
    }
    if (found.empty()) {
      return seen;
    }
    for (auto const& entry : found) {
      if (!std::ranges::contains(seen.found_, entry.pid_)) {
        seen.found_.push_back(entry.pid_);
        seen.found_by_.push_back(entry.by_);
        seen.start_us_.push_back(entry.start_us_);
        // Until a signal is sent it ended before it: a process that is still there after the last round is `left`.
        seen.end_.push_back(process_end::gone_before_signal);
      }
    }
    if (after_selection) {
      after_selection();
    }
    for (auto const& entry : found) {
#if defined(__APPLE__)
      // The list was read a moment ago: the process may have ended and its id been taken by one that is not the call's.
      if (!call || !named(*call, what, anchor_ok(*call, what), entry.pid_)) {
        continue;
      }
#endif
      // Only a signal that was sent counts: one the system refused leaves the process as it was, gone or left.
      if (signal(entry.pid_)) {
        seen.end_[static_cast<std::size_t>(std::ranges::find(seen.found_, entry.pid_) - seen.found_.begin())] =
            process_end::signalled;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{20 * round});
  }
  seen.left_ = members(what);
  for (auto const pid : seen.left_) {
    if (auto const at = std::ranges::find(seen.found_, pid); at != seen.found_.end()) {
      seen.end_[static_cast<std::size_t>(at - seen.found_.begin())] = process_end::left;
    }
  }
  return seen;
}

auto end_anchor(probe const& what) -> bool {
#if defined(__APPLE__)
  auto const call = window_of(what);
  if (!call || !anchor_ok(*call, what)) {
    return true;
  }
  auto const pid = what.anchor_->pid_;
  if (::kill(pid, SIGKILL) != 0 && errno != ESRCH) {
    return false;
  }
  auto const give_up = std::chrono::steady_clock::now() + std::chrono::seconds{2};
  while (true) {
    auto const info = bsd_info(pid);
    if (!info || info->pbi_status == zombie || unique_id(pid) != std::optional{what.anchor_->unique_}) {
      return true;
    }
    if (std::chrono::steady_clock::now() >= give_up) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
  }
#else
  static_cast<void>(what);
  return true;
#endif
}

auto read_report(std::filesystem::path const& path) -> std::optional<anchor_report> {
  auto const fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    return std::nullopt;
  }
  auto text = std::string{};
  {
    struct stat metadata{};
    if (::fstat(fd, &metadata) != 0 || !S_ISREG(metadata.st_mode) || metadata.st_uid != ::getuid() || metadata.st_size > 4096) {
      ::close(fd);
      return std::nullopt;
    }
    auto buffer = std::array<char, 4096>{};
    while (true) {
      auto const count = ::read(fd, buffer.data(), buffer.size());
      if (count < 0 && errno == EINTR) {
        continue;
      }
      if (count <= 0) {
        break;
      }
      text.append(buffer.data(), static_cast<std::size_t>(count));
    }
    ::close(fd);
  }
  auto report = anchor_report{};
  auto lines  = std::istringstream{text};
  auto line   = std::string{};
  while (std::getline(lines, line)) {
    auto words = std::istringstream{line};
    auto word  = std::string{};
    words >> word;
    if (word == "anchor") {
      auto pid    = 0;
      auto unique = std::uint64_t{0};
      if (!(words >> pid >> unique) || pid <= 1 || unique == 0) {
        return std::nullopt;
      }
      report.anchor_ = identity{pid, unique};
    } else if (word == "vendor-exit") {
      auto status = 0;
      if (!(words >> status)) {
        return std::nullopt;
      }
      report.vendor_exit_ = status;
    } else if (word == "anchor-lost") {
      report.lost_ = true;
    } else if (word == "failed") {
      auto step  = std::string{};
      auto error = 0;
      if (!(words >> step >> error)) {
        return std::nullopt;
      }
      report.failed_ = step + " " + std::to_string(error);
    } else if (!word.empty()) {
      return std::nullopt;
    }
  }
  return report;
}

#if defined(__APPLE__)
/// What a tracker keeps: a kqueue that wakes on each watched process's fork and exit, and the thread that reads it.
struct tracker::state {
  static constexpr std::size_t watch_limit = 1500;

  int                   queue_{-1};
  std::mutex            lock_;
  std::vector<identity> seen_;
  std::vector<pid_t>    watched_;
  std::thread           worker_;
  bool                  stopped_{false};

  /// Starts watching @p pid for forks and exits; false when it could not be (it is gone, or the limit is reached).
  auto watch(pid_t pid) -> bool {
    if (watched_.size() >= watch_limit || std::ranges::contains(watched_, pid)) {
      return std::ranges::contains(watched_, pid);
    }
    struct kevent change{};
    EV_SET(&change, static_cast<std::uintptr_t>(pid), EVFILT_PROC, EV_ADD | EV_CLEAR, NOTE_FORK | NOTE_EXIT, 0, nullptr);
    if (::kevent(queue_, &change, 1, nullptr, 0, nullptr) != 0) {
      return false;
    }
    watched_.push_back(pid);
    return true;
  }

  /// Records and watches every descendant of @p pid that the system lists now.
  void scan(pid_t pid) {
    auto count = ::proc_listchildpids(pid, nullptr, 0);
    if (count <= 0) {
      return;
    }
    auto children = std::vector<pid_t>(static_cast<std::size_t>(count) + 16);
    count         = ::proc_listchildpids(pid, children.data(), static_cast<int>(children.size() * sizeof(pid_t)));
    if (count <= 0) {
      return;
    }
    children.resize(std::min(static_cast<std::size_t>(count), children.size()));
    for (auto const child : children) {
      if (child <= 1) {
        continue;
      }
      auto const known = std::ranges::contains(watched_, child);
      if (!known) {
        // Watch first: a fork after the registration is reported, and the listing below finds the ones before it.
        static_cast<void>(watch(child));
        if (auto const unique = unique_id(child)) {
          auto const info = bsd_info(child);
          auto const mark = identity{child, *unique, info ? began_at(*info) : 0};
          if (!std::ranges::contains(seen_, mark)) {
            seen_.push_back(mark);
          }
        }
        scan(child);
      }
    }
  }

  void run() {
    auto events = std::array<struct kevent, 32>{};
    while (true) {
      auto const count = ::kevent(queue_, nullptr, 0, events.data(), static_cast<int>(events.size()), nullptr);
      if (count < 0 && errno == EINTR) {
        continue;
      }
      if (count < 0) {
        return;
      }
      auto const guard = std::lock_guard{lock_};
      for (auto index = 0; index < count; ++index) {
        auto const& event = events[static_cast<std::size_t>(index)];
        if (event.filter == EVFILT_USER) {
          return;
        }
        if (event.filter == EVFILT_PROC && (event.fflags & NOTE_FORK) != 0) {
          scan(static_cast<pid_t>(event.ident));
        }
      }
    }
  }
};

tracker::tracker(int leader) : _state(std::make_unique<state>()) {
  _state->queue_ = ::kqueue();
  if (_state->queue_ < 0) {
    return;
  }
  struct kevent wake{};
  EV_SET(&wake, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
  if (::kevent(_state->queue_, &wake, 1, nullptr, 0, nullptr) != 0) {
    ::close(std::exchange(_state->queue_, -1));
    return;
  }
  {
    auto const guard = std::lock_guard{_state->lock_};
    static_cast<void>(_state->watch(static_cast<pid_t>(leader)));
    _state->scan(static_cast<pid_t>(leader));
  }
  _state->worker_ = std::thread{[own = _state.get()] { own->run(); }};
}

tracker::tracker(tracker&&) noexcept                    = default;
auto tracker::operator=(tracker&&) noexcept -> tracker& = default;

tracker::~tracker() {
  static_cast<void>(stop());
}

auto tracker::stop() -> std::vector<identity> {
  if (!_state) {
    return {};
  }
  if (!_state->stopped_) {
    _state->stopped_ = true;
    if (_state->worker_.joinable()) {
      struct kevent trigger{};
      EV_SET(&trigger, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
      static_cast<void>(::kevent(_state->queue_, &trigger, 1, nullptr, 0, nullptr));
      _state->worker_.join();
    }
    if (_state->queue_ >= 0) {
      ::close(std::exchange(_state->queue_, -1));
    }
  }
  auto const guard = std::lock_guard{_state->lock_};
  return _state->seen_;
}
#else
struct tracker::state {};

tracker::tracker(int) : _state(std::make_unique<state>()) {
}
tracker::tracker(tracker&&) noexcept                    = default;
auto tracker::operator=(tracker&&) noexcept -> tracker& = default;
tracker::~tracker()                                     = default;

auto tracker::stop() -> std::vector<identity> {
  return {};
}
#endif

#if defined(__APPLE__)
/// What a poll keeps: the thread that lists, and what it has seen.
struct responsibility_poll::state {
  static constexpr std::size_t seen_limit = 4096;

  std::filesystem::path       report_;
  std::chrono::milliseconds   interval_;
  std::mutex                  lock_;
  std::condition_variable_any wake_;
  std::vector<identity>       seen_;
  std::chrono::milliseconds   spent_{};
  std::optional<identity>     anchor_;
  bool                        stopped_{false};
  std::jthread                worker_;

  /// Reads the anchor from the report, once it names a process that is its own responsible process.
  void find_anchor() {
    auto const report = read_report(report_);
    if (!report || !report->anchor_) {
      return;
    }
    auto const pid = report->anchor_->pid_;
    if (unique_id(pid) == std::optional{report->anchor_->unique_} && responsible_for(pid) == std::optional{pid}) {
      anchor_ = report->anchor_;
    }
  }

  /// Lists the processes of the owner that the anchor is responsible for and records each one not recorded.
  void list() {
    if (!anchor_ || unique_id(anchor_->pid_) != std::optional{anchor_->unique_}) {
      return; // the anchor has ended: its process id may be another process's now
    }
    auto count = ::proc_listallpids(nullptr, 0);
    if (count <= 0) {
      return;
    }
    auto pids = std::vector<pid_t>(static_cast<std::size_t>(count) + 64);
    count     = ::proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
    if (count <= 0) {
      return;
    }
    pids.resize(static_cast<std::size_t>(count));
    for (auto const pid : pids) {
      if (pid <= 1 || pid == anchor_->pid_ || pid == ::getpid() || responsible_for(pid) != std::optional{anchor_->pid_}) {
        continue;
      }
      auto const info = bsd_info(pid);
      auto const mark = unique_id(pid);
      if (!info || !mark || info->pbi_uid != ::getuid()) {
        continue;
      }
      auto const guard = std::lock_guard{lock_};
      if (seen_.size() < seen_limit && !std::ranges::contains(seen_, identity{pid, *mark})) {
        seen_.push_back({pid, *mark, began_at(*info)});
      }
    }
  }

  void once() {
    auto const began = std::chrono::steady_clock::now();
    if (!anchor_) {
      find_anchor();
    }
    list();
    auto const guard = std::lock_guard{lock_};
    spent_ += std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began);
  }

  void run(std::stop_token stop) {
    auto const first = std::chrono::steady_clock::now();
    while (!stop.stop_requested()) {
      once();
      // Until the report names the anchor, look again soon, for the first second only: what starts in the first moments of the
      // call is the most likely to be gone by the end, and an anchor that never names itself is not worth reading the file for
      // a hundred times a second.
      auto const soon  = !anchor_ && std::chrono::steady_clock::now() - first < std::chrono::seconds{1};
      auto const wait  = soon ? std::min(interval_, std::chrono::milliseconds{10}) : interval_;
      auto       guard = std::unique_lock{lock_};
      wake_.wait_for(guard, stop, wait, [] { return false; });
    }
    once();
  }
};

responsibility_poll::responsibility_poll(std::filesystem::path report, std::chrono::milliseconds interval)
    : _state(std::make_unique<state>()) {
  _state->report_   = std::move(report);
  _state->interval_ = interval;
  _state->worker_   = std::jthread{[own = _state.get()](std::stop_token stop) { own->run(stop); }};
}

responsibility_poll::responsibility_poll(responsibility_poll&&) noexcept                    = default;
auto responsibility_poll::operator=(responsibility_poll&&) noexcept -> responsibility_poll& = default;

responsibility_poll::~responsibility_poll() {
  static_cast<void>(stop());
}

auto responsibility_poll::stop() -> watched {
  if (!_state) {
    return {};
  }
  if (!_state->stopped_) {
    _state->stopped_ = true;
    _state->worker_.request_stop();
    _state->worker_.join();
  }
  auto const guard = std::lock_guard{_state->lock_};
  return {_state->seen_, _state->spent_};
}
#else
struct responsibility_poll::state {};

responsibility_poll::responsibility_poll(std::filesystem::path, std::chrono::milliseconds) : _state(std::make_unique<state>()) {
}
responsibility_poll::responsibility_poll(responsibility_poll&&) noexcept                    = default;
auto responsibility_poll::operator=(responsibility_poll&&) noexcept -> responsibility_poll& = default;
responsibility_poll::~responsibility_poll()                                                 = default;

auto responsibility_poll::stop() -> watched {
  return {};
}
#endif

auto signal_only_recorded(std::filesystem::path recorded, std::chrono::system_clock::time_point since,
                          std::function<void(int)> refused) -> std::function<bool(int)> {
  return [recorded = std::move(recorded), since, refused = std::move(refused)](int pid) {
    auto in    = std::ifstream{recorded};
    auto known = std::vector<int>{};
    for (auto id = 0; in >> id;) {
      known.push_back(id);
    }
    // A process id of 0 or 1 or below is no process of a test: `kill` reads 0 as the caller's own group.
    auto ok = pid > 1 && std::ranges::contains(known, pid);
#if defined(__APPLE__)
    if (ok) {
      auto const info = bsd_info(pid);
      ok              = info && micros(since) <= began_at(*info);
    }
#else
    static_cast<void>(since);
#endif
    if (!ok) {
      if (refused) {
        refused(pid);
      }
      return false;
    }
    return ::kill(pid, SIGKILL) == 0;
  };
}

} // namespace centurion::capabilities::call_processes
