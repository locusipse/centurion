/**
 * @file
 * @brief A thin out-of-tree host: registers a consumer-owned activity implementation and serves the runtime.
 *
 * This is one half of the independent-consumer acceptance fixture (scenario 2687). It builds against the
 * public `centurion::runtime`, `centurion::extension`, and `centurion::store` targets only, and it owns
 * exactly the three things ADR-0042 assigns to a host: process lifetime, the extension registry (with the
 * executor its handlers' owned work is bound to), and the installed bundle catalog.
 *
 * It deliberately implements no Centurion behavior of its own. The activity below is the *consumer's*
 * code: an `extension::activity_handler` subclass compiled outside this repository's own targets, reached
 * through nothing but the abstract interface `centurion.extension` exports.
 *
 * Non-zero exit codes are distinct so the driving CMake scenario can say which step failed rather than
 * only that the fixture did not succeed.
 * @see tests/source_consumer/run_extension_consumer.cmake
 * @see tests/source_consumer/extension_fixture/client_main.cpp
 * @see docs/adr/0052-host-composed-extension-runtime.md
 */
#include <arpa/inet.h>
#include <csignal>
#include <netinet/in.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

import centurion.activity;
import centurion.async;
import centurion.config;
import centurion.daemon;
import centurion.extension;
import centurion.store;
import std;

extern char** environ;

namespace {

/** @brief Exit codes this host reports; each names exactly one failed step. */
enum class exit_code : int {
  ok                  = 0,
  usage               = 64,
  migrate_failed      = 65,
  bundle_open_failed  = 66,
  bundle_install      = 67,
  bundle_publish      = 68,
  register_extension  = 69,
  authorize_extension = 70,
  runtime_failed      = 71,
  socket_never_ready  = 72,
  client_spawn_failed = 73,
  client_failed       = 74,
  shutdown_failed     = 75,
  handler_never_ran   = 76,
};

/** @brief The consumer's frozen contract identity; the client asserts this exact string reaches it. */
constexpr std::string_view contract_namespace = "acme";
constexpr std::string_view contract_name      = "transform";
constexpr std::uint32_t    contract_version   = 1;

/** @brief The bundle a caller starts; its Lua schedules the consumer contract above by qualified name. */
constexpr std::string_view bundle_name = "acme.consumer-fixture";
constexpr std::string_view bundle_definition =
    R"lua(local produced = workflow.activity("transform", "acme.transform@1", workflow.input())
return workflow.complete(produced))lua";

/** @brief A bundle contract declaring the one field this fixture's caller must supply. */
constexpr std::string_view bundle_input_contract =
    R"json({"schema_version":1,"required":{"subject":"string"},"additional_properties":false})json";

/** @brief The principal the owner-only Unix listener attributes every accepted call to. */
constexpr std::string_view listener_principal = "acme.consumer-host";

/**
 * @brief The provider bundle (task 6603): the fixture vendor edits a registered workspace and the stock
 *   `filesystem.workspace.read` activity reads back what it wrote. Its grants are exactly the capabilities
 *   those two stock contracts require (ADR-0068).
 */
constexpr std::string_view agent_bundle_name = "acme.agent-fixture";

/** @brief The workspace the provider bundle runs in, owned by the listener principal. */
constexpr std::uint32_t agent_workspace_seed = 0x70;

/**
 * @brief The consumer's own activity implementation, reached only through the public abstract interface.
 *
 * It derives its result from its input rather than returning a constant, so a result that arrives at the
 * caller proves this instance ran on this attempt's input -- a fixed literal would still be produced by a
 * handler that ignored its context entirely.
 */
class transform_handler final : public centurion::extension::activity_handler {
  std::shared_ptr<std::atomic_size_t> _executions;

public:
  explicit transform_handler(std::shared_ptr<std::atomic_size_t> executions) : _executions(std::move(executions)) {
  }

