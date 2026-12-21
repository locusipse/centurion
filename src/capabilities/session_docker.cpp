/// @file
/// @brief Runs native Docker control through Impulsor without inheriting the host Docker environment.
module;

#include <sys/stat.h>

module centurion.capabilities.session_docker;

import centurion.engine.crypto;
import impulsor.session;
import impulsor.session.local;
import std;

namespace centurion::capabilities::session_docker {
namespace {

namespace session = impulsor::session;
using namespace std::chrono_literals;

constexpr auto docker_path      = "/opt/homebrew/bin/docker";
constexpr auto empty_config     = "/var/empty";
constexpr auto max_output_limit = 2U * 1024U * 1024U;

// Request individual fields only. In particular, do not retrieve the guest environment.
constexpr auto inspect_format =
    R"({{json .Id}} {{json .Name}} {{json .Image}} {{json .Config.User}} {{json .Config.Entrypoint}} {{json .Config.Cmd}} )"
    R"({{json .State.Running}} {{json .State.Paused}} {{json .State.Restarting}} )"
    R"({{json .HostConfig.ReadonlyRootfs}} {{json .HostConfig.Privileged}} {{json .HostConfig.Init}} )"
    R"({{json .HostConfig.LogConfig.Type}} {{json .HostConfig.Memory}} {{json .HostConfig.NetworkMode}} )"
    R"({{json .HostConfig.SecurityOpt}} {{json .HostConfig.CapDrop}} {{json .HostConfig.CapAdd}} )"
    R"({{json .HostConfig.Binds}} {{json (index .HostConfig "Mounts")}} {{json .HostConfig.VolumesFrom}} {{json .Config.Volumes}} )"
    R"({{json .Mounts}} {{json .HostConfig.Tmpfs}} )"
    R"({{json .HostConfig.PublishAllPorts}} {{json .HostConfig.PortBindings}} {{json .HostConfig.PidMode}} )"
    R"({{json .HostConfig.IpcMode}} {{json .HostConfig.Devices}} {{json .HostConfig.DeviceRequests}} )"
    R"({{json .HostConfig.RestartPolicy.Name}})";

// Keep the values in inspect_format order. The three tmpfs entries are emitted in key order by Go's JSON encoder.
constexpr auto expected_isolation =
    R"("sha256:c57a94e963b6a97d7e1d5f17bd8e84103d3b13b88cb68bb80fd95aa303a2b151" )"
    R"("1000:1000" ["docker-entrypoint.sh"] ["/bin/sleep","infinity"] true false false true false true )"
    R"("none" 1073741824 "bridge" ["no-new-privileges"] ["ALL"] null null null null null [] )"
    R"({"/fixture":"rw,nosuid,nodev,noexec,uid=1000,gid=1000,mode=0700,size=16m",)"
    R"("/home/node":"rw,nosuid,nodev,noexec,uid=1000,gid=1000,mode=0700,size=128m",)"
    R"("/tmp":"rw,nosuid,nodev,noexec,mode=1777,size=64m"} false {} "" "private" [] null "no")";

auto qualified_codex(std::string_view name) -> bool {
  return name == "centurion-colours-codex-exec" || name == "centurion-colours-codex-red" ||
         name == "centurion-colours-codex-count" || name == "centurion-colours-codex-green";
}

auto valid_identity(std::string_view id, std::string_view name) -> bool {
  return (name == "centurion-colours-codex" || name == "centurion-colours-claude" || qualified_codex(name)) && id.size() == 64 &&
         std::ranges::all_of(id, [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); });
}

auto valid_socket(std::filesystem::path const& socket) -> bool {
  struct stat entry = {};
  return socket.is_absolute() && !socket.native().contains('\0') && ::lstat(socket.c_str(), &entry) == 0 &&
         S_ISSOCK(entry.st_mode);
}

auto safe_argument(std::string_view arg) -> bool {
  auto const key = arg.substr(0, arg.find('='));
  return !arg.contains('\0') && key != "--host" && key != "--context" && key != "--config" && !key.starts_with("-H") &&
         !key.starts_with("-c") && !key.starts_with("-DH") && !key.starts_with("-Dc");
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

auto wait(session::local::local_host& terminal, std::string_view id, std::chrono::steady_clock::time_point deadline,
          std::size_t max_stdout) -> std::expected<std::string, std::string> {
  while (true) {
    auto const remaining = deadline - std::chrono::steady_clock::now();
    if (remaining <= std::chrono::steady_clock::duration::zero()) {
      return std::unexpected(stop_and_confirm(terminal, id) ? "the Docker control command timed out"
                                                            : "the Docker control command stop could not be established");
    }
    auto const exit = terminal.exit_status_of(id);
    if (!exit) {
      return std::unexpected("the Docker control command exit could not be established");
    }
    if (exit->has_value()) {
      if ((**exit).code_ != 0 || (**exit).signal_) {
        return std::unexpected("the Docker control command failed");
      }
      auto output = terminal.take_stdout(id);
      if (!output || output->state_ == session::stdout_state::incomplete) {
        return std::unexpected("the Docker control command output was incomplete");
      }
      if (output->state_ == session::stdout_state::limit_exceeded || output->bytes_.size() > max_stdout) {
        return std::unexpected("the Docker control command exceeded its output bound");
      }
      if (output->state_ == session::stdout_state::complete) {
        return std::move(output->bytes_);
      }
    }
    std::this_thread::sleep_for(std::min(remaining, std::chrono::steady_clock::duration{5ms}));
  }
}

} // namespace

auto command(std::filesystem::path const& socket, std::span<std::string const> args,
             std::chrono::steady_clock::time_point deadline, std::size_t max_stdout) -> std::expected<std::string, std::string> {
  if (!valid_socket(socket) || args.empty() || args.front().empty() || args.front().starts_with('-') ||
      !std::ranges::all_of(args, safe_argument) || max_stdout == 0 || max_stdout > max_output_limit) {
    return std::unexpected("the Docker control command configuration was refused");
  }
  if (std::chrono::steady_clock::now() >= deadline) {
    return std::unexpected("the Docker control command timed out");
  }
  auto argv = std::vector<std::string>{docker_path, "--config", empty_config, "--host", "unix://" + socket.string()};
  argv.insert(argv.end(), args.begin(), args.end());

  auto       terminal = session::local::local_host{};
  auto const group    = terminal.open_empty_group("Centurion Docker control");
  if (!group) {
    return std::unexpected("the Docker control session could not be opened");
  }
  auto const launched = terminal.spawn({.group_id_            = group->group_id_,
                                        .label_               = "Centurion Docker control",
                                        .cwd_                 = empty_config,
                                        .command_             = {},
                                        .env_                 = {},
                                        .size_                = {},
                                        .argv_                = std::move(argv),
                                        .stdout_limit_        = max_stdout,
                                        .terminal_replies_    = false,
                                        .inherit_environment_ = false});
  auto output = launched ? wait(terminal, launched->session_id_, deadline, max_stdout)
                         : std::expected<std::string, std::string>(std::unexpected("the Docker control command could not start"));
  if (!terminal.close_group(group->group_id_)) {
    return std::unexpected("the Docker control session could not be closed");
  }
  return output;
}

auto verify_inspection(std::string_view report, std::string_view id, std::string_view expected_name)
    -> std::expected<void, std::string> {
  if (!valid_identity(id, expected_name)) {
    return std::unexpected("the Docker guest identity was refused");
  }
  auto expected = std::format(R"("{}" "/{}" {})", id, expected_name, expected_isolation) + "\n";
  if (qualified_codex(expected_name)) {
    constexpr auto marker = std::string_view{R"(["no-new-privileges"])"};
    auto const     at     = expected.find(marker);
    auto const     prefix = std::string_view{expected}.substr(0, at);
    auto const     suffix = std::string_view{expected}.substr(at + marker.size());
    if (report.size() >= prefix.size() + suffix.size() && report.starts_with(prefix) && report.ends_with(suffix) &&
        engine::crypto::sha256_hex(report.substr(at, report.size() - at - suffix.size())) ==
            "2187936afa64c53d0c801d89e68814c9c8f91f2816b81facf1df3ccab34754b2") {
      return {};
    }
    return std::unexpected("the Codex guest did not match the qualified sandbox configuration");
  }
  if (report != expected) {
    return std::unexpected("the Docker guest did not match the prepared configuration");
  }
  return {};
}

auto verify_guest(std::filesystem::path const& socket, std::string_view id, std::string_view expected_name,
                  std::chrono::steady_clock::time_point deadline) -> std::expected<void, std::string> {
  if (!valid_identity(id, expected_name)) {
    return std::unexpected("the Docker guest identity was refused");
  }
  auto const args   = std::array<std::string, 5>{"container", "inspect", "--format", inspect_format, std::string(id)};
  auto const report = command(socket, args, deadline);
  if (!report) {
    return std::unexpected(report.error());
  }
  return verify_inspection(*report, id, expected_name);
}

} // namespace centurion::capabilities::session_docker
