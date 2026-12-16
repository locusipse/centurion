/// @file
/// @brief Reopens a retained Colours run on its original read-only query socket.
module;

#include <csignal>
#include <sys/stat.h>
#include <unistd.h>

module centurion.cmd.centurion.application;

import std;
import centurion.engine.commands;
import centurion.engine.runtime;
import centurion.engine.transport;
import centurion.host;

namespace centurion::cmd::centurion {
namespace {

volatile std::sig_atomic_t stopped = 0;

extern "C" void stop_inspection(int) {
  stopped = 1;
}

auto private_entry(std::filesystem::path const& path, bool directory) -> bool {
  struct stat status{};
  return !path.native().contains('\0') && ::lstat(path.c_str(), &status) == 0 &&
         (directory ? S_ISDIR(status.st_mode) : S_ISREG(status.st_mode)) && status.st_uid == ::geteuid() &&
         (status.st_mode & 0077) == 0;
}

} // namespace

/// @cond implementation
auto colours_inspect(engine::commands::context& io, colours_inspect_arguments const& args) -> engine::commands::exit_code {
  using engine::commands::exit_code;
  auto path = std::filesystem::path{args.evidence_};
  if (!path.has_filename()) {
    path = path.parent_path();
  }
  auto const database = path / "run.db";
  if (!path.is_absolute() || !private_entry(path, true) || !private_entry(database, false)) {
    io.err_ << "Colours inspection requires a private absolute evidence directory with an existing run.db\n";
    return exit_code::failure;
  }
  auto lock = engine::transport::daemon_lock::acquire(database);
  if (!lock) {
    io.err_ << lock.error().message() << '\n';
    return exit_code::failure;
  }
  auto runtime = engine::runtime::runtime::open(host::runtime_options(database, nullptr));
  if (!runtime) {
    io.err_ << runtime.error().message() << '\n';
    return exit_code::failure;
  }
  auto listening = engine::transport::server::start(*runtime, *lock, {.socket_ = path / "run.sock", .read_only_ = true});
  if (!listening) {
    io.err_ << listening.error().message() << '\n';
    return exit_code::failure;
  }
  stopped              = 0;
  auto const interrupt = std::signal(SIGINT, stop_inspection);
  auto const terminate = std::signal(SIGTERM, stop_inspection);
  io.out_ << "Colours history available at " << listening->socket().string() << '\n' << std::flush;
  while (!stopped) {
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
  }
  listening->stop();
  std::signal(SIGINT, interrupt);
  std::signal(SIGTERM, terminate);
  return exit_code::ok;
}
/// @endcond

} // namespace centurion::cmd::centurion
