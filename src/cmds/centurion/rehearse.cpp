/// @file
/// @brief `centurion workflow rehearse` and `centurion workflow convert`.
module;

#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

module centurion.cmd.centurion.application;

import std;
import centurion.daemon;
import centurion.engine.commands;
import centurion.engine.commands.handlers.shared;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.host.rehearsal;
import centurion.host.workflow_folders;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
namespace handlers  = engine::commands::handlers;
namespace rehearsal = host::rehearsal;
namespace fs        = std::filesystem;

// The signal handler's end of the pipe the watcher reads.
volatile std::sig_atomic_t interrupt_pipe = -1;

extern "C" void on_interrupt(int number) {
  auto const byte = static_cast<char>(number);
  static_cast<void>(::write(interrupt_pipe, &byte, 1));
}

// While it lives, SIGINT, SIGTERM and SIGHUP remove @p directory before they end the process, whatever the command is
// doing: a thread does the removing, as a handler may not.
class removed_on_interrupt {
  static constexpr auto signals = std::array{SIGINT, SIGTERM, SIGHUP};

  std::array<int, 2>                             _ends{-1, -1};
  std::array<struct ::sigaction, signals.size()> _before{};
  std::thread                                    _watcher;

public:
  explicit removed_on_interrupt(fs::path const& directory) {
    if (::pipe(_ends.data()) != 0) {
      return;
    }
    interrupt_pipe = _ends[1];
    _watcher       = std::thread{[read_end = _ends[0], directory] {
      auto byte = char{};
      while (::read(read_end, &byte, 1) != 1) {
      }
      if (byte == 0) {
        return;
      }
      // Moved first: the rehearsal is still running, and no file can then be made under the path it writes to.
      auto ignored = std::error_code{};
      auto doomed  = directory;
      doomed += ".removed";
      fs::rename(directory, doomed, ignored);
      fs::remove_all(ignored ? directory : doomed, ignored);
      ::signal(byte, SIG_DFL);
      ::kill(::getpid(), byte);
    }};
    struct ::sigaction action{};
    action.sa_handler = on_interrupt;
    for (auto index = std::size_t{0}; index < signals.size(); ++index) {
      ::sigaction(signals[index], &action, &_before[index]);
    }
  }
  removed_on_interrupt(removed_on_interrupt const&)                    = delete;
  auto operator=(removed_on_interrupt const&) -> removed_on_interrupt& = delete;
  ~removed_on_interrupt() {
    if (!_watcher.joinable()) {
      return;
    }
    for (auto index = std::size_t{0}; index < signals.size(); ++index) {
      ::sigaction(signals[index], &_before[index], nullptr);
    }
    auto const stop = char{0};
    static_cast<void>(::write(_ends[1], &stop, 1));
    _watcher.join();
    interrupt_pipe = -1;
    ::close(_ends[0]);
    ::close(_ends[1]);
  }
};

// A directory of the command's own, removed with it.
class scratch {
  fs::path _path;

public:
  scratch() {
    auto status = std::error_code{};
    auto name   = (fs::temp_directory_path(status) / "centurion-rehearsal-XXXXXX").string();
    if (!status && ::mkdtemp(name.data()) != nullptr) {
      _path = name;
    }
  }
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;
  ~scratch() {
    if (!_path.empty()) {
      auto ignored = std::error_code{};
      fs::remove_all(_path, ignored);
    }
  }
  [[nodiscard]] auto path() const -> fs::path const& {
    return _path;
  }
};

auto text_of_file(fs::path const& file) -> std::optional<std::string> {
  auto status = std::error_code{};
  if (!fs::is_regular_file(file, status)) {
    return std::nullopt;
  }
  auto in = std::ifstream{file, std::ios::binary};
  if (!in) {
    return std::nullopt;
  }
  return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

// Writes @p text over @p file, which a failure leaves as it was: beside it, under a name no file has, then moved over. A
// link stays a link to the file that is written, and the file keeps its mode.
auto replace_file(fs::path const& file, std::string_view text) -> std::expected<void, std::string> {
  auto       status = std::error_code{};
  auto const real   = fs::canonical(file, status);
  if (status) {
    return std::unexpected(status.message());
  }
  auto name       = real.string() + ".XXXXXX";
  auto descriptor = ::mkstemp(name.data());
  if (descriptor < 0) {
    return std::unexpected("a file beside it cannot be made");
  }
  auto rest   = text;
  auto failed = false;
  while (!rest.empty() && !failed) {
    auto const wrote = ::write(descriptor, rest.data(), rest.size());
    failed           = wrote < 0;
    rest.remove_prefix(failed ? 0 : static_cast<std::size_t>(wrote));
  }
  failed = ::close(descriptor) != 0 || failed;
  if (!failed) {
    fs::permissions(name, fs::status(real, status).permissions(), status);
    failed = static_cast<bool>(status);
  }
  if (!failed) {
    fs::rename(name, real, status);
    failed = static_cast<bool>(status);
  }
  if (failed) {
    auto ignored = std::error_code{};
    fs::remove(name, ignored);
    return std::unexpected(status ? status.message() : std::string{"the new text cannot be written"});
  }
  return {};
}

// Rehearses over the activities this binary serves: their names are all that is taken of them, none runs.
auto walk(fs::path const& folder, std::optional<std::string> const& script, std::span<std::string_view const> with)
    -> std::expected<rehearsal::record, std::string> {
  auto const space = scratch{};
  if (space.path().empty()) {
    return std::unexpected("no temporary directory can be made");
  }
  auto const interrupted = removed_on_interrupt{space.path()};
  auto       composed    = daemon::compose(space.path() / "surface.db");
  if (!composed) {
    return std::unexpected(composed.error());
  }
  auto const served = rehearsal::served{.activities_ = composed->extensions_->authorized_contracts(),
                                        .modules_    = composed->options_.lua_modules_};
  auto const more   = std::vector<fs::path>(with.begin(), with.end());
  return rehearsal::rehearse(folder, script, more, served, space.path());
}

} // namespace

