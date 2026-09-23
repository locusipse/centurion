/**
 * @file
 * @brief Implementation of the workspace execution supervisor (ADR-0058).
 */
module;

#include <csignal>
#include <uv.h>

module centurion.exec;

import std;

namespace centurion::exec {
namespace {

/** @brief Per-run supervisor state, referenced by every libuv callback. */
struct supervision {
  uv_loop_t    loop{};
  uv_process_t process{};
  uv_pipe_t    out_pipe{};
  uv_pipe_t    err_pipe{};
  uv_timer_t   deadline_timer{};
  uv_timer_t   grace_timer{};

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
  uv_pid_t     child_pid{};
};

/** @brief Append to a captured stream, stopping at the limit rather than growing without bound. */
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

/** @brief libuv allocation callback: a fixed per-read buffer. */
auto on_allocate(uv_handle_t* /*handle*/, std::size_t suggested, uv_buf_t* buffer) -> void {
  // A fixed ceiling rather than the suggested size: this bounds the
  // supervisor's own allocation regardless of how much the child writes.
  constexpr std::size_t chunk = 64U * 1024U;
  const auto            size  = std::min(suggested, chunk);
  buffer->base                = static_cast<char*>(std::malloc(size)); // NOLINT(cppcoreguidelines-no-malloc) — libuv's contract.
  buffer->len                 = buffer->base == nullptr ? 0 : size;
}

/** @brief Close a handle if it is not already closing. */
auto close_handle(uv_handle_t* handle) -> void {
  if (handle != nullptr && uv_is_closing(handle) == 0) {
    uv_close(handle, nullptr);
  }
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

} // namespace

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
  if (auto checked = validate(request); !checked) {
    return std::unexpected(checked.error());
  }

  auto state          = std::make_unique<supervision>();
  state->output_limit = request.output_limit_;

  if (uv_loop_init(&state->loop) != 0) {
    return std::unexpected(error{.code_ = error_code::supervisor, .message_ = "cannot initialize the supervisor loop"});
  }
  state->loop.data = state.get();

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
  env_storage.reserve(request.environment_.size());
  for (const auto& entry : request.environment_) {
    env_storage.push_back(std::format("{}={}", entry.name_, entry.value_));
  }
  std::vector<char*> env;
  env.reserve(env_storage.size() + 1);
  for (auto& entry : env_storage) {
    env.push_back(entry.data());
  }
  env.push_back(nullptr);

  const auto working_directory = request.working_directory_.string();

  std::array<uv_stdio_container_t, 3> stdio{};
  stdio[0].flags       = UV_IGNORE; // No stdin: a supervised command is never interactive.
  stdio[1].flags       = static_cast<uv_stdio_flags>(UV_CREATE_PIPE | UV_WRITABLE_PIPE);
  stdio[1].data.stream = reinterpret_cast<uv_stream_t*>(&state->out_pipe);
  stdio[2].flags       = static_cast<uv_stdio_flags>(UV_CREATE_PIPE | UV_WRITABLE_PIPE);
  stdio[2].data.stream = reinterpret_cast<uv_stream_t*>(&state->err_pipe);

  uv_process_options_t options{};
  options.file        = argv_storage.front().c_str();
  options.args        = argv.data();
  options.env         = env.data();
  options.cwd         = working_directory.c_str();
  options.stdio       = stdio.data();
  options.stdio_count = static_cast<int>(stdio.size());
  // DETACHED puts the child in its own session and process group, which is
  // what makes group termination meaningful below.
  options.flags   = UV_PROCESS_DETACHED;
  options.exit_cb = [](uv_process_t* handle, std::int64_t status, int signal_number) {
    auto* self               = static_cast<supervision*>(handle->loop->data);
    self->exited             = true;
    self->exit_status        = status;
    self->termination_signal = signal_number;
    uv_timer_stop(&self->deadline_timer);
    uv_timer_stop(&self->grace_timer);
    close_handle(reinterpret_cast<uv_handle_t*>(&self->deadline_timer));
    close_handle(reinterpret_cast<uv_handle_t*>(&self->grace_timer));
    close_handle(reinterpret_cast<uv_handle_t*>(handle));
  };

