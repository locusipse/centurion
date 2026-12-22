/// @file
/// @brief The system's unique id of a process and the process it holds responsible for it.
///
/// A process id may be taken by another process once the first has ended; the unique id is never reused. The responsible
/// process is the one the system attributes a process to: a process started with the responsibility disclaimed is its own, and
/// every process that starts under it, however it detaches, is attributed to it for as long as it lives. Only macOS says either;
/// elsewhere nothing is known of any process.
export module centurion.process_identity;

import std;

namespace centurion::process_identity {

/// The system's unique id of @p pid.
/// @param pid A process id.
/// @return Its unique id; none where the system does not give one or the process is gone.
export [[nodiscard]] auto unique_id(int pid) -> std::optional<std::uint64_t>;

/// The process the system holds responsible for @p pid.
/// @param pid A process id.
/// @return The responsible process; none where the system does not say.
export [[nodiscard]] auto responsible_for(int pid) -> std::optional<int>;

/// Whether this system can say which process is responsible for another, and a program can start one with the responsibility
/// disclaimed.
/// @return Whether it can.
export [[nodiscard]] auto responsibility_available() -> bool;

} // namespace centurion::process_identity
