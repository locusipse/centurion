/// @file
/// @brief The host's one `log stream` child: starts it, reads it as it arrives and ends it, and closes each call's window.
///
/// One stream serves every call that runs. The first call starts it and the last call's end lets it go after a while; a stream that
/// ends early is started again once, after a pause. Only the child the host started is ever signalled, by its own id and only while it
/// is not reaped. Each denial is read on arrival, before the process that was refused is gone, and kept in a bounded buffer; a call's
/// sweep writes a mark, waits for the stream to deliver it, and asks `sandbox_log` to place what came before.
export module centurion.capabilities.sandbox_stream;

import std;
import centurion.capabilities.sandbox_log;

namespace centurion::capabilities::sandbox_stream {

/// How the stream's child is started, ended and read, and how the host asks the system about a process. A test passes its own;
/// an empty member is the system's.
export struct hooks {
  /// A started child: its id and the descriptor its standard output can be read from.
  struct child {
    int pid_{};    ///< The child's process id.
    int output_{}; ///< A descriptor the host reads and closes.
  };
  /// Starts the stream's child.
  std::function<std::optional<child>()> launch_{};
  /// Signals the process @p pid, which the host asserts is its own unreaped child, with @p signal.
  std::function<bool(int pid, int signal)> send_{};
  /// Waits up to the time for the child to end and be reaped.
  std::function<bool(int pid, std::chrono::milliseconds)> reap_{};
  /// Reads a process on receipt of its denial.
  std::function<std::optional<sandbox_log::who>(int pid)> identify_{};
  /// Writes the mark with the sequence number into the system log.
  std::function<void(std::uint64_t)> mark_{};
  /// Whether this system logs denials this way; absent, only macOS does.
  std::optional<bool> supported_{};
};

/// The times and sizes of the host's stream.
export struct settings {
  std::chrono::milliseconds idle_{60'000};             ///< How long the stream stays after the last call ended.
  std::chrono::milliseconds restart_after_{5'000};     ///< How long after its end an early end is started again.
  std::chrono::milliseconds restart_interval_{60'000}; ///< The least time between two starts after an early end.
  std::chrono::milliseconds ready_wait_{1'000};        ///< How long a call waits for a starting stream.
  std::chrono::milliseconds mark_wait_{1'000};         ///< How long a sweep waits for its mark.
  std::chrono::milliseconds stop_wait_{2'000};         ///< How long the stream has to end after SIGTERM before SIGKILL.
  std::chrono::milliseconds poll_{50};                 ///< How often the host looks at its timers when nothing arrives.
  std::size_t               buffer_{4096};             ///< How many denials the host keeps.
};

/// The one stream of a host and the calls it serves.
export class host {
public:
  /// One call's part in the stream. Ending it, with `finish` or not, lets the stream go when no call needs it.
  class call {
  public:
    call(call const&)                    = delete;
    auto operator=(call const&) -> call& = delete;
    /// Moves the part.
    call(call&&) noexcept;
    /// Moves the part, ending this one's.
    /// @return This call.
    auto operator=(call&&) noexcept -> call&;
    /// Ends the part when `finish` has not.
    ~call();

    /// Tells the host the call's group, so that another call's sweep knows what this one may claim.
    /// @param group The id of the call's leader.
    void note_group(int group);

    /// Closes the call's window: writes the mark, waits for the stream to deliver it, places the denials and ends the part.
    /// @param marks What the host recorded of the call; its window is the host's.
    /// @return What the log said of the call.
    [[nodiscard]] auto finish(sandbox_log::call_marks marks) -> sandbox_log::record;

    /// When the call began for the host, in microseconds since the epoch.
    /// @return The moment.
    [[nodiscard]] auto began_us() const -> std::int64_t;

  private:
    friend class host;
    struct data;
    explicit call(std::unique_ptr<data> state);
    std::unique_ptr<data> _data;
  };

  /// Makes a host.
  /// @param how Its times and sizes.
  /// @param through What it asks the system through; a test passes its own.
  explicit host(settings how = {}, hooks through = {});
  host(host const&)                    = delete;
  auto operator=(host const&) -> host& = delete;
  /// Ends the stream, by the id of the child the host started and no other.
  ~host();

  /// Takes part for one call: starts the stream when none runs and waits a moment for it.
  /// @return The call's part; inert where this system logs no denials this way.
  [[nodiscard]] auto begin() -> call;

  /// Ends the stream now and stops the host's thread. A later `begin` starts it again.
  void stop();

  /// The id of the child that runs now.
  /// @return The id; none when no stream runs.
  [[nodiscard]] auto stream_pid() const -> std::optional<int>;

private:
  struct state;
  std::shared_ptr<state> _state;
};

/// The host this program shares: the first call starts its stream and the program's end stops it.
/// @return The host.
export [[nodiscard]] auto shared() -> host&;

} // namespace centurion::capabilities::sandbox_stream