  auto execute(centurion::async::task_scope& owned_work, centurion::activity::activity_context context)
      -> centurion::async::task<centurion::activity::execution_result> override {
    (void)owned_work;
    _executions->fetch_add(1, std::memory_order_acq_rel);
    // The input arrives as the caller's canonical JSON. Echo the caller's `subject` back inside a result
    // shape only this handler produces, and stamp the attempt this instance was created for.
    const auto& input   = context.claim_.activity_.input_json_;
    const auto  subject = [&input]() -> std::string {
      const auto key = std::string_view(R"("subject")");
      const auto at  = input.find(key);
      if (at == std::string::npos) {
        return {};
      }
      const auto open = input.find('"', input.find(':', at + key.size()) + 1U);
      if (open == std::string::npos) {
        return {};
      }
      const auto close = input.find('"', open + 1U);
      if (close == std::string::npos) {
        return {};
      }
      return input.substr(open + 1U, close - open - 1U);
    }();
    co_return centurion::activity::execution_result{
        .status_        = centurion::activity::execution_status::succeeded,
        .result_json_   = std::format(R"json({{"produced_by":"{}.{}@{}","subject":"{}","attempt":"{}"}})json", contract_namespace,
                                      contract_name, contract_version, subject, context.claim_.attempt_.id_),
        .error_class_   = {},
        .error_message_ = {},
        .error_json_    = std::nullopt,
        .retry_after_   = std::nullopt,
    };
  }
};

auto descriptor() -> centurion::extension::activity_descriptor {
  return centurion::extension::activity_descriptor{
      .namespace_            = std::string(contract_namespace),
      .name_                 = std::string(contract_name),
      .contract_version_     = contract_version,
      .input_schema_digest_  = std::string(64, 'a'),
      .result_schema_digest_ = std::string(64, 'b'),
      .result_nullable_      = false,
      // `pure` keeps this fixture free of external effects: the happy path this task owns proves
      // composition and dispatch, not the evidence and reconciliation contracts ADR-0046 governs.
      .effect_                  = centurion::store::activity_effect::pure,
      .required_capabilities_   = {},
      .max_concurrent_attempts_ = 2,
  };
}

