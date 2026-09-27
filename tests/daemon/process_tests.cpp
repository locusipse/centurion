/**
 * @file
 * @brief Verifies `centuriond` as an external process across lifecycle modes.
 *
 * The suite launches the built daemon to exercise configuration, migrations, loopback binding, healthcheck behavior,
 * signals, exit status, and filesystem ownership beyond in-process engine tests.
 */
#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

import centurion.host;
import centurion.store;
import centurion.runtime.policy;
import centurion.daemon.healthcheck;
import centurion.test.ephemeral_port;
import centurion.test.process_warmup;
import std;

// The spawn helper below copies the caller's environment before forking so it can
// hand execve a block with HOME already substituted, instead of calling the
// non-async-signal-safe ::setenv in the child.
extern "C" char** environ;

namespace {

constexpr std::string_view bearer_token = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

auto default_admission_snapshots() -> std::pair<std::string, std::string> {
  const auto configuration = centurion::runtime_policy::resolve_configuration({}, {});
  REQUIRE(configuration.has_value());
  return {centurion::runtime_policy::policy_snapshot_json(*configuration),
          centurion::runtime_policy::budget_snapshot_json(*configuration)};
}

// Rooted at a short, fixed directory rather than
// std::filesystem::temp_directory_path(): the spawned daemon resolves its
// service-plane runtime socket beneath $HOME/.centurion/runtime/, and on
// macOS the platform temp directory alone can push that path past the
// 100-byte sockaddr_un.sun_path budget once "home/.centurion/runtime/
// centuriond-v1.sock" is appended. "/tmp" is short on every supported
// platform, and mkdtemp() gives atomic, race-free uniqueness without an
// encoded timestamp.
class process_workspace {
  std::filesystem::path _path;
  std::size_t           _capture_sequence{};

public:
  process_workspace() {
    std::string       tmpl("/tmp/cpt-XXXXXX");
    const char* const created = ::mkdtemp(tmpl.data());
    if (created == nullptr) {
      throw std::system_error(errno, std::generic_category(), "mkdtemp failed");
    }
    _path = tmpl;
    std::filesystem::create_directories(config_directory());
  }

  ~process_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  process_workspace(const process_workspace&)                    = delete;
  auto operator=(const process_workspace&) -> process_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }

  [[nodiscard]] auto home_directory() const -> std::filesystem::path {
    return _path / "home";
  }

  [[nodiscard]] auto config_directory() const -> std::filesystem::path {
    return home_directory() / ".centurion";
  }

  auto next_capture_path(std::string_view stream) -> std::filesystem::path {
    return _path / std::format("{}-{}.txt", _capture_sequence++, stream);
  }
};

class child_process {
  pid_t _pid{-1};

public:
  explicit child_process(pid_t pid) : _pid(pid) {
  }

  ~child_process() {
    if (_pid > 0) {
      static_cast<void>(::kill(_pid, SIGKILL));
      static_cast<void>(::waitpid(_pid, nullptr, 0));
    }
  }

  child_process(const child_process&)                    = delete;
  auto operator=(const child_process&) -> child_process& = delete;

  child_process(child_process&& other) noexcept : _pid(std::exchange(other._pid, -1)) {
  }

  auto operator=(child_process&& other) noexcept -> child_process& {
    if (this != &other) {
      if (_pid > 0) {
        static_cast<void>(::kill(_pid, SIGKILL));
        static_cast<void>(::waitpid(_pid, nullptr, 0));
      }
      _pid = std::exchange(other._pid, -1);
    }
    return *this;
  }

  [[nodiscard]] auto pid() const -> pid_t {
    return _pid;
  }