auto workflow_rehearse(engine::commands::context& invocation, workflow_folder_arguments const& args)
    -> engine::commands::exit_code {
  auto const folder = fs::path{args.folder_};
  auto const file   = folder / "bundle.json";
  auto const text   = text_of_file(file);
  if (!text) {
    return handlers::fail(invocation, std::format("{} cannot be read", display(file.string())));
  }
  auto const manifest = engine::runtime::parse_bundle_manifest(*text, host::workflow_folders::convert_command, folder.string());
  if (!manifest && manifest.error().message().starts_with("manifest_form\n")) {
    return handlers::fail(invocation, manifest.error().message());
  }
  auto const script = text_of_file(folder / rehearsal::script_file);
  if (!script) {
    return handlers::fail(invocation,
                          std::format("{} has no {}: write its cases there", display(folder.string()), rehearsal::script_file));
  }
  auto const done = walk(folder, script, args.with_);
  if (!done) {
    return handlers::fail(invocation, display(done.error()));
  }
  auto const found = rehearsal::compare(*text, *done);
  for (auto const& each : done->cases_) {
    invocation.out_ << std::format("case {}: {}, {} steps\n", display(each.name_), each.ended_, each.steps_.size());
  }
  if (!done->held_.empty()) {
    auto names = std::string{};
    for (auto const& each : done->held_) {
      names += std::format("{}{}", names.empty() ? "" : ", ", each);
    }
    invocation.out_ << std::format("held by the parent: {}. The manifest's needs do not list it, so a start of this bundle on "
                                   "its own is refused it\n",
                                   display(names));
  }
  for (auto const& line : done->warnings_) {
    invocation.err_ << std::format("warning: {}\n", display(line));
  }
  for (auto const& line : found.unreached_) {
    invocation.out_ << std::format("not reached: {}\n", display(line));
  }
  for (auto const& line : found.unlisted_) {
    invocation.err_ << std::format("not listed: {}\n", display(line));
  }
  for (auto const& line : found.broken_) {
    invocation.err_ << std::format("failed: {}\n", display(line));
  }
  // The cases run under a manifest of the rehearsal's own, so what an install would refuse in this one is said here.
  if (auto const unfilled = host::workflow_folders::install_problem(folder)) {
    return handlers::fail(invocation, display(*unfilled));
  }
  if (!manifest) {
    return handlers::fail(invocation, display(std::string{manifest.error().message()}));
  }
  if (!found.unlisted_.empty() || !found.broken_.empty()) {
    return handlers::fail(invocation, "the rehearsal does not agree with the manifest");
  }
  return exit_code::ok;
}

auto workflow_convert(engine::commands::context& invocation, workflow_folder_arguments const& args)
    -> engine::commands::exit_code {
  auto const folder = fs::path{args.folder_};
  auto const file   = folder / "bundle.json";
  auto const text   = text_of_file(file);
  if (!text) {
    return handlers::fail(invocation, std::format("{} cannot be read", display(file.string())));
  }
  // Refused before anything runs: only the earlier form is rewritten.
  if (auto const probe = rehearsal::convert(*text, {}); !probe) {
    return handlers::fail(invocation, display(probe.error()));
  }
  auto const script = text_of_file(folder / rehearsal::script_file);
  auto const done   = walk(folder, script, args.with_);
  if (!done) {
    return handlers::fail(invocation, display(done.error()));
  }
  auto const converted = rehearsal::convert(*text, *done);
  if (!converted) {
    return handlers::fail(invocation, display(converted.error()));
  }
  if (auto const replaced = replace_file(file, converted->manifest_); !replaced) {
    return handlers::fail(invocation, std::format("{} cannot be replaced: {}", display(file.string()), replaced.error()));
  }
  auto& out = invocation.out_;
  out << std::format("converted {} to schema_version 2, version {}\n", display(file.string()), converted->version_);
  if (auto const fields = host::workflow_folders::unfilled_fields(converted->manifest_); !fields.empty()) {
    out << "fill in, where the file says TODO: ";
    for (auto index = std::size_t{0}; index < fields.size(); ++index) {
      out << (index == 0 ? "" : ", ") << fields[index];
    }
    out << '\n';
  }
  if (converted->unshown_) {
    out << "gates[].shows is empty; say what each gate shows\n";
  }
  for (auto const& note : converted->notes_) {
    out << display(note) << '\n';
  }
  out << "the version is raised: a bundle that names it in its children or its Lua needs the new one\n";
  if (done->defaults_) {
    out << std::format("there is no {}: one case with default answers ran, so the steps, gates and children of branches it "
                       "did not reach are missing\n",
                       rehearsal::script_file);
  }
  for (auto const& each : done->cases_) {
    if (each.ended_ != each.expected_) {
      invocation.err_ << std::format("warning: case {} ended {}; the lists hold what it reached: {}\n", display(each.name_),
                                     each.ended_, display(each.failure_));
    }
    for (auto const& line : rehearsal::unmet(each)) {
      invocation.err_ << std::format("warning: case {} {}\n", display(each.name_), display(line));
    }
  }
  return exit_code::ok;
}

} // namespace centurion::cmd::centurion