/** @brief Reserve a loopback port the runtime's TCP adapter can bind; see the note at its use site. */
auto reserve_ephemeral_port() -> std::uint16_t {
  const int socket_fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (socket_fd < 0) {
    return 0;
  }
  ::sockaddr_in address{};
  address.sin_family      = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port        = 0;
  std::uint16_t reserved  = 0;
  if (::bind(socket_fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0) {
    ::socklen_t length = sizeof(address);
    if (::getsockname(socket_fd, reinterpret_cast<::sockaddr*>(&address), &length) == 0) {
      reserved = ntohs(address.sin_port);
    }
  }
  ::close(socket_fd);
  return reserved;
}

/** @brief Report whether the owner-only socket exists, is owner-owned, and accepts a connection. */
auto socket_ready(const std::filesystem::path& socket_path) -> bool {
  struct ::stat status{};
  if (::lstat(socket_path.c_str(), &status) != 0 || !S_ISSOCK(status.st_mode) || status.st_uid != ::geteuid() ||
      (status.st_mode & 0077U) != 0U) {
    return false;
  }
  const int socket_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (socket_fd < 0) {
    return false;
  }
  ::sockaddr_un address{};
  address.sun_family = AF_UNIX;
  const auto native  = socket_path.native();
  if (native.size() + 1U > sizeof(address.sun_path)) {
    ::close(socket_fd);
    return false;
  }
  std::memcpy(address.sun_path, native.c_str(), native.size() + 1U);
  const bool connected = ::connect(socket_fd, reinterpret_cast<const ::sockaddr*>(&address), sizeof(address)) == 0;
  ::close(socket_fd);
  return connected;
}

auto uuid(std::uint32_t seed) -> std::string {
  return std::format("01930000-0000-7000-8000-{:012x}", seed);
}

auto now() -> centurion::store::timestamp {
  return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
}

/** @brief Install and publish the fixture bundle; installation is a host-process capability, never an RPC. */
auto install_bundle(const std::filesystem::path& database_path) -> bool {
  auto database = centurion::store::database::open(centurion::store::options{.path_ = database_path});
  if (!database) {
    std::println("consumer host: open database: {}", database.error().message());
    return false;
  }
  centurion::store::bundle_repository bundles(*database);
  const auto                          installed_at = now();
  auto                                installed =
      bundles.install(centurion::store::install_workflow_bundle_request{
          .id_       = uuid(0x01),
          .identity_ = centurion::store::workflow_bundle_identity{.name_                  = std::string(bundle_name),
                                                                  .version_               = 1,
                                                                  .input_contract_json_   = std::string(bundle_input_contract),
                                                                  .input_contract_sha256_ = std::string(64, 'c'),
                                                                  .authorized_principals_ = {std::string(listener_principal)}},
          .definition_ =
              centurion::store::workflow_definition{
                  .id_            = uuid(0x02),
                  .name_          = std::string(bundle_name),
                  .version_       = 1,
                  .source_        = std::string(bundle_definition),
                  .source_sha256_ = std::string(64, 'd'),
                  .lua_version_   = "5.5",
                  // The contract-resolving surface. A runtime that composed no extension registry
                  // registers no evaluator for this version, and the run never evaluates.
                  .engine_version_        = "lua-5.5-v3",
                  .capabilities_json_     = "{}",
                  .default_policy_json_   = "{}",
                  .origin_                = centurion::store::workflow_origin::file,
                  .created_by_session_id_ = std::nullopt,
                  .created_at_            = installed_at,
              },
          .installed_at_ = installed_at,
      });
  if (!installed) {
    std::println("consumer host: install bundle: {}", installed.error().message());
    return false;
  }
  if (auto published = bundles.publish(bundle_name, 1, installed_at); !published) {
    std::println("consumer host: publish bundle: {}", published.error().message());
    return false;
  }
  return true;
}

/** @brief Register the agent workspace for the listener principal and install the bundle that runs in it. */
auto install_agent_bundle(const std::filesystem::path& database_path, const std::filesystem::path& workspace_root) -> bool {
  auto database = centurion::store::database::open(centurion::store::options{.path_ = database_path});
  if (!database) {
    std::println("consumer host: open database: {}", database.error().message());
    return false;
  }
  const auto                             at           = now();
  const auto                             workspace_id = uuid(agent_workspace_seed);
  centurion::store::workspace_repository workspaces(*database);
  if (auto registered = workspaces.register_root(centurion::store::workspace_registration{
          .id_                    = workspace_id,
          .grant_id_              = uuid(agent_workspace_seed + 1U),
          .workspace_key_         = "registered:consumer-agent",
          .display_name_          = std::nullopt,
          .canonical_host_path_   = workspace_root.string(),
          .canonical_daemon_path_ = workspace_root.string(),
          .mount_mode_            = centurion::store::workspace_mount_mode::read_write,
          .registration_mode_     = centurion::store::workspace_registration_mode::host_native,
          .owner_principal_       = std::string(listener_principal),
          .created_at_            = at});
      !registered) {
    std::println("consumer host: register workspace: {}", registered.error().message());
    return false;
  }
  const auto source = std::format(
      R"lua(local edited = workflow.activity("agent", "provider.agent.fixture@1", '{{"vendor":"fixture","brief":"fixture:write-file","workspace":"{0}","tool_access":"edit"}}')
local read = workflow.activity("read", "filesystem.workspace.read@1", '{{"workspace":"{0}","path":"fixture-output.txt"}}')
return workflow.complete(read))lua",
      workspace_id);
  centurion::store::bundle_repository bundles(*database);
  auto                                installed = bundles.install(centurion::store::install_workflow_bundle_request{
      .id_ = uuid(0x03),
      .identity_ =
          centurion::store::workflow_bundle_identity{
              .name_                  = std::string(agent_bundle_name),
              .version_               = 1,
              .input_contract_json_   = R"json({"schema_version":1,"required":{},"additional_properties":true})json",
              .input_contract_sha256_ = std::string(64, 'c'),
              .authorized_principals_ = {std::string(listener_principal)}},
      .definition_ =
          centurion::store::workflow_definition{.id_                    = uuid(0x04),
                                                .name_                  = std::string(agent_bundle_name),
                                                .version_               = 1,
                                                .source_                = source,
                                                .source_sha256_         = std::string(64, 'e'),
                                                .lua_version_           = "5.5",
                                                .engine_version_        = "lua-5.5-v3",
                                                .capabilities_json_     = "{}",
                                                .default_policy_json_   = "{}",
                                                .origin_                = centurion::store::workflow_origin::file,
                                                .created_by_session_id_ = std::nullopt,
                                                .created_at_            = at,
                                                .capability_grants_ = {"filesystem.workspace.read", "process.provider.agent"}},
      .installed_at_ = at,
  });
  if (!installed) {
    std::println("consumer host: install agent bundle: {}", installed.error().message());
    return false;
  }
  if (auto published = bundles.publish(agent_bundle_name, 1, at); !published) {
    std::println("consumer host: publish agent bundle: {}", published.error().message());
    return false;
  }
  return true;
}

