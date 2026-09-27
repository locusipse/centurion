/**
 * @file
 * @brief Implementation of the workspace execution supervisor (ADR-0058).
 */
module;

#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <uv.h>

module centurion.exec;

import centurion.crypto;
import std;

namespace centurion::exec {
namespace {

/** @brief Per-run supervisor state, referenced by every libuv callback. */
struct supervision {
  uv_loop_t  loop{};
  uv_pipe_t  out_pipe{};
  uv_pipe_t  err_pipe{};
  uv_timer_t deadline_timer{};
  uv_timer_t grace_timer{};
  uv_timer_t reap_timer{};

  std::string standard_output;
  std::string standard_error;
  std::size_t output_limit{};
  bool        output_truncated{};
  bool        error_truncated{};

  bool         exited{};
  std::int64_t exit_status{};
  int          termination_signal{};
  bool         deadline_expired{};
  bool         killed_hard{};
  pid_t        child_pid{};

  // Cancellation (launch_observer::on_output / stop). `timers_closed` guards a
  // stop arriving after the reap already stood the timers down and closed
  // them: the group is gone by then, and a closed handle must not be touched.
  const launch_observer* observer{};
  bool                   stop_requested{};
  bool                   timers_closed{};
  std::uint64_t          grace_ms{};

  std::vector<limit_outcome> limits;