  const auto started = std::chrono::steady_clock::now();
  if (const auto spawned = uv_spawn(&state->loop, &state->process, &options); spawned != 0) {
    close_handle(reinterpret_cast<uv_handle_t*>(&state->out_pipe));
    close_handle(reinterpret_cast<uv_handle_t*>(&state->err_pipe));
    uv_run(&state->loop, UV_RUN_DEFAULT);
    uv_loop_close(&state->loop);
    return std::unexpected(
        error{.code_    = error_code::spawn_failed,
              .message_ = std::format("cannot start {}: {}", request.executable_.string(), uv_strerror(spawned))});
  }
  state->child_pid    = state->process.pid;
  state->process.data = state.get();

  const auto on_read = [](uv_stream_t* stream, ssize_t count, const uv_buf_t* buffer) {
    auto*      self   = static_cast<supervision*>(stream->loop->data);
    const bool is_out = stream == reinterpret_cast<uv_stream_t*>(&self->out_pipe);
    if (count > 0) {
      append_bounded(is_out ? self->standard_output : self->standard_error,
                     is_out ? self->output_truncated : self->error_truncated, self->output_limit, buffer->base,
                     static_cast<std::size_t>(count));
    } else if (count < 0) {
      uv_read_stop(stream);
      close_handle(reinterpret_cast<uv_handle_t*>(stream));
    }
    std::free(buffer->base); // NOLINT(cppcoreguidelines-no-malloc) — paired with on_allocate.
  };
  uv_read_start(reinterpret_cast<uv_stream_t*>(&state->out_pipe), on_allocate, on_read);
  uv_read_start(reinterpret_cast<uv_stream_t*>(&state->err_pipe), on_allocate, on_read);

  uv_timer_init(&state->loop, &state->deadline_timer);
  uv_timer_init(&state->loop, &state->grace_timer);
  state->deadline_timer.data = state.get();
  state->grace_timer.data    = state.get();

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
  uv_timer_start(
      &state->grace_timer,
      [](uv_timer_t* timer) {
        auto* self = static_cast<supervision*>(timer->loop->data);
        if (!self->exited) {
          self->killed_hard = true;
          terminate_group(*self, SIGKILL);
        }
      },
      static_cast<std::uint64_t>(request.deadline_.count()) + grace_ms, 0);

  uv_run(&state->loop, UV_RUN_DEFAULT);

  close_handle(reinterpret_cast<uv_handle_t*>(&state->out_pipe));
  close_handle(reinterpret_cast<uv_handle_t*>(&state->err_pipe));
  close_handle(reinterpret_cast<uv_handle_t*>(&state->deadline_timer));
  close_handle(reinterpret_cast<uv_handle_t*>(&state->grace_timer));
  uv_run(&state->loop, UV_RUN_NOWAIT);
  uv_loop_close(&state->loop);

  const auto finished = std::chrono::steady_clock::now();

  command_outcome outcome;
  outcome.exit_status_        = static_cast<int>(state->exit_status);
  outcome.termination_signal_ = state->termination_signal;
  outcome.standard_output_    = std::move(state->standard_output);
  outcome.standard_error_     = std::move(state->standard_error);
  outcome.output_truncated_   = state->output_truncated;
  outcome.error_truncated_    = state->error_truncated;
  outcome.duration_           = std::chrono::duration_cast<std::chrono::milliseconds>(finished - started);
  // A child the supervisor ended on the deadline reports `timed_out` even
  // though it died of a signal: "we stopped it" and "it was killed by
  // something" are different facts, and a caller retries only the first.
  outcome.disposition_ = state->deadline_expired          ? disposition::timed_out
                         : state->termination_signal != 0 ? disposition::signalled
                                                          : disposition::exited;
  return outcome;
}

} // namespace centurion::exec