/** @brief The fixture vendor as a host-native deployment would configure it. */
auto fixture_provider(const std::filesystem::path& command, const std::filesystem::path& state)
    -> centurion::config::provider_configuration {
  return centurion::config::provider_configuration{
      .providers_ = {centurion::config::provider_settings{.vendor_           = "fixture",
                                                          .command_          = command,
                                                          .credential_       = {},
                                                          .state_dir_        = state,
                                                          .path_             = {"/usr/bin", "/bin"},
                                                          .version_range_    = {.at_least_ = "1.4.0", .below_ = "2.0.0"},
                                                          .default_model_    = std::nullopt,
                                                          .default_deadline_ = std::nullopt,
                                                          .usage_trusted_    = std::nullopt}}};
}

} // namespace

auto main(int argc, char** argv) -> int {
  // An embedding host owns process signals, and must ignore SIGPIPE as
  // centuriond does: libuv leaves it to the application outside Apple's
  // SO_NOSIGPIPE, so a client closing early would otherwise kill this host.
  ::signal(SIGPIPE, SIG_IGN);
  if (argc != 5 && argc != 6) {
    std::println("usage: consumer-host <migrations> <database> <socket> <client-binary> [fixture-vendor]");
    return static_cast<int>(exit_code::usage);
  }
  const std::filesystem::path migrations_path{argv[1]};
  const std::filesystem::path database_path{argv[2]};
  const std::filesystem::path socket_path{argv[3]};
  std::string                 client_binary{argv[4]};
  // With a vendor binary the host also composes the provider family and the stock workspace activities,
  // and the client runs a second bundle through them (task 6603).
  const bool agent_leg = argc == 6;

  if (auto migrated = centurion::daemon::migrate_database(database_path, migrations_path); !migrated) {
    std::println("consumer host: migrate: {}", migrated.error());
    return static_cast<int>(exit_code::migrate_failed);
  }
  if (!install_bundle(database_path)) {
    return static_cast<int>(exit_code::bundle_install);
  }
  std::optional<centurion::config::provider_configuration> providers;
  if (agent_leg) {
    const auto workspace_root = database_path.parent_path() / "agent-workspace";
    std::filesystem::create_directories(workspace_root);
    if (!install_agent_bundle(database_path, workspace_root)) {
      return static_cast<int>(exit_code::bundle_install);
    }
    providers = fixture_provider(argv[5], database_path.parent_path() / "fixture-state");
  }

  // The host owns the registry and the executor its handlers' owned work is bound to, so those objects
  // outlive every attempt the runtime dispatches (ADR-0051's supervision boundary).
  centurion::async::thread_executor extension_executor;
  auto                              executions = std::make_shared<std::atomic_size_t>(0);
  auto                              extensions = std::make_shared<centurion::extension::registry>();
  if (auto registered = extensions->register_extension(
          descriptor(), [executions] { return std::make_unique<transform_handler>(executions); }, extension_executor);
      !registered) {
    std::println("consumer host: register extension: {}", registered.error().message());
    return static_cast<int>(exit_code::register_extension);
  }
  // Registration proves an implementation exists; authorization is what permits invoking it.
  if (auto authorized = extensions->authorize("acme.transform@1", {}); !authorized) {
    std::println("consumer host: authorize extension: {}", authorized.error().message());
    return static_cast<int>(exit_code::authorize_extension);
  }

  centurion::config::service_plane_snapshot service_plane;
  service_plane.local_.enabled_   = true;
  service_plane.local_.socket_    = socket_path;
  service_plane.local_.principal_ = std::string(listener_principal);
  service_plane.local_.scopes_    = {"centurion.local.v1"};

  // The owner-only Unix listener is composed behind the same `transport_.enabled_` gate as the loopback
  // TCP adapter, so a consumer that wants only the local socket must still resolve a port and a bearer
  // token. That coupling is a consumer-facing wart this fixture surfaces rather than works around; see
  // docs/library-consumption.md.
  const auto loopback_port = reserve_ephemeral_port();
  if (loopback_port == 0) {
    std::println("consumer host: could not reserve a loopback port");
    return static_cast<int>(exit_code::runtime_failed);
  }

  std::mutex                                      outcome_mutex;
  std::optional<std::expected<void, std::string>> outcome;
  {
    std::jthread serving([&](std::stop_token token) {
      centurion::daemon::runtime runtime(centurion::daemon::runtime_configuration{
          .database_path_            = database_path,
          .migrations_path_          = migrations_path,
          .providers_                = providers,
          .extensions_               = extensions,
          .mode_                     = centurion::daemon::run_mode::continuous,
          .max_activity_concurrency_ = 2,
          .activity_poll_interval_   = std::chrono::milliseconds(10),
          .workflow_poll_interval_   = std::chrono::milliseconds(10),
          .shutdown_token_           = token,
          .transport_                = {.enabled_ = true, .port_ = loopback_port, .token_ = std::string(64, 'e')},
          .service_plane_            = service_plane,
      });
      if (auto initialized = runtime.initialize(); !initialized) {
        std::scoped_lock lock(outcome_mutex);
        outcome = std::unexpected(initialized.error());
        return;
      }
      while (!token.stop_requested() && runtime.running()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
      auto             stopped = runtime.shutdown();
      std::scoped_lock lock(outcome_mutex);
      outcome = std::move(stopped);
    });

    bool ready = false;
    for (int attempt = 0; attempt < 600 && !ready; ++attempt) {
      {
        std::scoped_lock lock(outcome_mutex);
        if (outcome) {
          break;
        }
      }
      ready = socket_ready(socket_path);
      if (!ready) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
    }
    if (!ready) {
      std::scoped_lock lock(outcome_mutex);
      if (outcome && !*outcome) {
        std::println("consumer host: runtime failed to start: {}", outcome->error());
        return static_cast<int>(exit_code::runtime_failed);
      }
      std::println("consumer host: owner-only socket never became ready at {}", socket_path.string());
      serving.request_stop();
      return static_cast<int>(exit_code::socket_never_ready);
    }

    // The caller is a genuinely separate process linking only `centurion::client`. It never shares this
    // host's address space, its store handle, or its extension registry.
    std::string          socket_argument(socket_path.string());
    std::string          principal_argument(listener_principal);
    std::string          bundle_argument(bundle_name);
    std::string          agent_argument(agent_bundle_name);
    std::array<char*, 6> arguments{client_binary.data(),
                                   socket_argument.data(),
                                   bundle_argument.data(),
                                   principal_argument.data(),
                                   agent_leg ? agent_argument.data() : nullptr,
                                   nullptr};
    ::pid_t              client_pid = 0;
    if (::posix_spawn(&client_pid, client_binary.c_str(), nullptr, nullptr, arguments.data(), environ) != 0) {
      std::println("consumer host: could not spawn the consumer client at {}", client_binary);
      serving.request_stop();
      return static_cast<int>(exit_code::client_spawn_failed);
    }
    int client_status = 0;
    ::waitpid(client_pid, &client_status, 0);
    serving.request_stop();
    if (!WIFEXITED(client_status) || WEXITSTATUS(client_status) != 0) {
      std::println("consumer host: client process failed (status {})", client_status);
      return static_cast<int>(exit_code::client_failed);
    }
  }

  {
    std::scoped_lock lock(outcome_mutex);
    if (!outcome || !*outcome) {
      std::println("consumer host: runtime shutdown failed: {}",
                   outcome ? outcome->error() : std::string("runtime produced no outcome"));
      return static_cast<int>(exit_code::shutdown_failed);
    }
  }
  // The client already proved the *result* came back over the wire; this proves the result was produced
  // in this process by this handler rather than by anything Centurion ships.
  if (executions->load(std::memory_order_acquire) == 0U) {
    std::println("consumer host: the consumer's activity handler was never invoked");
    return static_cast<int>(exit_code::handler_never_ran);
  }
  std::println("consumer host: consumer-implemented contract executed {} time(s)", executions->load(std::memory_order_acquire));
  return static_cast<int>(exit_code::ok);
}