  // Both failure modes yield an empty optional, so each one names itself before
  // returning: "the process outlived its budget" and "waitpid failed" demand
  // opposite investigations, and a bare `false` at the caller's
  // REQUIRE(status.has_value()) distinguishes neither. UNSCOPED_INFO is used
  // rather than INFO because a scoped capture would be discarded when this frame
  // returns, long before the caller asserts.
  auto wait(std::chrono::milliseconds timeout) -> std::optional<int> {
    const auto started  = std::chrono::steady_clock::now();
    const auto deadline = started + timeout;
    const auto elapsed  = [started] {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    };
    while (std::chrono::steady_clock::now() < deadline) {
      int        status{};
      const auto waited = ::waitpid(_pid, &status, WNOHANG);
      if (waited == _pid) {
        _pid = -1;
        return status;
      }
      if (waited < 0) {
        const int failure = errno;
        UNSCOPED_INFO("child_process::wait: waitpid(" << _pid << ") failed after " << elapsed() << "ms of a " << timeout.count()
                                                      << "ms budget: errno " << failure << " ("
                                                      << std::generic_category().message(failure) << ")");
        return std::nullopt;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    UNSCOPED_INFO("child_process::wait: pid " << _pid << " was still running when its " << timeout.count()
                                              << "ms budget expired after " << elapsed()
                                              << "ms; the process outlived the deadline rather than failing to be reaped");
    return std::nullopt;
  }
};

class occupied_loopback_port {
  int           _fd{-1};
  std::uint16_t _port{};

public:
  occupied_loopback_port() {
    _fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(_fd >= 0);
    ::sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port        = 0;
    REQUIRE(::bind(_fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(_fd, 1) == 0);
    ::socklen_t size = sizeof(address);
    REQUIRE(::getsockname(_fd, reinterpret_cast<::sockaddr*>(&address), &size) == 0);
    _port = ntohs(address.sin_port);
  }

  ~occupied_loopback_port() {
    release();
  }

  occupied_loopback_port(const occupied_loopback_port&)                    = delete;
  auto operator=(const occupied_loopback_port&) -> occupied_loopback_port& = delete;

  [[nodiscard]] auto port() const -> std::uint16_t {
    return _port;
  }

  auto release() -> void {
    if (_fd >= 0) {
      ::close(_fd);
      _fd = -1;
    }
  }
};

class listening_socket {
  int           _fd{-1};
  std::uint16_t _port{};

public:
  explicit listening_socket(std::string_view host) {
    if (host == "::1" || host == "::") {
      _fd = ::socket(AF_INET6, SOCK_STREAM, 0);
      REQUIRE(_fd >= 0);
      ::sockaddr_in6 address{};
      address.sin6_family = AF_INET6;
      REQUIRE(::inet_pton(AF_INET6, host.data(), &address.sin6_addr) == 1);
      address.sin6_port = 0;
      REQUIRE(::bind(_fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0);
      REQUIRE(::listen(_fd, 1) == 0);
      ::socklen_t size = sizeof(address);
      REQUIRE(::getsockname(_fd, reinterpret_cast<::sockaddr*>(&address), &size) == 0);
      _port = ntohs(address.sin6_port);
      return;
    }
    _fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(_fd >= 0);
    ::sockaddr_in address{};
    address.sin_family = AF_INET;
    REQUIRE(::inet_pton(AF_INET, host.data(), &address.sin_addr) == 1);
    address.sin_port = 0;
    REQUIRE(::bind(_fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(_fd, 1) == 0);
    ::socklen_t size = sizeof(address);
    REQUIRE(::getsockname(_fd, reinterpret_cast<::sockaddr*>(&address), &size) == 0);
    _port = ntohs(address.sin_port);
  }

  ~listening_socket() {
    if (_fd >= 0) {
      ::close(_fd);
    }
  }

  listening_socket(const listening_socket&)                    = delete;
  auto operator=(const listening_socket&) -> listening_socket& = delete;

  [[nodiscard]] auto port() const -> std::uint16_t {
    return _port;
  }
};

struct command_result {
  int         status{};
  std::string out;
  std::string err;
};

auto read_file(const std::filesystem::path& path) -> std::string {
  std::ifstream input(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

auto redirect_to(const std::filesystem::path& path, int target) -> bool {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) {
    return false;
  }
  const bool redirected = ::dup2(fd, target) >= 0;
  ::close(fd);
  return redirected;
}

auto spawn(std::string_view executable, const std::vector<std::string>& arguments, const std::filesystem::path& out_path,
           const std::filesystem::path& err_path, const std::filesystem::path& home,
           const std::vector<std::string>& extra_environment = {}) -> child_process {
  // Paid before the fork so the deadlines below measure the daemon rather than
  // the platform's one-time first-exec image validation.
  centurion::test::warm_executable(executable);

  // Everything the child touches is prepared before the fork: a forked child may
  // only call async-signal-safe functions, and both the argv construction that
  // used to live below the fork and ::setenv can wedge it on an inherited
  // allocator or environ lock. HOME is substituted into a copy of the parent's
  // environment here and handed to execve, so the child's whole path from fork to
  // exec is open/dup2/close/chdir/execve and nothing else. The fork-failure REQUIRE sits
  // *below* the child block for the same reason: pid == 0 satisfies pid >= 0, so
  // placing it above would run Catch2's assertion machinery — allocation, shared
  // run-context mutation, stream formatting — inside the child.
  std::vector<std::string> storage;
  storage.reserve(arguments.size() + 1U);
  storage.emplace_back(executable);
  storage.insert(storage.end(), arguments.begin(), arguments.end());
  std::vector<char*> argv;
  argv.reserve(storage.size() + 1U);
  for (auto& argument : storage) {
    argv.push_back(argument.data());
  }
  argv.push_back(nullptr);

  constexpr std::string_view home_assignment = "HOME=";
  std::vector<std::string>   environment;
  for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
    if (std::string_view(*entry).starts_with(home_assignment)) {
      continue;
    }
    environment.emplace_back(*entry);
  }
  environment.emplace_back(std::format("{}{}", home_assignment, home.string()));
  // Appended after the inherited block so a caller-supplied assignment wins the
  // last-wins lookup every libc performs, which is what makes an environment
  // override testable without mutating this process's own environment.
  environment.insert(environment.end(), extra_environment.begin(), extra_environment.end());
  std::vector<char*> envp;
  envp.reserve(environment.size() + 1U);
  for (auto& variable : environment) {
    envp.push_back(variable.data());
  }
  envp.push_back(nullptr);
  // The child runs in its scratch HOME so a relative default — the daemon's
  // `centurion.db` among them — resolves inside the workspace instead of in
  // ctest's working directory, where it would outlive the run (task 6934).
  const std::string working_directory = home.string();

  const auto pid = ::fork();
  if (pid == 0) {
    if (!redirect_to(out_path, STDOUT_FILENO) || !redirect_to(err_path, STDERR_FILENO)) {
      ::_exit(126);
    }
    if (::chdir(working_directory.c_str()) != 0) {
      ::_exit(125);
    }
    ::execve(argv.front(), argv.data(), envp.data());
    ::_exit(127);
  }
  REQUIRE(pid >= 0);
  return child_process(pid);
}

auto run_command(process_workspace& workspace, std::string_view executable, const std::vector<std::string>& arguments,
                 std::chrono::milliseconds       timeout           = std::chrono::seconds(5),
                 const std::vector<std::string>& extra_environment = {}) -> command_result {
  const auto out_path = workspace.next_capture_path("stdout");
  const auto err_path = workspace.next_capture_path("stderr");
  auto       process  = spawn(executable, arguments, out_path, err_path, workspace.home_directory(), extra_environment);
  auto       status   = process.wait(timeout);
  REQUIRE(status.has_value());
  return command_result{.status = *status, .out = read_file(out_path), .err = read_file(err_path)};
}

// Kernel-assigned rather than hand-picked, for the reason recorded with the
// shared helper in tests/support/ephemeral_port.cppm.
using centurion::test::reserve_ephemeral_port;

auto listener_accepts(std::uint16_t port) -> bool {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return false;
  }
  ::sockaddr_in address{};
  address.sin_family      = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port        = htons(port);
  const bool connected    = ::connect(fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0;
  ::close(fd);
  return connected;
}

auto wait_for_listener(std::uint16_t port, std::chrono::milliseconds timeout = std::chrono::seconds(5)) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (listener_accepts(port)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

auto unix_listener_accepts(const std::filesystem::path& socket) -> bool {
  const auto&   native = socket.native();
  ::sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (native.empty() || native.size() >= sizeof(address.sun_path)) {
    return false;
  }
  std::memcpy(address.sun_path, native.c_str(), native.size());
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    return false;
  }
  const bool connected = ::connect(fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0;
  ::close(fd);
  return connected;
}

auto wait_for_unix_listener(const std::filesystem::path& socket, std::chrono::milliseconds timeout = std::chrono::seconds(5))
    -> bool {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (unix_listener_accepts(socket)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

auto configure_endpoint(process_workspace& workspace, std::uint16_t port, std::string_view extra_settings = {}) -> void {
  {
    std::ofstream config(workspace.config_directory() / "config", std::ios::binary | std::ios::trunc);
    config << std::format(R"({{"port":{}{}}})", port, extra_settings);
  }
  {
    std::ofstream token(workspace.config_directory() / "token", std::ios::binary | std::ios::trunc);
    token << bearer_token << '\n';
  }
  std::filesystem::permissions(workspace.config_directory() / "token",
                               std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::replace);
}

auto write_private_file(const std::filesystem::path& path, std::string_view contents) -> void {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  REQUIRE(output);
  output << contents;
  output.close();
  std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::replace);
}

auto configure_remote_healthcheck(process_workspace& workspace, std::string_view remote_bind) -> void {
  const auto trust_roots = workspace.config_directory() / "trust-roots.pem";
  const auto certificate = workspace.config_directory() / "certificate.pem";
  const auto private_key = workspace.config_directory() / "private-key.pem";
  write_private_file(trust_roots, "test trust roots\n");
  write_private_file(certificate, "test certificate\n");
  write_private_file(private_key, "test private key\n");
  const std::string policy =
      R"json({"schema":1,"local":{"enabled":false},"remote":{"enabled":true,"bind":")json" + std::string(remote_bind) +
      R"json(","trust_roots":")json" + trust_roots.string() + R"json(","certificate":")json" + certificate.string() +
      R"json(","private_key":")json" + private_key.string() +
      R"json(","principals":{"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa":{"principal":"remote-healthcheck-test","scopes":["centurion.remote.v1"]}}}})json";
  write_private_file(workspace.config_directory() / "service-plane.json", policy);
}

auto start_daemon(process_workspace& workspace, std::uint16_t port) -> child_process {
  const auto out_path = workspace.next_capture_path("daemon-stdout");
  const auto err_path = workspace.next_capture_path("daemon-stderr");
  return spawn(CENTURION_DAEMON_BINARY,
               {"--database", workspace.database_path().string(), "--migrations", CENTURION_MIGRATIONS, "--listen-port",
                std::to_string(port), "--max-activities", "1", "--max-workflows", "1"},
               out_path, err_path, workspace.home_directory());
}

auto cli_arguments(const process_workspace& workspace, std::initializer_list<std::string> arguments) -> std::vector<std::string> {
  std::vector<std::string> result(arguments);
  result.insert(result.begin() + 2, {"--config-dir", workspace.config_directory().string()});
  return result;
}

auto exited_successfully(int status) -> bool {
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// ---------------------------------------------------------------------------
// Composed host lifecycle (ADR-0053, task 6740)
// ---------------------------------------------------------------------------
//
// The composition is a library so it can be unit-tested (`tests/host`), but the
// ~190 lines in `main.cpp` that drive it are not reachable from any in-process
// test: `compose_host`, the launcher closure, the `joined` early return, the
// retirement loop, and the shutdown hooks all live in a translation unit
// nothing can link. The cases below are the only evidence those lines do
// anything, and they assert the record *on disk* and the lock *in the kernel*
// rather than a log line about them.

// A host publishes its record only after its launcher returns, which is after
// the listeners bind -- so waiting on the socket does not imply the record
// exists, and a joiner started on that evidence alone would race the publish.
auto find_endpoint_records(const process_workspace& workspace) -> std::vector<std::filesystem::path> {
  std::vector<std::filesystem::path> records;
  const auto                         runtime_directory = workspace.config_directory() / "runtime";
  std::error_code                    ignored;
  for (const auto& entry : std::filesystem::directory_iterator(runtime_directory, ignored)) {
    const auto name = entry.path().filename().string();
    if (name.starts_with("host-") && name.ends_with(".json")) {
      records.push_back(entry.path());
    }
  }
  return records;
}

auto wait_for_endpoint_record(const process_workspace& workspace, std::chrono::milliseconds timeout)
    -> std::optional<centurion::host::host_endpoint_record> {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    const auto records = find_endpoint_records(workspace);
    if (records.size() == 1U) {
      auto decoded = centurion::host::decode_endpoint_record(read_file(records.front()));
      if (decoded) {
        return std::move(*decoded);
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return std::nullopt;
}

auto wait_for_no_endpoint_record(const process_workspace& workspace, std::chrono::milliseconds timeout) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (find_endpoint_records(workspace).empty()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return false;
}

auto endpoint_lock_path(const process_workspace& workspace) -> std::optional<std::filesystem::path> {
  const auto      runtime_directory = workspace.config_directory() / "runtime";
  std::error_code ignored;
  for (const auto& entry : std::filesystem::directory_iterator(runtime_directory, ignored)) {
    const auto name = entry.path().filename().string();
    if (name.starts_with("host-") && name.ends_with(".lock")) {
      return entry.path();
    }
  }
  return std::nullopt;
}

auto seed_pending_run(const std::filesystem::path& database_path) -> std::string {
  auto database = centurion::store::database::open(centurion::store::options{.path_ = database_path, .create_ = false});
  REQUIRE(database.has_value());
  centurion::store::workflow_repository workflows(*database);
  constexpr std::string_view            run_id  = "019d0000-0000-7000-8000-000000000001";
  auto                                  created = workflows.create_run(centurion::store::new_workflow_run{
      .id_                    = std::string(run_id),
      .definition_id_         = std::string(centurion::store::builtin_workflow_definition_id),
      .parent_run_id_         = std::nullopt,
      .root_run_id_           = std::nullopt,
      .continued_from_run_id_ = std::nullopt,
      .history_generation_    = 0,
      .parent_command_key_    = std::nullopt,
      .input_json_            = R"({"goal":"recover after signal"})",
      .policy_snapshot_json_  = default_admission_snapshots().first,
      .budget_snapshot_json_  = default_admission_snapshots().second,
      .auto_resume_           = true,
      .event_id_              = "019d0000-0000-7000-8000-000000000002",
      .correlation_id_        = std::string(run_id),
      .started_payload_json_  = R"({"schema_version":1})",
      .created_at_            = std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()),
  });
  INFO((created.has_value() ? std::string_view{} : created.error().message()));
  REQUIRE(created.has_value());
  return std::string(run_id);
}

auto seed_failed_console_turn(const std::filesystem::path& database_path) -> std::string {
  auto database = centurion::store::database::open(centurion::store::options{.path_ = database_path, .create_ = false});
  REQUIRE(database.has_value());
  centurion::store::console_repository  consoles(*database);
  centurion::store::workflow_repository workflows(*database);
  const auto committed_at = std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
  constexpr std::string_view session_id = "019d0000-0000-7000-8000-000000000020";
  REQUIRE(consoles
              .create_session({.id_              = std::string(session_id),
                               .owner_principal_ = "principal:process-recovery",
                               .title_           = "restart reconciliation",
                               .created_at_      = committed_at})
              .has_value());
  auto turn = consoles.admit_turn({.principal_                  = "principal:process-recovery",
                                   .input_entry_                = {.id_                 = "019d0000-0000-7000-8000-000000000021",
                                                                   .console_session_id_ = std::string(session_id),
                                                                   .kind_               = centurion::store::console_entry_kind::user_input,
                                                                   .commit_key_         = std::nullopt,
                                                                   .content_json_       = R"({"text":"recover"})",
                                                                   .created_at_         = committed_at},
                                   .turn_id_                    = "019d0000-0000-7000-8000-000000000022",
                                   .response_commit_key_        = "response:process-recovery",
                                   .terminal_notice_commit_key_ = "notice:process-recovery",
                                   .run_ = {.id_            = "019d0000-0000-7000-8000-000000000023",
                                            .definition_id_ = std::string(centurion::store::builtin_workflow_definition_id),
                                            .parent_run_id_ = std::nullopt,
                                            .root_run_id_   = std::nullopt,
                                            .continued_from_run_id_ = std::nullopt,
                                            .history_generation_    = 0,
                                            .parent_command_key_    = std::nullopt,
                                            .input_json_            = "{}",
                                            .policy_snapshot_json_  = default_admission_snapshots().first,
                                            .budget_snapshot_json_  = default_admission_snapshots().second,
                                            .auto_resume_           = false,
                                            .event_id_              = "019d0000-0000-7000-8000-000000000024",
                                            .correlation_id_        = "019d0000-0000-7000-8000-000000000023",
                                            .started_payload_json_  = "{}",
                                            .created_at_            = committed_at}},
                                  {.principal_      = "principal:process-recovery",
                                   .request_id_     = "019d0000-0000-7000-8000-000000000025",
                                   .api_version_    = "centurion.v1",
                                   .service_        = "centurion.v1.ConsoleService",
                                   .method_         = "SubmitConsoleInput",
                                   .request_sha256_ = std::string(64, 'a')});
  REQUIRE(turn.has_value());
  auto transition = [&](centurion::store::run_status from, std::uint64_t sequence, centurion::store::run_status to,
                        std::string event_id, std::int64_t offset) {
    return workflows.transition_run({.run_id_             = turn->run_id_,
                                     .expected_status_    = from,
                                     .expected_sequence_  = sequence,
                                     .target_status_      = to,
                                     .result_json_        = std::nullopt,
                                     .error_json_         = to == centurion::store::run_status::failed
                                                                ? std::optional<std::string>{R"({"code":"failed"})"}
                                                                : std::nullopt,
                                     .event_id_           = std::move(event_id),
                                     .event_type_         = "workflow.status_changed",
                                     .command_key_        = std::nullopt,
                                     .activity_id_        = std::nullopt,
                                     .causation_event_id_ = std::nullopt,
                                     .correlation_id_     = turn->run_id_,
                                     .payload_json_       = "{}",
                                     .created_at_         = committed_at + std::chrono::milliseconds(offset)});
  };
  REQUIRE(transition(centurion::store::run_status::pending, 1, centurion::store::run_status::runnable,
                     "019d0000-0000-7000-8000-000000000026", 1)
              .has_value());
  REQUIRE(transition(centurion::store::run_status::runnable, 2, centurion::store::run_status::running,
                     "019d0000-0000-7000-8000-000000000027", 2)
              .has_value());
  REQUIRE(transition(centurion::store::run_status::running, 3, centurion::store::run_status::failed,
                     "019d0000-0000-7000-8000-000000000028", 3)
              .has_value());
  return std::string(session_id);
}

} // namespace

// The daemon's command-line grammar is one consteval argpcli declaration
// (ADR-0028), so the bounds it enforces — the uint16 listener port, the
// positive admission counts — are declaration data rather than post-parse
// glue. These cases pin centurion's own wiring of those bounds through the
// real binary; the grammar mechanism itself is upstream-tested.
TEST_CASE("daemon invocation enforces its declared argument bounds", "[daemon][process][cli][arguments]") {
  process_workspace workspace;

  // Invocation diagnostics are emitted through the logging facade, which since
  // etc v0.2.0 routes error/critical to stderr. The exit code is the contract
  // regardless of stream, so the rendered text is matched across both.
  const auto rejected = [&workspace](std::initializer_list<std::string> arguments) {
    const auto result = run_command(workspace, CENTURION_DAEMON_BINARY, std::vector<std::string>(arguments));
    CHECK(WIFEXITED(result.status));
    CHECK(WEXITSTATUS(result.status) == 2);
    return result.out + result.err;
  };

  // Above the declared uint16 ceiling.
  CHECK(rejected({"--listen-port", "70000"}).find("--listen-port") != std::string::npos);
  // At or below zero: the declared minimum of one.
  CHECK(rejected({"--max-activities", "0"}).find("--max-activities") != std::string::npos);
  CHECK(rejected({"--max-workflows", "0"}).find("--max-workflows") != std::string::npos);
  // Undeclared spellings stay rejected rather than silently ignored.
  CHECK(rejected({"--not-a-flag"}).find("--not-a-flag") != std::string::npos);

  // A help request is a successful outcome that renders the command's page.
  const auto helped = run_command(workspace, CENTURION_DAEMON_BINARY, {"--help"});
  CHECK(exited_successfully(helped.status));
  CHECK(helped.out.find("centuriond") != std::string::npos);
  CHECK(helped.out.find("--listen-port") != std::string::npos);
}

TEST_CASE("daemon resolves listener configuration and bearer token at the invocation edge",
          "[daemon][process][configuration][listener]") {
  process_workspace workspace;
  const auto        port = reserve_ephemeral_port();

  // Deliberately provide neither a --listen-port flag nor a token. The daemon
  // must resolve the configured port and mint the token before constructing
  // its engine, which accepts only those concrete values.
  {
    std::ofstream config(workspace.config_directory() / "config", std::ios::binary | std::ios::trunc);
    config << std::format(R"({{"port":{}}})", port);
  }
  const auto out_path = workspace.next_capture_path("daemon-stdout");
  const auto err_path = workspace.next_capture_path("daemon-stderr");
  auto daemon = spawn(CENTURION_DAEMON_BINARY,
                      {"--database", workspace.database_path().string(), "--migrations", CENTURION_MIGRATIONS, "--max-activities",
                       "1", "--max-workflows", "1"},
                      out_path, err_path, workspace.home_directory());

  // The compatibility TCP listener binds before the owner-only service-plane
  // listener. Prove both are accepting before invoking the one-shot
  // healthcheck, whose contract requires every configured listener to be
  // ready. Instrumented startup can otherwise expose the interval between the
  // two binds without indicating a daemon or healthcheck failure.
  REQUIRE(wait_for_listener(port, std::chrono::seconds(15)));
  REQUIRE(wait_for_unix_listener(workspace.config_directory() / "runtime" / "centuriond-v1.sock", std::chrono::seconds(15)));
  const auto healthcheck = run_command(workspace, CENTURION_DAEMON_BINARY, {"--healthcheck"});
  INFO(healthcheck.err);
  CHECK(exited_successfully(healthcheck.status));
  const auto token = read_file(workspace.config_directory() / "token");
  REQUIRE(token.size() == bearer_token.size());
  CHECK(std::ranges::all_of(token, [](char character) {
    return std::isdigit(static_cast<unsigned char>(character)) || (character >= 'a' && character <= 'f');
  }));
}

TEST_CASE("a serving daemon survives SIGPIPE", "[daemon][process][listener][sigpipe]") {
  // libuv writes a response with write()/writev() and, outside Apple's
  // SO_NOSIGPIPE, leaves SIGPIPE to the application. A client that closes its
  // connection before reading the response therefore raises SIGPIPE in the
  // daemon on Linux, and the default disposition kills it: one impatient
  // client takes the host down. Found by the local Linux gate, where a
  // console test that drops its connection died of SIGPIPE. The signal is
  // sent directly so the case is deterministic on every platform, rather than
  // depending on winning a socket race.
  process_workspace workspace;
  const auto        port = reserve_ephemeral_port();
  {
    std::ofstream config(workspace.config_directory() / "config", std::ios::binary | std::ios::trunc);
    config << std::format(R"({{"port":{}}})", port);
  }
  auto daemon = spawn(CENTURION_DAEMON_BINARY,
                      {"--database", workspace.database_path().string(), "--migrations", CENTURION_MIGRATIONS, "--max-activities",
                       "1", "--max-workflows", "1"},
                      workspace.next_capture_path("daemon-stdout"), workspace.next_capture_path("daemon-stderr"),
                      workspace.home_directory());
  REQUIRE(wait_for_listener(port, std::chrono::seconds(15)));
  REQUIRE(wait_for_unix_listener(workspace.config_directory() / "runtime" / "centuriond-v1.sock", std::chrono::seconds(15)));

  REQUIRE(::kill(daemon.pid(), SIGPIPE) == 0);
  const auto ended = daemon.wait(std::chrono::milliseconds(500));
  INFO((ended ? std::format("daemon ended with status {}", *ended) : std::string{"daemon still running"}));
  CHECK_FALSE(ended.has_value());

  const auto healthcheck = run_command(workspace, CENTURION_DAEMON_BINARY, {"--healthcheck"});
  INFO(healthcheck.err);
  CHECK(exited_successfully(healthcheck.status));
}

TEST_CASE("non-transport daemon invocations leave the bearer token untouched", "[daemon][process][configuration][listener]") {
  const auto verify_no_token = [](std::initializer_list<std::string> arguments) {
    process_workspace workspace;
    const auto        result = run_command(workspace, CENTURION_DAEMON_BINARY, std::vector<std::string>(arguments));
    CHECK_FALSE(std::filesystem::exists(workspace.config_directory() / "token"));
    return result;
  };

  // A health probe resolves the configured port but never starts transport or
  // materializes its credential, even though the listener is enabled by
  // default.  Do not pass --no-listen: that would bypass this guard.
  const auto healthcheck = verify_no_token({"--healthcheck"});
  CHECK(WIFEXITED(healthcheck.status));
  CHECK(WEXITSTATUS(healthcheck.status) == 1);

  const auto migrate_only = verify_no_token({"--migrate-only"});
  CHECK(exited_successfully(migrate_only.status));

  const auto once = verify_no_token({"--once"});
  CHECK(exited_successfully(once.status));
}

TEST_CASE("a daemon run with default settings keeps its database inside the workspace",
          "[daemon][process][configuration][6934]") {
  // The default database is the relative path `centurion.db`. A child that
  // inherits ctest's working directory therefore migrates a file in the build
  // tree, which outlives the run and fails later ones once the migration set
  // changes. Every spawned daemon must resolve relative paths in its own
  // scratch workspace.
  process_workspace workspace;
  const auto        migrated = run_command(workspace, CENTURION_DAEMON_BINARY, {"--migrate-only"});
  INFO(migrated.err);
  CHECK(exited_successfully(migrated.status));
  CHECK(std::filesystem::exists(workspace.home_directory() / "centurion.db"));
}

TEST_CASE("an invalid workspace-tool configuration fails startup with a redacted diagnostic",
          "[daemon][process][configuration][workspace]") {
  process_workspace workspace;

  // 262145 is one byte above the compiled read ceiling, and policy may lower
  // but never raise a frozen limit. The daemon must refuse to start rather than
  // carry the value to the store, and its diagnostic must name the key without
  // disclosing the configuration file's path or the rejected value.
  {
    std::ofstream config(workspace.config_directory() / "config", std::ios::binary | std::ios::trunc);
    config << R"({"workspace":{"tools":{"read":{"max_read_bytes":262145}}}})";
  }
  const auto refused =
      run_command(workspace, CENTURION_DAEMON_BINARY,
                  {"--migrate-only", "--database", workspace.database_path().string(), "--migrations", CENTURION_MIGRATIONS});

  INFO(refused.err);
  REQUIRE(WIFEXITED(refused.status));
  CHECK(WEXITSTATUS(refused.status) == 2);
  const auto diagnostic = refused.out + refused.err;
  CHECK(diagnostic.contains("workspace.tools.read.max_read_bytes"));
  CHECK_FALSE(diagnostic.contains("262145"));
  CHECK_FALSE(diagnostic.contains(workspace.config_directory().string()));
}

TEST_CASE("a valid workspace-tool configuration is accepted at the invocation edge",
          "[daemon][process][configuration][workspace]") {
  process_workspace workspace;

  // The same key at or below the ceiling resolves normally, so the refusal
  // above is the bound doing its job rather than the key being unreadable.
  {
    std::ofstream config(workspace.config_directory() / "config", std::ios::binary | std::ios::trunc);
    config << R"({"workspace":{"tools":{"enabled":true,"read":{"max_read_bytes":65536}}}})";
  }
  const auto accepted =
      run_command(workspace, CENTURION_DAEMON_BINARY,
                  {"--migrate-only", "--database", workspace.database_path().string(), "--migrations", CENTURION_MIGRATIONS});

  INFO(accepted.err);
  CHECK(exited_successfully(accepted.status));
}

TEST_CASE("daemon healthcheck probes the configured remote TLS bind address", "[daemon][process][healthcheck][service-plane]") {
  process_workspace workspace;
  listening_socket  loopback("127.0.0.1");
  listening_socket  remote("::1");
  configure_remote_healthcheck(workspace, std::format("[::1]:{}", remote.port()));

  // The remote socket deliberately uses IPv6 at a different port. A probe
  // hard-coded to 127.0.0.1 at the remote port fails; a probe of the configured
  // remote bind succeeds while the ordinary loopback probe remains independently
  // required.
  const auto result = run_command(workspace, CENTURION_DAEMON_BINARY,
                                  {"--healthcheck", "--listen-port", std::to_string(loopback.port())}, std::chrono::seconds(15));
  INFO(result.err);
  CHECK(exited_successfully(result.status));
}

TEST_CASE("daemon healthcheck converts wildcard remote TLS binds to loopback", "[daemon][process][healthcheck][service-plane]") {
  SECTION("IPv4 wildcard maps to IPv4 loopback") {
    const auto endpoint = centurion::daemon::remote_probe_endpoint("0.0.0.0:7443");
    REQUIRE(endpoint);
    CHECK(endpoint->host_ == "127.0.0.1");
    CHECK(endpoint->port_ == 7443);
  }

  SECTION("IPv6 wildcard maps to IPv6 loopback") {
    const auto endpoint = centurion::daemon::remote_probe_endpoint("[::]:7443");
    REQUIRE(endpoint);
    CHECK(endpoint->host_ == "::1");
    CHECK(endpoint->port_ == 7443);
  }
}

TEST_CASE("daemon healthcheck fails when an enabled remote bind cannot form a probe endpoint",
          "[daemon][process][healthcheck][service-plane]") {
  process_workspace workspace;
  listening_socket  loopback("127.0.0.1");
  configure_remote_healthcheck(workspace, std::format("::1:{}", loopback.port()));

  const auto result = run_command(workspace, CENTURION_DAEMON_BINARY,
                                  {"--healthcheck", "--listen-port", std::to_string(loopback.port())}, std::chrono::seconds(15));
  INFO(result.err);
  CHECK_FALSE(exited_successfully(result.status));
  CHECK(result.err.find("cannot be converted to a healthcheck probe endpoint") != std::string::npos);
}

TEST_CASE("daemon binaries preserve run commands and recovery across signal-driven restarts",
          "[daemon][cli][process][signal][recovery]") {
  constexpr auto    process_timeout = std::chrono::seconds(15);
  process_workspace workspace;
  const auto        port = reserve_ephemeral_port();
  configure_endpoint(workspace, port);

  auto daemon = start_daemon(workspace, port);
  REQUIRE(wait_for_listener(port, process_timeout));

  const auto started =
      run_command(workspace, CENTURION_CLI_BINARY,
                  cli_arguments(workspace, {"run", "start", "--request-id", "019d0000-0000-7000-8000-000000000010", "--input",
                                            R"({"goal":"process boundary"})"}),
                  process_timeout);
  INFO(started.err);
  REQUIRE(exited_successfully(started.status));
  std::istringstream started_line(started.out);
  std::string        run_id;
  std::string        initial_status;
  started_line >> run_id >> initial_status;
  REQUIRE_FALSE(run_id.empty());
  CHECK(initial_status == "RUN_STATUS_PENDING");

  command_result shown;
  const auto     completion_deadline = std::chrono::steady_clock::now() + process_timeout;
  do {
    shown = run_command(workspace, CENTURION_CLI_BINARY, cli_arguments(workspace, {"run", "show", run_id}), process_timeout);
    REQUIRE(exited_successfully(shown.status));
    if (shown.out.find("status: RUN_STATUS_COMPLETED") != std::string::npos) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  } while (std::chrono::steady_clock::now() < completion_deadline);
  CHECK(shown.out.find("status: RUN_STATUS_COMPLETED") != std::string::npos);
  CHECK(shown.out.find(R"("goal":"process boundary")") != std::string::npos);

  const auto watched = run_command(workspace, CENTURION_CLI_BINARY,
                                   cli_arguments(workspace, {"run", "watch", run_id, "--after", "0"}), process_timeout);
  INFO(watched.err);
  REQUIRE(exited_successfully(watched.status));
  CHECK(watched.out.find("1 workflow.started") != std::string::npos);
  CHECK(watched.out.find("workflow.completed") != std::string::npos);

  REQUIRE(::kill(daemon.pid(), SIGTERM) == 0);
  auto first_exit = daemon.wait(process_timeout);
  REQUIRE(first_exit.has_value());
  CHECK(exited_successfully(*first_exit));

  const auto recovery_run_id     = seed_pending_run(workspace.database_path());
  const auto recovery_console_id = seed_failed_console_turn(workspace.database_path());
  daemon                         = start_daemon(workspace, port);
  REQUIRE(wait_for_listener(port, process_timeout));

  {
    auto database =
        centurion::store::database::open(centurion::store::options{.path_ = workspace.database_path(), .create_ = false});
    REQUIRE(database.has_value());
    centurion::store::console_repository consoles(*database);
    auto                                 page = consoles.watch_page("principal:process-recovery", recovery_console_id, 0, 10);
    REQUIRE(page.has_value());
    REQUIRE(page->entries_.size() == 2);
    CHECK(page->entries_.back().kind_ == centurion::store::console_entry_kind::daemon_notice);
  }

  command_result recovered;
  const auto     recovery_deadline = std::chrono::steady_clock::now() + process_timeout;
  do {
    recovered =
        run_command(workspace, CENTURION_CLI_BINARY, cli_arguments(workspace, {"run", "show", recovery_run_id}), process_timeout);
    REQUIRE(exited_successfully(recovered.status));
    if (recovered.out.find("status: RUN_STATUS_COMPLETED") != std::string::npos) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  } while (std::chrono::steady_clock::now() < recovery_deadline);
  CHECK(recovered.out.find("status: RUN_STATUS_COMPLETED") != std::string::npos);
  CHECK(recovered.out.find(R"("goal":"recover after signal")") != std::string::npos);

  const auto recovery_watch =
      run_command(workspace, CENTURION_CLI_BINARY, cli_arguments(workspace, {"run", "watch", recovery_run_id, "--after", "0"}),
                  process_timeout);
  INFO(recovery_watch.err);
  REQUIRE(exited_successfully(recovery_watch.status));
  CHECK(recovery_watch.out.find("workflow.status_changed") != std::string::npos);
  CHECK(recovery_watch.out.find("workflow.completed") != std::string::npos);

  REQUIRE(::kill(daemon.pid(), SIGINT) == 0);
  auto second_exit = daemon.wait(process_timeout);
  REQUIRE(second_exit.has_value());
  CHECK(exited_successfully(*second_exit));
}

TEST_CASE("late listener startup failure exits and permits a clean restart", "[daemon][process][startup][listener][lifecycle]") {
  // This black-box budget includes migration, recovery, and all other startup
  // work before the deliberately late listener failure. The engine lifecycle
  // test measures the five-second failure-unwind deadline from entry into the
  // start_transport phase itself.
  constexpr auto         process_timeout = std::chrono::seconds(15);
  process_workspace      workspace;
  occupied_loopback_port occupied;
  const auto             port = occupied.port();

  auto       failed      = start_daemon(workspace, port);
  const auto failed_pid  = failed.pid();
  auto       failed_exit = failed.wait(process_timeout);
  REQUIRE(failed_exit.has_value());
  CHECK_FALSE(exited_successfully(*failed_exit));
  errno = 0;
  CHECK(::kill(failed_pid, 0) == -1);
  CHECK(errno == ESRCH);

  occupied.release();
  CHECK_FALSE(listener_accepts(port));

  auto restarted = start_daemon(workspace, port);
  REQUIRE(wait_for_listener(port, process_timeout));
  REQUIRE(::kill(restarted.pid(), SIGTERM) == 0);
  auto restarted_exit = restarted.wait(process_timeout);
  REQUIRE(restarted_exit.has_value());
  CHECK(exited_successfully(*restarted_exit));
  CHECK_FALSE(listener_accepts(port));
}

TEST_CASE("a composed centuriond publishes the idle policy it applies and retires cleanly on an explicit stop",
          "[daemon][process][host][lifecycle][SCN-2905][SCN-2909][SCN-2912]") {
  // The process-edge half of the milestone's keystone claim. Before ADR-0053 a
  // stock `centuriond` took no startup lock, published no record, and ran no
  // retirement loop, so every assertion below fails against the previous binary
  // rather than merely becoming less interesting.
  constexpr auto    process_timeout = std::chrono::seconds(20);
  process_workspace workspace;
  const auto        port = reserve_ephemeral_port();
  configure_endpoint(workspace, port);

  const auto daemon_out = workspace.next_capture_path("host-stdout");
  const auto daemon_err = workspace.next_capture_path("host-stderr");
  auto daemon = spawn(CENTURION_DAEMON_BINARY,
                      {"--database", workspace.database_path().string(), "--migrations", CENTURION_MIGRATIONS, "--listen-port",
                       std::to_string(port), "--max-activities", "1", "--max-workflows", "1"},
                      daemon_out, daemon_err, workspace.home_directory());
  REQUIRE(wait_for_listener(port, process_timeout));
  const auto socket = workspace.config_directory() / "runtime" / "centuriond-v1.sock";
  REQUIRE(wait_for_unix_listener(socket, process_timeout));

  const auto record = wait_for_endpoint_record(workspace, process_timeout);
  REQUIRE(record.has_value());

  // Published *is* applied. Nothing in `main.cpp` reports an idle policy of its
  // own: the option goes into `bootstrap_options`, `acquire_host` publishes it,
  // and the loop reads it back off this record. Reverting `acquire_host` to the
  // launch value publishes the launcher's default instead, and the daemon's own
  // startup line -- which prints what it read back -- then disagrees with it.
  CHECK(record->idle_retirement_ms_ == centurion::host::default_idle_retirement.count());

  // The target is derived from the composition's configured socket path, not
  // composed independently at the call site, so these cannot name two sockets.
  CHECK(record->socket_target_ == std::format("unix:{}", socket.string()));
  CHECK(record->pid_ == static_cast<std::int64_t>(daemon.pid()));
  CHECK(record->identity_.protocol_version_ == centurion::host::canonical_protocol_version);

  // While this host owns the identity its lock is held, so no second owner can
  // take it. Asked of the kernel rather than inferred from the record's presence.
  const auto lock_path = endpoint_lock_path(workspace);
  REQUIRE(lock_path.has_value());
  {
    auto contended = centurion::host::acquire_startup_lock(*lock_path);
    REQUIRE(contended.has_value());
    CHECK_FALSE(contended->has_value());
  }

  REQUIRE(::kill(daemon.pid(), SIGTERM) == 0);
  const auto signalled = std::chrono::steady_clock::now();
  const auto stopped   = daemon.wait(process_timeout);
  const auto latency   = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - signalled);
  REQUIRE(stopped.has_value());
  CHECK(exited_successfully(*stopped));

  // A stop is not bounded by the retirement poll cadence. The loop waits on a
  // condition variable that `request_stop`'s stop-callback notifies, so the
  // signal is observed immediately rather than at the next poll. Replacing that
  // wait with a plain sleep of the poll interval fails this.
  CHECK(latency < std::chrono::milliseconds(1'000));

  const auto host_log = read_file(daemon_out) + read_file(daemon_err);
  INFO(host_log);
  // The number the daemon prints is the one it read back off its own published
  // record, not the one it was configured with -- that read-back is what makes
  // published-equals-applied structural. At the compiled default the two values
  // coincide, so this asserts the read-back *path* runs; the distinction itself
  // is exercised in `tests/host` where the configured grace is 2000ms.
  CHECK(host_log.find(std::format("idle retirement {}ms, published and applied",
                                  centurion::host::default_idle_retirement.count())) != std::string::npos);
  CHECK(host_log.find("centuriond stopping: stop-requested") != std::string::npos);
  CHECK(host_log.find("centuriond stopped cleanly (drained)") != std::string::npos);

  // Retracted, not merely stale: a caller arriving now finds no record to join.
  CHECK(wait_for_no_endpoint_record(workspace, process_timeout));

  // And the identity is genuinely free. This is the half scenario 2905 asks for
  // that file absence alone does not establish -- a host that stopped serving
  // without releasing its `flock` leaves no record and still owns the identity.
  {
    auto reclaimed = centurion::host::acquire_startup_lock(*lock_path);
    REQUIRE(reclaimed.has_value());
    CHECK(reclaimed->has_value());
  }

  // So a subsequent caller starts a *new* host rather than joining a dead one:
  // a fresh instance id, published by a different process.
  auto successor = start_daemon(workspace, port);
  REQUIRE(wait_for_listener(port, process_timeout));
  const auto second = wait_for_endpoint_record(workspace, process_timeout);
  REQUIRE(second.has_value());
  CHECK(second->instance_id_ != record->instance_id_);
  CHECK(second->pid_ == static_cast<std::int64_t>(successor.pid()));
}

TEST_CASE("a second centuriond on one identity joins the live host instead of starting beside it",
          "[daemon][process][host][lifecycle][SCN-2905]") {
  // ADR-0049's exclusion arriving at the stock binary. Two daemons over one
  // database used to race for the socket; the loser now finds a compatible live
  // host, reports it, and exits without starting a second runtime against the
  // same durable state. Deleting the `joined` branch from `main.cpp` makes this
  // fail on the exit status, because the loser would fall through to
  // `open_admission` on a gate it does not own.
  constexpr auto    process_timeout = std::chrono::seconds(20);
  process_workspace workspace;
  const auto        port = reserve_ephemeral_port();
  configure_endpoint(workspace, port);

  auto owner = start_daemon(workspace, port);
  REQUIRE(wait_for_listener(port, process_timeout));
  REQUIRE(wait_for_unix_listener(workspace.config_directory() / "runtime" / "centuriond-v1.sock", process_timeout));
  const auto published = wait_for_endpoint_record(workspace, process_timeout);
  REQUIRE(published.has_value());

  const auto out_path = workspace.next_capture_path("joiner-stdout");
  const auto err_path = workspace.next_capture_path("joiner-stderr");
  auto joiner = spawn(CENTURION_DAEMON_BINARY,
                      {"--database", workspace.database_path().string(), "--migrations", CENTURION_MIGRATIONS, "--listen-port",
                       std::to_string(port), "--max-activities", "1", "--max-workflows", "1"},
                      out_path, err_path, workspace.home_directory());
  const auto joined = joiner.wait(process_timeout);
  REQUIRE(joined.has_value());
  const auto joiner_log = read_file(out_path) + read_file(err_path);
  INFO(joiner_log);
  CHECK(exited_successfully(*joined));
  CHECK(joiner_log.find("already serves this identity") != std::string::npos);

  // The joiner published nothing and displaced nothing: the record still names
  // the original instance, and the original is still serving.
  const auto after = wait_for_endpoint_record(workspace, process_timeout);
  REQUIRE(after.has_value());
  CHECK(after->instance_id_ == published->instance_id_);
  CHECK(after->pid_ == static_cast<std::int64_t>(owner.pid()));
  CHECK(::kill(owner.pid(), 0) == 0);
}

// ---------------------------------------------------------------------------
// Configured runtime policy (task 6741)
// ---------------------------------------------------------------------------
//
// `runtime_configuration::profile_configuration_` and `invocation_configuration_`
// were populated by nothing in the tree: they occurred three times in `src/`,
// twice as their own declarations and once as the read that resolved them. So
// `runtime_policy::resolve_configuration` ran over two empty spans in every
// stock daemon ever started, all eleven closed keys resolved from compiled
// defaults, every provenance read `defaults`, and the effective-configuration
// fingerprint carried by the host identity was a *constant*.
//
// These cases assert the configured value, its provenance and its fingerprint
// as the daemon itself reports them, and then assert the consequence at the
// record on disk and at the process's own exit. Reverting the population in
// `config.cppm` fails every one of them: the resolved value returns to 60000ms,
// the provenance to `defaults`, and the fingerprint to the single constant.

namespace {

struct reported_configuration {
  std::string  fingerprint;
  std::int64_t grace_ms{-1};
  std::string  provenance;
};

// Parsed out of the daemon's own startup line rather than recomputed here: a
// test that recomputed the fingerprint from `resolve_configuration` would pass
// against a daemon that never resolved anything.
auto parse_reported_configuration(std::string_view log) -> std::optional<reported_configuration> {
  constexpr std::string_view marker = "centuriond effective configuration: fingerprint ";
  const auto                 start  = log.find(marker);
  if (start == std::string_view::npos) {
    return std::nullopt;
  }
  auto       rest  = log.substr(start + marker.size());
  const auto comma = rest.find(',');
  if (comma == std::string_view::npos) {
    return std::nullopt;
  }
  reported_configuration parsed;
  parsed.fingerprint = std::string(rest.substr(0, comma));
  rest               = rest.substr(comma);

  constexpr std::string_view grace_marker = "idle_grace ";
  const auto                 grace_start  = rest.find(grace_marker);
  if (grace_start == std::string_view::npos) {
    return std::nullopt;
  }
  rest            = rest.substr(grace_start + grace_marker.size());
  const auto unit = rest.find("ms (provenance ");
  if (unit == std::string_view::npos) {
    return std::nullopt;
  }
  const auto   digits = rest.substr(0, unit);
  std::int64_t value{};
  if (std::from_chars(digits.data(), digits.data() + digits.size(), value).ec != std::errc{}) {
    return std::nullopt;
  }
  parsed.grace_ms  = value;
  rest             = rest.substr(unit + std::string_view("ms (provenance ").size());
  const auto close = rest.find(')');
  if (close == std::string_view::npos) {
    return std::nullopt;
  }
  parsed.provenance = std::string(rest.substr(0, close));
  return parsed;
}

auto write_daemon_config(const process_workspace& workspace, std::string_view json) -> void {
  std::ofstream config(workspace.config_directory() / "config", std::ios::binary | std::ios::trunc);
  config << json;
}

// `--migrate-only` is the cheapest invocation that still resolves the effective
// policy, and it deliberately reaches no listener, no lock and no record: the
// scenario's claim is that the resolved value is observable *before any run
// exists*, so the observation must not depend on a host being started.
auto report_configuration(process_workspace& workspace, std::string_view config_json,
                          const std::vector<std::string>& environment = {}) -> reported_configuration {
  write_daemon_config(workspace, config_json);
  const auto result =
      run_command(workspace, CENTURION_DAEMON_BINARY,
                  {"--migrate-only", "--database", workspace.database_path().string(), "--migrations", CENTURION_MIGRATIONS},
                  std::chrono::seconds(10), environment);
  INFO(result.out + result.err);
  REQUIRE(exited_successfully(result.status));
  auto parsed = parse_reported_configuration(result.out + result.err);
  REQUIRE(parsed.has_value());
  return *parsed;
}

auto refuse_configuration(process_workspace& workspace, std::string_view config_json) -> command_result {
  write_daemon_config(workspace, config_json);
  return run_command(workspace, CENTURION_DAEMON_BINARY,
                     {"--migrate-only", "--database", workspace.database_path().string(), "--migrations", CENTURION_MIGRATIONS},
                     std::chrono::seconds(10));
}

} // namespace

TEST_CASE("the resolved idle grace, its provenance and its fingerprint are observable before any run exists",
          "[daemon][process][configuration][policy][SCN-2917][SCN-2918]") {
  process_workspace workspace;

  // Empty-null (scenario 2917): nothing configured anywhere. The compiled
  // default resolves, and it says so -- `defaults`, not a spelling that would
  // make a chosen 60s and an unchosen one look the same.
  const auto unconfigured = report_configuration(workspace, "{}");
  CHECK(unconfigured.grace_ms == centurion::host::default_idle_retirement.count());
  CHECK(unconfigured.provenance == "defaults");
  CHECK(unconfigured.fingerprint.size() == 64U);

  // The file tier, mapped onto the policy's *profile* tier.
  const auto profiled = report_configuration(workspace, R"({"idle_grace":"2000ms"})");
  CHECK(profiled.grace_ms == 2'000);
  CHECK(profiled.provenance == "profile");

  // The environment tier, mapped onto the policy's *invocation* tier -- the
  // second of the two spans, which no composition in the tree populated either.
  // Asserted through a real variable in the daemon's own environment.
  const auto invoked = report_configuration(workspace, "{}", {"CENTURION_IDLE_GRACE=3000ms"});
  CHECK(invoked.grace_ms == 3'000);
  CHECK(invoked.provenance == "invocation");

  // And the tiers order the way GAP-011 says: the invocation value wins over
  // the profile value rather than merely being applied after it.
  const auto layered = report_configuration(workspace, R"({"idle_grace":"2000ms"})", {"CENTURION_IDLE_GRACE=4000ms"});
  CHECK(layered.grace_ms == 4'000);
  CHECK(layered.provenance == "invocation");

  // Scenario 2918's load-bearing half: the fingerprint is no longer a constant.
  // Four daemons differing only in this one setting produced four fingerprints;
  // before this change all four were the same hash.
  const std::set<std::string> distinct{unconfigured.fingerprint, profiled.fingerprint, invoked.fingerprint, layered.fingerprint};
  CHECK(distinct.size() == 4U);

  // It is a fingerprint of *values*, not of provenance: a profile that restates
  // the compiled default is compatible with a daemon that configured nothing,
  // which is what keeps `verify_compatibility` from refusing joiners over a
  // difference no behaviour can observe.
  const auto restated = report_configuration(workspace, R"({"idle_grace":"60s"})");
  CHECK(restated.grace_ms == centurion::host::default_idle_retirement.count());
  CHECK(restated.provenance == "profile");
  CHECK(restated.fingerprint == unconfigured.fingerprint);

  // No secret reaches the observation. `api_key` and `credential` are excluded
  // from provenance and from the digested canonical string by construction.
  CHECK_FALSE(unconfigured.fingerprint.contains("api_key"));
}

TEST_CASE("a negative, unparseable or over-ceiling idle grace is refused at startup",
          "[daemon][process][configuration][policy][SCN-2915]") {
  process_workspace workspace;

  // Each refusal names the key, and none of them start. The value is checked at
  // the invocation edge rather than at first use, so `--migrate-only` -- which
  // reaches no other resolution site at all -- refuses it too.
  struct refusal {
    std::string_view configuration;
    std::string_view rejected_value;
  };
  for (const auto& [configuration, rejected] : std::array{
           refusal{R"({"idle_grace":"-5ms"})", "-5"},            // negative
           refusal{R"({"idle_grace":"5000"})", "5000"},          // no unit suffix
           refusal{R"({"idle_grace":"90000000ms"})", "90000000"} // above the 24h ceiling
       }) {
    INFO(configuration);
    const auto refused    = refuse_configuration(workspace, configuration);
    const auto diagnostic = refused.out + refused.err;
    INFO(diagnostic);
    REQUIRE(WIFEXITED(refused.status));
    CHECK(WEXITSTATUS(refused.status) == 2);
    CHECK(diagnostic.contains("idle_grace"));

    // Bounded and redacted on the same terms as every other configuration
    // diagnostic: the rejected value never reaches the log, and neither does
    // the configuration file's path.
    CHECK_FALSE(diagnostic.contains(rejected));
    CHECK_FALSE(diagnostic.contains(workspace.config_directory().string()));

    // It did not start with a silently substituted default, which is the
    // failure mode the scenario names: no effective-configuration line was ever
    // reported, because there was no effective configuration.
    CHECK_FALSE(parse_reported_configuration(diagnostic).has_value());
  }
}

namespace {

/** @brief Write an owner-only provider document naming the fixture vendor with `credential`. */
auto write_provider_document(const process_workspace& workspace, std::string_view credential) -> std::filesystem::path {
  const auto file = workspace.home_directory() / "providers.json";
  {
    std::ofstream document(file, std::ios::binary | std::ios::trunc);
    document << std::format(R"({{"schema_version": 1, "providers": {{"fixture": {{
        "command": "/opt/vendor/bin/fixture-vendor", "credential": "{}",
        "state_dir": "/opt/vendor/state", "path": ["/usr/bin", "/bin"],
        "version_range": {{"at_least": "1.4.0", "below": "2.0.0"}}}}}}}})",
                            credential);
  }
  std::filesystem::permissions(file, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::replace);
  return file;
}

} // namespace

TEST_CASE("configured providers enter the fingerprint by credential name, never by value",
          "[daemon][process][configuration][providers][6592]") {
  // Scenario "provider configuration validates and excludes credentials",
  // through the real daemon: its startup line is the fingerprint a joining
  // host is checked against.
  process_workspace workspace;
  const auto        unconfigured = report_configuration(workspace, "{}").fingerprint;

  const auto document = write_provider_document(workspace, "env:CENTURION_6592_TOKEN");
  const auto config   = std::format(R"({{"providers": "{}"}})", document.string());

  const auto launch = [&](std::string_view token_value) {
    write_daemon_config(workspace, config);
    const auto result =
        run_command(workspace, CENTURION_DAEMON_BINARY,
                    {"--migrate-only", "--database", workspace.database_path().string(), "--migrations", CENTURION_MIGRATIONS},
                    std::chrono::seconds(10), {std::format("CENTURION_6592_TOKEN={}", token_value)});
    INFO(result.out + result.err);
    REQUIRE(exited_successfully(result.status));
    // The value is in the daemon's environment; it must reach no output.
    CHECK_FALSE((result.out + result.err).contains(token_value));
    auto parsed = parse_reported_configuration(result.out + result.err);
    REQUIRE(parsed.has_value());
    return parsed->fingerprint;
  };
  const auto first  = launch("canary-token-one-6592");
  const auto second = launch("canary-token-two-6592");

  CHECK(first.size() == 64U);
  CHECK(first == second);       // a different secret value is not a different configuration
  CHECK(first != unconfigured); // but configured providers are

  write_provider_document(workspace, "env:CENTURION_6592_RENAMED");
  CHECK(report_configuration(workspace, config).fingerprint != first); // and the name is part of it
}

TEST_CASE("a daemon with no providers keeps the fingerprint it had", "[daemon][process][configuration][providers][6592]") {
  // An empty `providers` key must not move the fingerprint: existing hosts are
  // checked against it, and a daemon configuring nothing new is the same host.
  process_workspace workspace;
  CHECK(report_configuration(workspace, "{}").fingerprint == report_configuration(workspace, R"({"providers": ""})").fingerprint);
}

TEST_CASE("a malformed provider document fails startup by name", "[daemon][process][configuration][providers][6592]") {
  process_workspace workspace;
  struct refusal {
    std::string_view credential;
    std::string_view named;
  };
  for (const auto& [credential, named] : std::array{refusal{"env:A=B", "no '='"}, refusal{"keychain:x", "\"keychain\""}}) {
    INFO(credential);
    const auto document   = write_provider_document(workspace, credential);
    const auto refused    = refuse_configuration(workspace, std::format(R"({{"providers": "{}"}})", document.string()));
    const auto diagnostic = refused.out + refused.err;
    INFO(diagnostic);
    REQUIRE(WIFEXITED(refused.status));
    CHECK(WEXITSTATUS(refused.status) == 2);
    CHECK(diagnostic.contains("providers.fixture"));
    CHECK(diagnostic.contains(named));
    CHECK_FALSE(parse_reported_configuration(diagnostic).has_value());
  }

  const auto missing = refuse_configuration(
      workspace, std::format(R"({{"providers": "{}"}})", (workspace.home_directory() / "absent.json").string()));
  REQUIRE(WIFEXITED(missing.status));
  CHECK(WEXITSTATUS(missing.status) == 2);
}

TEST_CASE("an unknown configuration key is refused, including the policy snapshot's own field name",
          "[daemon][process][configuration][policy][SCN-2916]") {
  process_workspace workspace;

  // Planar decision 1095's trap, asserted deliberately. `idle_grace_ms` is the
  // JSON field name `policy_snapshot_json` renders the resolved value under. It
  // is not a configuration key, and configuring it must not quietly do nothing.
  const auto refused    = refuse_configuration(workspace, R"({"idle_grace_ms":"2000ms"})");
  const auto diagnostic = refused.out + refused.err;
  INFO(diagnostic);
  REQUIRE(WIFEXITED(refused.status));
  CHECK(WEXITSTATUS(refused.status) == 2);
  CHECK_FALSE(parse_reported_configuration(diagnostic).has_value());

  // The diagnostic does *not* echo the offending key, and this is the
  // established contract rather than an oversight: an unknown key is text an
  // attacker chose, and `redact_configuration_diagnostic` exists so no such
  // text reaches a log. Nor is the refusal misattributed to the real key --
  // `idle_grace` is a prefix of `idle_grace_ms`, and attribution is by
  // quoted exact match precisely so a prefix cannot be reported as the culprit.
  CHECK_FALSE(diagnostic.contains("idle_grace_ms"));
  CHECK_FALSE(diagnostic.contains(R"(configuration key "idle_grace" is invalid)"));

  // A plausible misspelling is refused on the same closed terms.
  const auto misspelled = refuse_configuration(workspace, R"({"idle_grade":"2000ms"})");
  REQUIRE(WIFEXITED(misspelled.status));
  CHECK(WEXITSTATUS(misspelled.status) == 2);

  // And the flag tier is closed by the same grammar that closes every other
  // option: an undeclared option is a parse failure, not an ignored argument.
  const auto flagged = run_command(workspace, CENTURION_DAEMON_BINARY,
                                   {"--idle-grace-ms", "2000", "--migrate-only", "--database", workspace.database_path().string(),
                                    "--migrations", CENTURION_MIGRATIONS});
  REQUIRE(WIFEXITED(flagged.status));
  CHECK(WEXITSTATUS(flagged.status) == 2);
  CHECK((flagged.out + flagged.err).contains("--idle-grace-ms"));

  // The environment tier is NOT closed, and this asserts that gap rather than
  // hiding it. `apply_environment` iterates the declared schema and looks each
  // key up, so a `CENTURION_*` variable naming no declared key is invisible to
  // it -- `CENTURION_IDLE_GRACE_MS` included. Closing it would mean refusing
  // every unrecognised `CENTURION_*` variable, and the build, container and CI
  // surfaces already carry dozens of them (`CENTURION_SOURCE_DIR`,
  // `CENTURION_HOST_UID`, `CENTURION_RELEASE`, ...) that reach a containerised
  // daemon's environment. Task 6798 owns that decision; until it is taken, the
  // daemon starts and keeps its compiled default.
  write_daemon_config(workspace, "{}");
  const auto ignored =
      run_command(workspace, CENTURION_DAEMON_BINARY,
                  {"--migrate-only", "--database", workspace.database_path().string(), "--migrations", CENTURION_MIGRATIONS},
                  std::chrono::seconds(10), {"CENTURION_IDLE_GRACE_MS=2000ms"});
  REQUIRE(exited_successfully(ignored.status));
  const auto unaffected = parse_reported_configuration(ignored.out + ignored.err);
  REQUIRE(unaffected.has_value());
  CHECK(unaffected->provenance == "defaults");
  CHECK(unaffected->grace_ms == centurion::host::default_idle_retirement.count());
}

TEST_CASE("a stock centuriond told to retire after two seconds retires itself",
          "[daemon][process][host][lifecycle][configuration][SCN-2913]") {
  // The scenario that distinguishes built from delivered, and the one that
  // "fails today at every value of the grace" -- because before this change no
  // value of the grace could be configured at all. Every assertion below is
  // about the *configured* 2000ms: at the compiled default the record, the
  // startup line and the exit are identical to a daemon that read nothing.
  constexpr auto    process_timeout = std::chrono::seconds(30);
  process_workspace workspace;
  const auto        port = reserve_ephemeral_port();
  configure_endpoint(workspace, port, R"(,"idle_grace":"2000ms")");

  const auto daemon_out = workspace.next_capture_path("retiring-stdout");
  const auto daemon_err = workspace.next_capture_path("retiring-stderr");
  auto daemon = spawn(CENTURION_DAEMON_BINARY,
                      {"--database", workspace.database_path().string(), "--migrations", CENTURION_MIGRATIONS, "--listen-port",
                       std::to_string(port), "--max-activities", "1", "--max-workflows", "1"},
                      daemon_out, daemon_err, workspace.home_directory());
  REQUIRE(wait_for_listener(port, process_timeout));
  const auto ready = std::chrono::steady_clock::now();

  // Published *is* applied, and now the two are distinguishable: this record
  // carries 2000, not the 60000 that a launcher default, a compiled default and
  // a configured value all collapsed into before.
  const auto record = wait_for_endpoint_record(workspace, process_timeout);
  REQUIRE(record.has_value());
  CHECK(record->idle_retirement_ms_ == 2'000);
  CHECK(record->idle_retirement_ms_ != centurion::host::default_idle_retirement.count());

  // Nobody asks it to stop. It ends because it decided to.
  const auto retired  = daemon.wait(process_timeout);
  const auto lifetime = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - ready);
  REQUIRE(retired.has_value());
  CHECK(exited_successfully(*retired));

  // It stayed alive *through* the grace rather than exiting at readiness: the
  // grace is a delay the host serves, not a flag that ends it.
  CHECK(lifetime >= std::chrono::milliseconds(2'000));

  const auto host_log = read_file(daemon_out) + read_file(daemon_err);
  INFO(host_log);
  const auto reported = parse_reported_configuration(host_log);
  REQUIRE(reported.has_value());
  CHECK(reported->grace_ms == 2'000);
  CHECK(reported->provenance == "profile");
  CHECK(host_log.contains("idle retirement 2000ms, published and applied"));
  CHECK(host_log.contains("centuriond stopping: idle-retirement"));
  CHECK(host_log.contains("centuriond stopped cleanly (drained)"));

  // And it left the identity as an explicit stop leaves it: record retracted,
  // lock released, so the next caller starts a host rather than joining a dead
  // one.
  CHECK(wait_for_no_endpoint_record(workspace, process_timeout));
  const auto lock_path = endpoint_lock_path(workspace);
  REQUIRE(lock_path.has_value());
  auto reclaimed = centurion::host::acquire_startup_lock(*lock_path);
  REQUIRE(reclaimed.has_value());
  CHECK(reclaimed->has_value());
}

TEST_CASE("two daemons whose configuration profiles differ contend for one identity and the loser is refused",
          "[daemon][process][host][lifecycle][configuration][adr-0053]") {
  // The behaviour ADR-0053 recorded as deliberate and this task makes
  // reachable. `identity_digest` excludes `profile_fingerprint_` on purpose, so
  // two profiles over one database take the *same* lock and contend, rather
  // than taking different locks and both running against that database. The
  // loser is refused by `verify_compatibility` -- which was unreachable while
  // the fingerprint was a constant, because every daemon presented the same one.
  constexpr auto    process_timeout = std::chrono::seconds(30);
  process_workspace workspace;
  const auto        port = reserve_ephemeral_port();

  // 60s is the compiled default restated, so the owner's fingerprint is the
  // stock one and the difference below is the *only* difference between them.
  configure_endpoint(workspace, port, R"(,"idle_grace":"60s")");
  auto owner = start_daemon(workspace, port);
  REQUIRE(wait_for_listener(port, process_timeout));
  const auto published = wait_for_endpoint_record(workspace, process_timeout);
  REQUIRE(published.has_value());

  configure_endpoint(workspace, port, R"(,"idle_grace":"2000ms")");
  const auto out_path   = workspace.next_capture_path("mismatched-stdout");
  const auto err_path   = workspace.next_capture_path("mismatched-stderr");
  auto       mismatched = spawn(CENTURION_DAEMON_BINARY,
                                {"--database", workspace.database_path().string(), "--migrations", CENTURION_MIGRATIONS,
                                 "--listen-port", std::to_string(port), "--max-activities", "1", "--max-workflows", "1"},
                                out_path, err_path, workspace.home_directory());
  const auto refused    = mismatched.wait(process_timeout);
  REQUIRE(refused.has_value());
  const auto refused_log = read_file(out_path) + read_file(err_path);
  INFO(refused_log);

  // Refused, not joined: an operator who edits the idle grace and starts a
  // second daemon beside a live one is told so instead of silently running
  // under the *first* daemon's policy.
  REQUIRE(WIFEXITED(*refused));
  CHECK(WEXITSTATUS(*refused) == 1);
  CHECK(refused_log.contains("host froze configuration"));
  CHECK_FALSE(refused_log.contains("already serves this identity"));

  // Abbreviated digests only: the refusal discloses no configuration content.
  CHECK_FALSE(refused_log.contains("2000ms\""));

  // The live owner is untouched: it still owns the identity and still serves.
  const auto after = wait_for_endpoint_record(workspace, process_timeout);
  REQUIRE(after.has_value());
  CHECK(after->instance_id_ == published->instance_id_);
  CHECK(after->pid_ == static_cast<std::int64_t>(owner.pid()));
  CHECK(::kill(owner.pid(), 0) == 0);
}

TEST_CASE("the deployment topology is configuration, validated at startup", "[daemon][process][configuration][topology][6604]") {
  // Tech spec D3: host_native or containerised, nothing else, and the
  // installed image declares itself through the environment override.
  process_workspace workspace;
  static_cast<void>(report_configuration(workspace, "{}"));
  static_cast<void>(report_configuration(workspace, R"({"deployment":"host_native"})"));
  static_cast<void>(report_configuration(workspace, R"({"deployment":"containerised"})"));
  static_cast<void>(report_configuration(workspace, "{}", {"CENTURION_DEPLOYMENT=containerised"}));

  const auto refused    = refuse_configuration(workspace, R"({"deployment":"docker"})");
  const auto diagnostic = refused.out + refused.err;
  INFO(diagnostic);
  REQUIRE(WIFEXITED(refused.status));
  CHECK(WEXITSTATUS(refused.status) == 2);
  CHECK(diagnostic.contains("deployment"));
}