  // Streamed transcript. Open for the whole run so a partial transcript exists
  // on disk if this process dies — which is the reason to stream at all, given
  // the in-memory capture is already bounded by the same ceiling.
  std::optional<std::ofstream> transcript_file;
  bool                         transcript_write_failed{};
};

/** @brief Append to a captured stream, stopping at the limit rather than growing without bound. */
/** @brief Append to the streamed transcript, remembering a failure rather than throwing. */
auto stream_transcript(supervision& state, const char* data, std::size_t length) -> void {
  if (!state.transcript_file || length == 0U) {
    return;
  }
  state.transcript_file->write(data, static_cast<std::streamsize>(length));
  // Flushed per chunk, which is the entire point of streaming: a buffered
  // stream keeps the transcript in this process's memory until close, so a
  // supervisor that died mid-run would leave an EMPTY file rather than the
  // partial transcript that is most wanted at exactly that moment. The cost is
  // one write syscall per chunk, and chunks are already bounded at 64 KiB.
  state.transcript_file->flush();
  if (!state.transcript_file->good()) {
    // Marked, never fatal: a command that is running must not be torn down
    // because we could not record what it said.
    state.transcript_write_failed = true;
  }
}

auto append_bounded(std::string& sink, bool& truncated, std::size_t limit, const char* data, std::size_t length) -> void {
  if (sink.size() >= limit) {
    truncated = true;
    return;
  }
  const auto room = limit - sink.size();
  if (length > room) {
    // Back the cut off to a character boundary. Cutting mid-sequence would
    // produce invalid UTF-8 that the command never wrote, so the ceiling would
    // be manufacturing the corruption the encoder then has to repair — and the
    // stream would be marked lossy because of our limit rather than its output.
    //
    // The chunk is appended first so the backoff sees the sequence whole: a
    // multi-byte character split across two reads is intact in `sink`, and only
    // the ceiling itself can divide it.
    sink.append(data, room);
    sink.resize(boundary_before(sink, sink.size()));
    truncated = true;
    return;
  }
  sink.append(data, length);
}

/**
 * @brief Keep stdout bytes under the ceiling and stream exactly the kept ones.
 *
 * Exactly the bytes that were KEPT reach the transcript, so the file and the
 * buffer cannot diverge, including when the ceiling's character-boundary
 * backoff drops part of a chunk.
 */
auto retain_output(supervision& state, const char* data, std::size_t length) -> void {
  const auto before = state.standard_output.size();
  append_bounded(state.standard_output, state.output_truncated, state.output_limit, data, length);
  if (state.standard_output.size() > before) {
    stream_transcript(state, state.standard_output.data() + before, state.standard_output.size() - before);
  }
}

/** @brief libuv allocation callback: a fixed per-read buffer. */
auto on_allocate(uv_handle_t* /*handle*/, std::size_t suggested, uv_buf_t* buffer) -> void {
  // A fixed ceiling rather than the suggested size: this bounds the
  // supervisor's own allocation regardless of how much the child writes.
  constexpr std::size_t chunk = 64U * 1024U;
  const auto            size  = std::min(suggested, chunk);
  buffer->base                = static_cast<char*>(std::malloc(size)); // NOLINT(cppcoreguidelines-no-malloc) — libuv's contract.
  buffer->len                 = buffer->base == nullptr ? 0 : size;
}

/** @brief The rlimit resource each ceiling maps to, and whether this platform names it. */
struct limit_binding {
  resource_limit limit;
  int            resource;
};

/** @brief Bit position of each ceiling in the child's failure mask. */
constexpr auto limit_bit(resource_limit limit) noexcept -> std::uint32_t {
  return 1U << static_cast<std::uint32_t>(limit);
}

/** @brief CPU seconds a child may run past its SIGXCPU before the hard limit kills it. */
constexpr std::uint64_t cpu_hard_limit_grace_seconds = 5U;

/**
 * @brief Apply one ceiling in the child, recording failure in `mask`.
 *
 * Runs AFTER fork and BEFORE exec, so it may call nothing that is not
 * async-signal-safe. `setrlimit` is; allocation and formatting are not, which
 * is why a failure is reported as a bit rather than as a message.
 */
auto apply_limit(std::uint32_t& mask, resource_limit limit, int resource, std::uint64_t value,
                 std::uint64_t hard_margin = 0U) noexcept -> void {
  ::rlimit bound{};
  bound.rlim_cur = static_cast<::rlim_t>(value);
  bound.rlim_max = static_cast<::rlim_t>(value > std::numeric_limits<std::uint64_t>::max() - hard_margin
                                             ? std::numeric_limits<std::uint64_t>::max()
                                             : value + hard_margin);
  if (::setrlimit(resource, &bound) != 0) {
    mask |= limit_bit(limit);
  }
}

/** @brief Apply every ceiling the request set. @return Mask of the ones the kernel refused. */
auto apply_limits(const resource_limits& limits) noexcept -> std::uint32_t {
  std::uint32_t refused = 0U;
  if (limits.cpu_time_) {
    // The ceiling is the SOFT limit; the hard limit sits a grace period above
    // it. At the soft limit both Linux and macOS send SIGXCPU, which names the
    // cause. With soft equal to hard, Linux checks the hard limit first and
    // sends SIGKILL instead, indistinguishable from any other kill. A child that
    // ignores SIGXCPU still reaches the hard limit and is killed there, so the
    // grace bounds how long it can outrun its ceiling (ADR-0066).
    apply_limit(refused, resource_limit::cpu_time, RLIMIT_CPU, static_cast<std::uint64_t>(limits.cpu_time_->count()),
                cpu_hard_limit_grace_seconds);
  }
  if (limits.address_space_bytes_) {
    // macOS refuses this outright with EINVAL, where RLIMIT_AS is an alias for
    // RLIMIT_RSS. The refusal is reported rather than hidden: a caller that
    // asked for an address-space ceiling and did not get one should be able to
    // find that out from the record.
    apply_limit(refused, resource_limit::address_space, RLIMIT_AS, *limits.address_space_bytes_);
  }
  if (limits.descriptors_) {
    apply_limit(refused, resource_limit::descriptors, RLIMIT_NOFILE, *limits.descriptors_);
  }
  if (limits.processes_) {
    apply_limit(refused, resource_limit::processes, RLIMIT_NPROC, *limits.processes_);
  }
  return refused;
}

/**
 * @brief Close every descriptor above stderr except `keep`, in the child.
 *
 * `uv_spawn` did this for us and the fork/exec path must not lose it: a
 * descriptor the daemon left open without `FD_CLOEXEC` — a database file, a
 * listening socket, a credential — would otherwise be handed to a command that
 * has no business holding it. Relying on every opener in the process to have
 * set `FD_CLOEXEC` is not a containment boundary; closing them here is.
 *
 * Async-signal-safe: `getrlimit` and `close` are, and nothing here allocates.
 */
auto close_inherited_descriptors(int keep) noexcept -> void {
  ::rlimit open_files{};
  auto     ceiling = static_cast<long>(4096);
  if (::getrlimit(RLIMIT_NOFILE, &open_files) == 0 && open_files.rlim_cur != RLIM_INFINITY) {
    ceiling = static_cast<long>(open_files.rlim_cur);
  }
  // Bounded so an unlimited or absurd ceiling cannot turn this into a very long
  // loop between fork and exec.
  constexpr long upper = 1L << 16U;
  ceiling              = std::min(ceiling, upper);
  for (long descriptor = STDERR_FILENO + 1; descriptor < ceiling; ++descriptor) {
    if (static_cast<int>(descriptor) != keep) {
      ::close(static_cast<int>(descriptor));
    }
  }
}

/** @brief Write exactly `length` bytes, retrying a short write. Async-signal-safe. */
auto write_fully(int descriptor, const void* data, std::size_t length) noexcept -> void {
  const auto* cursor    = static_cast<const unsigned char*>(data);
  std::size_t remaining = length;
  while (remaining > 0U) {
    const auto written = ::write(descriptor, cursor, remaining);
    if (written <= 0) {
      if (errno == EINTR) {
        continue;
      }
      return;
    }
    cursor += written;
    remaining -= static_cast<std::size_t>(written);
  }
}

/** @brief Read up to `length` bytes, retrying a short read. */
auto read_fully(int descriptor, void* data, std::size_t length) -> std::size_t {
  auto*       cursor = static_cast<unsigned char*>(data);
  std::size_t filled = 0U;
  while (filled < length) {
    const auto got = ::read(descriptor, cursor + filled, length - filled);
    if (got == 0) {
      break;
    }
    if (got < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    filled += static_cast<std::size_t>(got);
  }
  return filled;
}

/** @brief Close a handle if it is not already closing. */
auto close_handle(uv_handle_t* handle) -> void {
  if (handle != nullptr && uv_is_closing(handle) == 0) {
    uv_close(handle, nullptr);
  }
}

/**
 * @brief Whether any member of the group is still running.
 *
 * `kill(-pgid, 0)` delivers no signal and reports whether the group exists.
 * `ESRCH` is the only answer that proves it gone; `EPERM` means something is
 * there that we may not signal, which is still a survivor. Anything else is
 * treated as a survivor too, because the unconfirmed direction is the safe one
 * — claiming a group is dead when it is not is what lets a second command into
 * a workspace the first is still writing to.
 */
auto group_survives(pid_t child_pid) noexcept -> bool {
  if (child_pid <= 0) {
    return false;
  }
  if (::kill(-child_pid, 0) == 0) {
    return true;
  }
  return errno != ESRCH;
}

/** @brief Name of the marker written into every scratch directory this supervisor creates. */
constexpr std::string_view scratch_marker = ".centurion-attempt-scratch";

/** @brief Create one scratch directory, refusing a path that already exists. */
auto create_one_scratch(const std::filesystem::path& directory) -> std::expected<void, error> {
  std::error_code failure;
  if (std::filesystem::exists(directory, failure)) {
    // The refusal IS the safety property. A caller that passed a real home
    // directory or a workspace gets an error instead of having it removed when
    // the attempt ends.
    return std::unexpected(error{.code_    = error_code::invalid_request,
                                 .message_ = std::format("attempt scratch '{}' already exists; the supervisor creates "
                                                         "the scratch it is allowed to remove",
                                                         directory.string())});
  }
  if (!std::filesystem::create_directories(directory, failure) || failure) {
    return std::unexpected(error{.code_    = error_code::supervisor,
                                 .message_ = std::format("cannot create attempt scratch '{}'", directory.string())});
  }
  std::ofstream marker(directory / scratch_marker);
  if (!marker.is_open()) {
    return std::unexpected(
        error{.code_ = error_code::supervisor, .message_ = std::format("cannot mark attempt scratch '{}'", directory.string())});
  }
  return {};
}

/** @brief Remove one scratch directory, only when it carries the marker. */
auto remove_one_scratch(const std::filesystem::path& directory) -> std::expected<void, error> {
  std::error_code failure;
  if (!std::filesystem::exists(directory, failure)) {
    // Already gone is the caller's goal, so it is success rather than an error
    // to report on a path nobody is waiting for.
    return {};
  }
  if (!std::filesystem::exists(directory / scratch_marker, failure)) {
    // The path no longer means what the caller thinks. Deleting it anyway is
    // the worst available response, so it is left alone and reported.
    return std::unexpected(
        error{.code_    = error_code::invalid_request,
              .message_ = std::format("refusing to remove '{}': it carries no attempt-scratch marker", directory.string())});
  }
  std::filesystem::remove_all(directory, failure);
  if (failure) {
    return std::unexpected(error{.code_    = error_code::supervisor,
                                 .message_ = std::format("cannot remove attempt scratch '{}'", directory.string())});
  }
  return {};
}

/** @brief End the child's whole process group, not just the child. */
auto terminate_group(supervision& state, int signal_number) -> void {
  if (state.child_pid <= 0) {
    return;
  }
  // NEGATIVE pid: the process group. A command that spawned children of its
  // own would otherwise keep them running after the supervisor reported the
  // command finished, and they would hold the workspace and its output pipes.
  ::kill(-static_cast<pid_t>(state.child_pid), signal_number);
  // The direct child too, in case it created its own group despite DETACHED.
  ::kill(static_cast<pid_t>(state.child_pid), signal_number);
}

/** @brief The grace period's end: SIGKILL whatever of the group is left. */
auto on_grace(uv_timer_t* timer) -> void {
  auto* self = static_cast<supervision*>(timer->loop->data);
  if (!self->exited || group_survives(self->child_pid)) {
    self->killed_hard = true;
    terminate_group(*self, SIGKILL);
  }
}

/**
 * @brief End the group at the caller's request, exactly as a deadline would.
 *
 * The deadline stands down (this is not a timeout), the group gets SIGTERM,
 * and the grace timer is re-armed from now so SIGKILL follows `grace` later.
 * Idempotent, and a no-op once the deadline has already fired or the group is
 * gone.
 */
auto request_stop(supervision& state) -> void {
  if (state.stop_requested || state.deadline_expired || state.timers_closed) {
    return;
  }
  state.stop_requested = true;
  uv_timer_stop(&state.deadline_timer);
  terminate_group(state, SIGTERM);
  uv_timer_start(&state.grace_timer, on_grace, state.grace_ms, 0);
}

} // namespace

auto create_attempt_scratch(const attempt_scratch& scratch) -> std::expected<void, error> {
  if (auto home = create_one_scratch(scratch.home_); !home) {
    return home;
  }
  if (auto temp = create_one_scratch(scratch.temp_); !temp) {
    // The home directory was created a moment ago and is ours, so removing it
    // leaves no half-made scratch behind for the next attempt to inherit.
    static_cast<void>(remove_one_scratch(scratch.home_));
    return temp;
  }
  return {};
}

auto remove_attempt_scratch(const attempt_scratch& scratch) -> std::expected<void, error> {
  auto home = remove_one_scratch(scratch.home_);
  auto temp = remove_one_scratch(scratch.temp_);
  // Both are attempted before either failure is reported: leaving the second
  // behind because the first refused would be a second leak caused by the
  // first.
  if (!home) {
    return home;
  }
  return temp;
}

auto classify_run(const command_outcome& outcome, std::optional<std::chrono::milliseconds> terminal_object_seen) -> run_result {
  run_result result;
  result.termination_ = outcome.termination_;

  // A terminal object seen at all was, by construction, seen before the
  // supervisor stopped reading — and the supervisor stops reading when the
  // deadline ends the group. So its presence IS the "before the deadline"
  // test; the timestamp is carried for the caller's own records.
  result.succeeded_ = terminal_object_seen.has_value();

  if (outcome.termination_ == termination_confirmation::unconfirmed) {
    // Outranks both other answers: a survivor still holding the workspace is
    // what decides whether the caller may do anything else at all. The success
    // is not erased, it stays in `succeeded_`.
    result.classification_ = run_classification::termination_unconfirmed;
    return result;
  }

  // An agent that printed its result and then declined to exit has still done
  // the work. Calling that a timeout would discard a real result and invite a
  // retry that repeats the effect.
  // A run the caller stopped is not a timeout: nothing ran out of time, and a
  // caller that stopped it (a refusal it recognised, a cancelled activity)
  // must not be told to retry as if one had.
  result.classification_ = result.succeeded_                                ? run_classification::succeeded
                           : outcome.disposition_ == disposition::cancelled ? run_classification::cancelled
                                                                            : run_classification::timeout;
  return result;
}

auto default_limits(workload_kind kind) noexcept -> resource_limits {
  // No address-space ceiling for either kind: it is measured in mappings
  // rather than in memory used, so a runtime that reserves a large arena up
  // front dies under a limit that reads as generous. It stays opt-in.
  switch (kind) {
  case workload_kind::provider_agent:
    // An agent spawns tools and holds many connections; doing so is its normal
    // behaviour rather than a symptom, so its ceilings are higher than a plain
    // command's. They are still ceilings: a runaway is bounded, just further out.
    return resource_limits{
        .cpu_time_            = std::chrono::seconds{900},
        .address_space_bytes_ = std::nullopt,
        .descriptors_         = 4096U,
        .processes_           = 512U,
    };
  case workload_kind::command:
    break;
  }
  return resource_limits{
      .cpu_time_            = std::chrono::seconds{120},
      .address_space_bytes_ = std::nullopt,
      .descriptors_         = 256U,
      .processes_           = 64U,
  };
}

auto validate(const command_request& request) -> std::expected<void, error> {
  if (request.executable_.empty() || !request.executable_.is_absolute()) {
    return std::unexpected(error{.code_    = error_code::invalid_request,
                                 .message_ = std::format("executable must be an absolute path, got '{}'; this "
                                                         "supervisor never searches PATH",
                                                         request.executable_.string())});
  }
  std::error_code failure;
  if (!std::filesystem::is_directory(request.working_directory_, failure)) {
    return std::unexpected(
        error{.code_    = error_code::invalid_request,
              .message_ = std::format("working directory '{}' is not a directory", request.working_directory_.string())});
  }
  for (const auto& entry : request.environment_) {
    if (entry.name_.empty() || entry.name_.contains('=')) {
      return std::unexpected(error{.code_    = error_code::invalid_request,
                                   .message_ = std::format("environment name '{}' is not a variable name", entry.name_)});
    }
  }
  if (request.output_limit_ == 0) {
    return std::unexpected(error{.code_ = error_code::invalid_request, .message_ = "output limit must be greater than zero"});
  }
  if (request.deadline_ <= std::chrono::milliseconds::zero()) {
    return std::unexpected(error{.code_ = error_code::invalid_request, .message_ = "deadline must be greater than zero"});
  }
  return {};
}

auto run(const command_request& request) -> std::expected<command_outcome, error> {
  return run(request, launch_observer{});
}

auto run(const command_request& request, const launch_observer& observer) -> std::expected<command_outcome, error> {
  if (auto checked = validate(request); !checked) {
    return std::unexpected(checked.error());
  }

  // Before ANYTHING is forked. A failure here aborts the launch, which is what
  // keeps "no intent record" a proof that the command never ran.
  if (observer.before_spawn) {
    if (auto admitted = observer.before_spawn(); !admitted) {
      return std::unexpected(error{.code_    = error_code::invalid_request,
                                   .message_ = std::format("launch refused before spawn: {}", admitted.error())});
    }
  }

  // Created after intent is admitted and before anything is forked, so a
  // refused launch leaves no scratch behind.
  if (request.scratch_) {
    if (auto made = create_attempt_scratch(*request.scratch_); !made) {
      return std::unexpected(made.error());
    }
  }
  // Removed on EVERY path out of this function — success, failure, deadline,
  // spawn failure — rather than at each return site, because a path added
  // later would otherwise silently start leaking the attempt's scratch.
  const auto scratch_guard = std::unique_ptr<const command_request, void (*)(const command_request*)>(
      request.scratch_ ? &request : nullptr, [](const command_request* owner) {
        if (owner != nullptr && owner->scratch_) {
          static_cast<void>(remove_attempt_scratch(*owner->scratch_));
        }
      });

  auto state          = std::make_unique<supervision>();
  state->output_limit = request.output_limit_;

  if (request.transcript_) {
    const auto path = request.transcript_->directory_ / request.transcript_->object_key_;
    state->transcript_file.emplace(path, std::ios::binary | std::ios::trunc);
    if (!state->transcript_file->is_open()) {
      // Marked, not fatal. Refusing to run a command because its transcript
      // could not be opened would trade a recorded effect for no effect at
      // all, and the caller asked for the command, not for the file.
      state->transcript_file.reset();
      state->transcript_write_failed = true;
    }
  }

  if (uv_loop_init(&state->loop) != 0) {
    return std::unexpected(error{.code_ = error_code::supervisor, .message_ = "cannot initialize the supervisor loop"});
  }
  state->loop.data = state.get();
  state->observer  = &observer;

  uv_pipe_init(&state->loop, &state->out_pipe, 0);
  uv_pipe_init(&state->loop, &state->err_pipe, 0);
  state->out_pipe.data = state.get();
  state->err_pipe.data = state.get();

  // argv[0] is the executable itself; the caller's arguments follow literally.
  std::vector<std::string> argv_storage;
  argv_storage.reserve(request.arguments_.size() + 1);
  argv_storage.push_back(request.executable_.string());
  for (const auto& argument : request.arguments_) {
    argv_storage.push_back(argument);
  }
  std::vector<char*> argv;
  argv.reserve(argv_storage.size() + 1);
  for (auto& argument : argv_storage) {
    argv.push_back(argument.data());
  }
  argv.push_back(nullptr);

  // The child's COMPLETE environment: nothing is inherited. libuv treats a
  // non-null `env` as the whole environment, which is exactly the contract.
  std::vector<std::string> env_storage;
  env_storage.reserve(request.environment_.size() + 2U);
  for (const auto& entry : request.environment_) {
    env_storage.push_back(std::format("{}={}", entry.name_, entry.value_));
  }
  if (request.scratch_) {
    // The only entries this supervisor adds to an otherwise closed
    // environment. The caller cannot name them: the supervisor is what creates
    // these directories, and a command that wrote into the daemon's own HOME
    // would leave state the next attempt could read.
    env_storage.push_back(std::format("HOME={}", request.scratch_->home_.string()));
    env_storage.push_back(std::format("TMPDIR={}", request.scratch_->temp_.string()));
  }
  std::vector<char*> env;
  env.reserve(env_storage.size() + 1);
  for (auto& entry : env_storage) {
    env.push_back(entry.data());
  }
  env.push_back(nullptr);

  const auto working_directory = request.working_directory_.string();
  const auto executable_path   = argv_storage.front();

  // Pipes are created HERE rather than by libuv, because the child must be
  // forked by us: `uv_spawn` forks internally and exposes no window between
  // fork and exec, which is the only place a per-child ceiling can be
  // established. Everything else about the contract is unchanged, and the
  // cases in tests/exec pin it.
  std::array<int, 2> out_fds{-1, -1};
  std::array<int, 2> err_fds{-1, -1};
  std::array<int, 2> status_fds{-1, -1};
  const auto         close_fd = [](int& descriptor) {
    if (descriptor >= 0) {
      ::close(descriptor);
      descriptor = -1;
    }
  };
  const auto close_all = [&] {
    close_fd(out_fds[0]);
    close_fd(out_fds[1]);
    close_fd(err_fds[0]);
    close_fd(err_fds[1]);
    close_fd(status_fds[0]);
    close_fd(status_fds[1]);
  };
  if (::pipe(out_fds.data()) != 0 || ::pipe(err_fds.data()) != 0 || ::pipe(status_fds.data()) != 0) {
    close_all();
    close_handle(reinterpret_cast<uv_handle_t*>(&state->out_pipe));
    close_handle(reinterpret_cast<uv_handle_t*>(&state->err_pipe));
    uv_run(&state->loop, UV_RUN_DEFAULT);
    uv_loop_close(&state->loop);
    return std::unexpected(error{.code_ = error_code::supervisor, .message_ = "cannot create supervisor pipes"});
  }
  // The status pipe closes on exec, which is how the parent learns the exec
  // succeeded: anything still readable afterwards is a pre-exec report.
  ::fcntl(status_fds[1], F_SETFD, FD_CLOEXEC);

  const auto started = std::chrono::steady_clock::now();
  const auto child   = ::fork();
  if (child < 0) {
    close_all();
    close_handle(reinterpret_cast<uv_handle_t*>(&state->out_pipe));
    close_handle(reinterpret_cast<uv_handle_t*>(&state->err_pipe));
    uv_run(&state->loop, UV_RUN_DEFAULT);
    uv_loop_close(&state->loop);
    return std::unexpected(error{.code_    = error_code::spawn_failed,
                                 .message_ = std::format("cannot fork to run {}: {}", executable_path, std::strerror(errno))});
  }

  if (child == 0) {
    // ---- CHILD ----
    // Async-signal-safe calls only from here to execve: no allocation, no
    // formatting, no locking. Everything this needs was built before the fork.
    ::setsid(); // Its own session and group, so a deadline can end the GROUP.

    // Default dispositions and an empty mask, as posix_spawn's SETSIGDEF and
    // SETSIGMASK would give. An ignored disposition and a blocked mask both
    // survive execve: the daemon ignores SIGPIPE so a closed client cannot
    // kill it, and a command inheriting that would get EPIPE where a pipeline
    // expects to die; a blocked SIGTERM would make the deadline's SIGTERM a
    // no-op. sigaction and sigprocmask are async-signal-safe.
    {
      struct sigaction default_action{};
      default_action.sa_handler = SIG_DFL;
      sigemptyset(&default_action.sa_mask);
      for (int signal_number = 1; signal_number < NSIG; ++signal_number) {
        if (signal_number != SIGKILL && signal_number != SIGSTOP) {
          ::sigaction(signal_number, &default_action, nullptr);
        }
      }
      sigset_t empty;
      sigemptyset(&empty);
      ::sigprocmask(SIG_SETMASK, &empty, nullptr);
    }

    if (::dup2(out_fds[1], STDOUT_FILENO) < 0 || ::dup2(err_fds[1], STDERR_FILENO) < 0) {
      const int failure = errno;
      write_fully(status_fds[1], &failure, sizeof(failure));
      ::_exit(127);
    }
    // stdin is /dev/null: a supervised command is never interactive, and
    // leaving fd 0 closed makes a child's first open() land on it.
    const int null_fd = ::open("/dev/null", O_RDONLY);
    if (null_fd >= 0) {
      ::dup2(null_fd, STDIN_FILENO);
      if (null_fd > STDERR_FILENO) {
        ::close(null_fd);
      }
    }
    ::close(out_fds[0]);
    ::close(out_fds[1]);
    ::close(err_fds[0]);
    ::close(err_fds[1]);
    ::close(status_fds[0]);
    // Everything else the daemon had open goes too, except the status pipe we
    // still need to report through. See the helper for why this is not left to
    // whoever opened those descriptors.
    close_inherited_descriptors(status_fds[1]);

    if (::chdir(working_directory.c_str()) != 0) {
      const int failure = errno;
      write_fully(status_fds[1], &failure, sizeof(failure));
      ::_exit(127);
    }

    // Ceilings go on LAST, after the descriptor sweep: lowering RLIMIT_NOFILE
    // first would shrink the range that sweep walks and leave descriptors
    // above the new ceiling open in the child.
    const std::uint32_t refused = apply_limits(request.limits_);
    write_fully(status_fds[1], &refused, sizeof(refused));

    ::execve(executable_path.c_str(), argv.data(), env.data());
    const int failure = errno;
    write_fully(status_fds[1], &failure, sizeof(failure));
    ::_exit(127);
  }

  // ---- PARENT ----
  state->child_pid = child;

  // Immediately: attesting a process start reads a marker that exists only
  // while the process does. This runs before the pipes are adopted and before
  // any other parent-side work that could fail or block.
  if (observer.after_spawn) {
    observer.after_spawn(static_cast<std::int64_t>(child));
  }
  close_fd(out_fds[1]);
  close_fd(err_fds[1]);
  close_fd(status_fds[1]);

  // The child reports its pre-exec outcome before execing: first the mask of
  // ceilings the kernel refused, then — only if something went wrong — the
  // errno that stopped it. A successful exec closes the pipe after the mask.
  std::uint32_t refused_mask = 0U;
  int           child_errno  = 0;
  const auto    mask_bytes   = read_fully(status_fds[0], &refused_mask, sizeof(refused_mask));
  if (mask_bytes == sizeof(refused_mask)) {
    int reported = 0;
    if (read_fully(status_fds[0], &reported, sizeof(reported)) == sizeof(reported)) {
      child_errno = reported;
    }
  }
  close_fd(status_fds[0]);

  if (child_errno != 0) {
    // The child never became the command. Reap it so it cannot linger, and
    // report a spawn failure rather than an outcome: nothing ran.
    int discarded = 0;
    ::waitpid(child, &discarded, 0);
    close_fd(out_fds[0]);
    close_fd(err_fds[0]);
    close_handle(reinterpret_cast<uv_handle_t*>(&state->out_pipe));
    close_handle(reinterpret_cast<uv_handle_t*>(&state->err_pipe));
    uv_run(&state->loop, UV_RUN_DEFAULT);
    uv_loop_close(&state->loop);
    return std::unexpected(error{.code_    = error_code::spawn_failed,
                                 .message_ = std::format("cannot start {}: {}", executable_path, std::strerror(child_errno))});
  }

  // Record what each requested ceiling actually did. A refused limit is kept
  // with `applied_` false rather than dropped, so the record distinguishes
  // "not asked for" from "asked for and refused".
  const auto note_limit = [&](resource_limit limit, bool requested) {
    if (requested) {
      state->limits.push_back(limit_outcome{.limit_ = limit, .applied_ = (refused_mask & limit_bit(limit)) == 0U});
    }
  };
  note_limit(resource_limit::cpu_time, request.limits_.cpu_time_.has_value());
  note_limit(resource_limit::address_space, request.limits_.address_space_bytes_.has_value());
  note_limit(resource_limit::descriptors, request.limits_.descriptors_.has_value());
  note_limit(resource_limit::processes, request.limits_.processes_.has_value());

  if (uv_pipe_open(&state->out_pipe, out_fds[0]) != 0 || uv_pipe_open(&state->err_pipe, err_fds[0]) != 0) {
    terminate_group(*state, SIGKILL);
    int discarded = 0;
    ::waitpid(child, &discarded, 0);
    close_handle(reinterpret_cast<uv_handle_t*>(&state->out_pipe));
    close_handle(reinterpret_cast<uv_handle_t*>(&state->err_pipe));
    uv_run(&state->loop, UV_RUN_DEFAULT);
    uv_loop_close(&state->loop);
    return std::unexpected(error{.code_ = error_code::supervisor, .message_ = "cannot adopt the child's output pipes"});
  }

  const auto on_read = [](uv_stream_t* stream, ssize_t count, const uv_buf_t* buffer) {
    auto*      self   = static_cast<supervision*>(stream->loop->data);
    const bool is_out = stream == reinterpret_cast<uv_stream_t*>(&self->out_pipe);
    if (count > 0) {
      // Offered BEFORE retention, so the observer sees bytes past the limit.
      if (is_out && self->observer != nullptr && self->observer->on_output &&
          !self->observer->on_output(std::string_view(buffer->base, static_cast<std::size_t>(count)))) {
        request_stop(*self);
      }
      // Rewritten, when the caller asked, before anything is kept: the
      // retained buffer, the staged file and its digest then agree on the
      // same redacted bytes.
      if (is_out && self->observer != nullptr && self->observer->redact_output) {
        const auto kept = self->observer->redact_output(std::string_view(buffer->base, static_cast<std::size_t>(count)), false);
        retain_output(*self, kept.data(), kept.size());
      } else if (is_out) {
        retain_output(*self, buffer->base, static_cast<std::size_t>(count));
      } else {
        append_bounded(self->standard_error, self->error_truncated, self->output_limit, buffer->base,
                       static_cast<std::size_t>(count));
      }
    } else if (count < 0) {
      if (is_out && self->observer != nullptr && self->observer->redact_output) {
        // End of stream: whatever the redaction held back is released now.
        const auto rest = self->observer->redact_output({}, true);
        retain_output(*self, rest.data(), rest.size());
      }
      uv_read_stop(stream);
      close_handle(reinterpret_cast<uv_handle_t*>(stream));
    }
    std::free(buffer->base); // NOLINT(cppcoreguidelines-no-malloc) — paired with on_allocate.
  };
  uv_read_start(reinterpret_cast<uv_stream_t*>(&state->out_pipe), on_allocate, on_read);
  uv_read_start(reinterpret_cast<uv_stream_t*>(&state->err_pipe), on_allocate, on_read);

  uv_timer_init(&state->loop, &state->deadline_timer);
  uv_timer_init(&state->loop, &state->grace_timer);
  uv_timer_init(&state->loop, &state->reap_timer);
  state->deadline_timer.data = state.get();
  state->grace_timer.data    = state.get();
  state->reap_timer.data     = state.get();

  // Reaping is polled rather than driven by SIGCHLD. libuv's own child
  // handling went with `uv_spawn`, and installing a SIGCHLD handler here would
  // reach beyond this supervisor into the host process that embeds it — a
  // library has no business claiming a process-wide signal. The interval is
  // short enough that a fast command is not noticeably delayed.
  uv_timer_start(
      &state->reap_timer,
      [](uv_timer_t* timer) {
        auto* self = static_cast<supervision*>(timer->loop->data);
        if (self->observer != nullptr && self->observer->stop.stop_requested()) {
          request_stop(*self);
        }
        if (!self->exited) {
          int        status = 0;
          const auto reaped = ::waitpid(self->child_pid, &status, WNOHANG);
          if (reaped != self->child_pid) {
            return;
          }
          self->exited = true;
          if (WIFEXITED(status)) {
            self->exit_status = WEXITSTATUS(status);
          } else if (WIFSIGNALED(status)) {
            self->termination_signal = WTERMSIG(status);
          }
        }
        // The deadline and its grace own the GROUP, not the direct child
        // (ADR-0058). A member that outlived the child, such as a helper that
        // ignored SIGTERM, still holds the output pipes, and only these timers
        // can end it. They stand down once nothing of the group is left.
        if (group_survives(self->child_pid)) {
          return;
        }
        self->timers_closed = true;
        uv_timer_stop(&self->deadline_timer);
        uv_timer_stop(&self->grace_timer);
        uv_timer_stop(timer);
        close_handle(reinterpret_cast<uv_handle_t*>(&self->deadline_timer));
        close_handle(reinterpret_cast<uv_handle_t*>(&self->grace_timer));
        close_handle(reinterpret_cast<uv_handle_t*>(timer));
      },
      5, 5);

  // Deadline: end the GROUP politely, then hard if it is still there. The
  // grace period is bounded so a child that ignores SIGTERM cannot hold the
  // supervisor open indefinitely.
  const auto grace_ms = static_cast<std::uint64_t>(request.termination_grace_.count());
  uv_timer_start(
      &state->deadline_timer,
      [](uv_timer_t* timer) {
        auto* self             = static_cast<supervision*>(timer->loop->data);
        self->deadline_expired = true;
        terminate_group(*self, SIGTERM);
      },
      static_cast<std::uint64_t>(request.deadline_.count()), 0);

  // The grace timer is armed alongside the deadline rather than from inside
  // its callback: arming a timer from another timer's callback on the same
  // loop is legal but makes the ordering harder to reason about, and this
  // needs no dynamic decision — SIGKILL is due at deadline + grace.
  state->grace_ms = grace_ms;
  uv_timer_start(&state->grace_timer, on_grace, static_cast<std::uint64_t>(request.deadline_.count()) + grace_ms, 0);

  uv_run(&state->loop, UV_RUN_DEFAULT);

  close_handle(reinterpret_cast<uv_handle_t*>(&state->out_pipe));
  close_handle(reinterpret_cast<uv_handle_t*>(&state->err_pipe));
  close_handle(reinterpret_cast<uv_handle_t*>(&state->deadline_timer));
  close_handle(reinterpret_cast<uv_handle_t*>(&state->grace_timer));
  close_handle(reinterpret_cast<uv_handle_t*>(&state->reap_timer));
  uv_run(&state->loop, UV_RUN_NOWAIT);
  uv_loop_close(&state->loop);

  // The loop can end with the child still unreaped: its pipes close when the
  // last writer goes, and a deadline may have ended the group moments before.
  // Waiting here is what keeps a zombie from outliving the supervisor.
  if (!state->exited && state->child_pid > 0) {
    int status = 0;
    if (::waitpid(state->child_pid, &status, 0) == state->child_pid) {
      state->exited = true;
      if (WIFEXITED(status)) {
        state->exit_status = WEXITSTATUS(status);
      } else if (WIFSIGNALED(status)) {
        state->termination_signal = WTERMSIG(status);
      }
    }
  }

  // A force termination is only confirmed when nothing of the group is left.
  // The check happens after the reap so the direct child is already gone and
  // what remains, if anything, is a descendant that outlived the signal.
  auto confirmation = termination_confirmation::not_required;
  if (state->killed_hard) {
    confirmation = group_survives(state->child_pid) ? termination_confirmation::unconfirmed : termination_confirmation::confirmed;
  }

  const auto finished = std::chrono::steady_clock::now();

  command_outcome outcome;
  outcome.exit_status_        = static_cast<int>(state->exit_status);
  outcome.termination_signal_ = state->termination_signal;
  outcome.standard_output_    = std::move(state->standard_output);
  outcome.standard_error_     = std::move(state->standard_error);
  outcome.output_truncated_   = state->output_truncated;
  outcome.error_truncated_    = state->error_truncated;
  outcome.duration_           = std::chrono::duration_cast<std::chrono::milliseconds>(finished - started);
  outcome.limits_             = std::move(state->limits);
  outcome.termination_        = confirmation;
  // A child the supervisor ended on the deadline reports `timed_out` even
  // though it died of a signal: "we stopped it" and "it was killed by
  // something" are different facts, and a caller retries only the first.
  outcome.disposition_ = state->stop_requested            ? disposition::cancelled
                         : state->deadline_expired        ? disposition::timed_out
                         : state->termination_signal != 0 ? disposition::signalled
                                                          : disposition::exited;
  if (request.transcript_) {
    staged_transcript staged;
    staged.object_key_ = request.transcript_->object_key_;
    staged.path_       = request.transcript_->directory_ / request.transcript_->object_key_;
    staged.truncated_  = outcome.output_truncated_;
    staged.partial_    = state->transcript_write_failed;

    if (state->transcript_file) {
      state->transcript_file->flush();
      if (!state->transcript_file->good()) {
        staged.partial_ = true;
      }
      state->transcript_file->close();
      state->transcript_file.reset();
    }

    // The digest covers exactly the bytes that were kept, which are the same
    // bytes streamed to the file: the sink writes only what `append_bounded`
    // actually appended, so the two cannot diverge.
    staged.bytes_  = outcome.standard_output_.size();
    staged.digest_ = crypto::sha256_hex(outcome.standard_output_);

    // The encoding marker describes the staged transcript, so a reader knows
    // whether it is a faithful copy of what the command wrote or a repaired
    // one, without having to re-scan the file.
    staged.encoding_ = encode_stream(outcome.standard_output_, outcome.output_truncated_).encoding_;

    // A size mismatch means the file is not what the digest describes. The
    // transcript is retained and marked rather than discarded or silently
    // re-digested against the file, because a partial transcript of a command
    // that really ran is evidence.
    std::error_code sized;
    const auto      on_disk = std::filesystem::file_size(staged.path_, sized);
    if (sized || on_disk != staged.bytes_) {
      staged.partial_ = true;
    }
    outcome.transcript_ = std::move(staged);
  }

  // Once, after the child is reaped, with exactly the outcome the caller gets.
  if (observer.after_exit) {
    observer.after_exit(outcome);
  }
  return outcome;
}

} // namespace centurion::exec
