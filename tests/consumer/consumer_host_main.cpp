/**
 * @file
 * @brief A consumer host in a genuinely separate process, for the cases that must end one abruptly.
 *
 * Task 6478's crash (scenario 2689) and restart (scenario 2688) cases both need a host that can be ended
 * without running a line of its own shutdown code. That host must be a real process: a destroyed listener
 * object is not a crash, and a handler that parks forever also parks its host's shutdown, so an in-process
 * host holding one cannot be torn down at all.
 *
 * It is a separate *executable* rather than a `fork()` from the test binary, and that is a correctness
 * requirement rather than a preference. By the time those cases run, the test process has already stood up
 * and torn down gRPC servers and channels for the earlier cases, so it holds gRPC's own threads and locks.
 * `fork()` copies that state into a child in which those threads do not exist, and the child then inherits
 * mutexes no one will ever unlock; the observed symptom was a child whose Unix listener accepted the
 * connection but never completed the HTTP/2 handshake, surfacing in the parent as "connection attempt timed
 * out before receiving SETTINGS frame" on roughly one run in three. `posix_spawn` of this binary starts from
 * a clean address space and has no such hazard -- the same reason `tests/source_consumer`'s fixture spawns
 * its caller rather than forking it.
 *
 * The process never exits on its own. Its parent kills it, which is the whole point.
 * @see consumer_recovery_tests.cpp
 */
#include <csignal>
import centurion.activity;
import centurion.async;
import centurion.config;
import centurion.daemon;
import centurion.extension;
import centurion.store;
import std;

namespace {

constexpr std::string_view contract_namespace = "acme";
constexpr std::string_view contract_name      = "transform";
constexpr std::uint32_t    contract_version   = 1;
constexpr std::string_view listener_principal = "acme.consumer-host";

/** @brief Exit codes; each names exactly one failed step, so a parent can say which. */
enum class exit_code : int {
  usage              = 64,
  register_extension = 65,
  authorize          = 66,
  runtime_failed     = 67,
};

/**
 * @brief The consumer's activity implementation: echo the input, then park on the second activity.
 *
 * "Second" is decided from the attempt's own input rather than from a counter, so it is deterministic
 * across a restart: the first activity receives the run input, and the second receives the first's result,
 * which is the only one of the two carrying `produced_by`.
 */
class host_handler final : public centurion::extension::activity_handler {
  std::filesystem::path _marker;
  bool                  _park_on_first;

public:
  host_handler(std::filesystem::path marker, bool park_on_first) : _marker(std::move(marker)), _park_on_first(park_on_first) {
  }

  auto execute(centurion::async::task_scope& owned_work, centurion::activity::activity_context context)
      -> centurion::async::task<centurion::activity::execution_result> override {
    (void)owned_work;
    const auto& input  = context.claim_.activity_.input_json_;
    const bool  second = input.find(R"("produced_by")") != std::string::npos;

    // Written after the attempt is durably claimed, so a parent that sees this file knows an attempt is in
    // flight whose result has not been accepted. A file rather than the database: the parent would
    // otherwise contend for the very database this process is driving.
    std::ofstream(std::filesystem::path(_marker.string() + (second ? "-second" : "-first"))) << context.claim_.attempt_.id_;

    if (_park_on_first || second) {
      while (true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
    }

    const auto subject = [&input]() -> std::string {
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
        .result_json_   = std::format(R"json({{"produced_by":"{}.{}@{}","subject":"{}"}})json", contract_namespace, contract_name,
                                      contract_version, subject),
        .error_class_   = {},
        .error_message_ = {},
        .error_json_    = std::nullopt,
        .retry_after_   = std::nullopt,
    };
  }
};

} // namespace

auto main(int argc, char** argv) -> int {
  // An embedding host owns process signals, and must ignore SIGPIPE as
  // centuriond does: libuv leaves it to the application outside Apple's
  // SO_NOSIGPIPE, so a client closing early would otherwise kill this host.
  ::signal(SIGPIPE, SIG_IGN);
  if (argc != 7) {
    std::println("usage: consumer-host <migrations> <database> <socket> <port> <park-on-first:0|1> <marker>");
    return static_cast<int>(exit_code::usage);
  }
  const std::filesystem::path migrations{argv[1]};
  const std::filesystem::path database{argv[2]};
  const std::filesystem::path socket{argv[3]};
  const auto                  port          = static_cast<std::uint16_t>(std::stoul(argv[4]));
  const bool                  park_on_first = std::string_view(argv[5]) == "1";
  const std::filesystem::path marker{argv[6]};

  // The host owns the registry and the executor its handlers' owned work is bound to, so both outlive every
  // attempt the runtime dispatches (ADR-0051's supervision boundary).
  centurion::async::thread_executor executor;
  auto                              extensions = std::make_shared<centurion::extension::registry>();
  if (!extensions->register_extension(
          centurion::extension::activity_descriptor{
              .namespace_               = std::string(contract_namespace),
              .name_                    = std::string(contract_name),
              .contract_version_        = contract_version,
              .input_schema_digest_     = std::string(64, 'a'),
              .result_schema_digest_    = std::string(64, 'b'),
              .result_nullable_         = true,
              .effect_                  = centurion::store::activity_effect::pure,
              .required_capabilities_   = {},
              .max_concurrent_attempts_ = 1,
          },
          [marker, park_on_first] { return std::make_unique<host_handler>(marker, park_on_first); }, executor)) {
    std::println("consumer host: register extension failed");
    return static_cast<int>(exit_code::register_extension);
  }
  if (!extensions->authorize("acme.transform@1", {})) {
    std::println("consumer host: authorize failed");
    return static_cast<int>(exit_code::authorize);
  }

  centurion::config::service_plane_snapshot service_plane;
  service_plane.local_.enabled_   = true;
  service_plane.local_.socket_    = socket;
  service_plane.local_.principal_ = std::string(listener_principal);
  service_plane.local_.scopes_    = {"centurion.local.v1"};

  std::stop_source           stop;
  centurion::daemon::runtime runtime(centurion::daemon::runtime_configuration{
      .database_path_            = database,
      .migrations_path_          = migrations,
      .extensions_               = extensions,
      .mode_                     = centurion::daemon::run_mode::continuous,
      .max_activity_concurrency_ = 1,
      .activity_poll_interval_   = std::chrono::milliseconds(10),
      .workflow_poll_interval_   = std::chrono::milliseconds(10),
      .shutdown_token_           = stop.get_token(),
      // The owner-only Unix listener is composed behind the same `transport_.enabled_` gate as the loopback
      // TCP adapter, so a host that wants only the local socket must still be given a port. That coupling is
      // a consumer-facing wart `docs/library-consumption.md` records rather than one this fixture hides.
      .transport_     = {.enabled_ = true, .port_ = port, .token_ = std::string(64, 'e')},
      .service_plane_ = service_plane,
  });
  if (!runtime.initialize()) {
    std::println("consumer host: runtime failed to initialize");
    return static_cast<int>(exit_code::runtime_failed);
  }

  // Never returns. The parent ends this process, which is what the cases using it are about.
  while (true) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}
