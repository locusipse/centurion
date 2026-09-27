// The provider activity handler (plan 1045, tasks 6591/6600): ownership,
// workspace, recorded launch, driven with the fixture vendor.

#include "run_service.hpp"

#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

import centurion.activity;
import centurion.async;
import centurion.command_exec;
import centurion.config;
import centurion.crypto;
import centurion.exec;
import centurion.extension;
import centurion.notify;
import centurion.provider;
import centurion.store;
import centurion.workspace_activity;

namespace {

namespace cs = centurion::service;

constexpr std::string_view owner      = "centurion:host:a";
constexpr std::string_view stranger   = "centurion:host:b";
constexpr std::string_view definition = "019a0000-0000-7000-8000-000000000001";

auto uuid(std::uint64_t value) -> std::string {
  return std::format("019a2000-0000-7000-8000-{:012x}", value);
}

constexpr auto fixed_time() -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'793'000'000'000));
}

auto sql_text(const std::filesystem::path& path, std::string_view sql) -> std::string {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query{};
  REQUIRE(sqlite3_prepare_v2(connection, std::string(sql).c_str(), -1, &query, nullptr) == SQLITE_OK);
  std::string value = "<no row>";
  if (sqlite3_step(query) == SQLITE_ROW) {
    const auto* text = sqlite3_column_text(query, 0);
    value            = text == nullptr ? "<null>" : reinterpret_cast<const char*>(text);
  }
  sqlite3_finalize(query);
  sqlite3_close(connection);
  return value;
}

void seed(const std::filesystem::path& path, std::string_view sql) {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_exec(connection, "pragma foreign_keys = on", nullptr, nullptr, nullptr) == SQLITE_OK);
  char*      message{};
  const auto status   = sqlite3_exec(connection, std::string(sql).c_str(), nullptr, nullptr, &message);
  const auto reported = message == nullptr ? std::string{} : std::string(message);
  sqlite3_free(message);
  sqlite3_close(connection);
  INFO(reported);
  REQUIRE(status == SQLITE_OK);
}

/**
 * @brief A migrated database holding one bundle run the owner admitted, one
 *   activity and attempt in it, a workspace for each principal, and the
 *   fixture vendor's projected provider policy.
 */
class fixture {
  std::filesystem::path _root;

public:
  std::string                        run_id_;
  std::string                        owner_workspace_    = uuid(0x70);
  std::string                        stranger_workspace_ = uuid(0x71);
  centurion::provider::host_settings host_;

  explicit fixture(std::string_view name)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-provider-host-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root / "owner-workspace");
    std::filesystem::create_directories(_root / "stranger-workspace");
    std::filesystem::create_directories(_root / "attempts");
    std::filesystem::create_directories(_root / "transcripts");
    auto database = centurion::store::database::open({.path_ = database_path()});
    REQUIRE(database.has_value());
    auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
    REQUIRE(migrations.has_value());
    REQUIRE(migrations->run(*database).has_value());

    // A bundle run the OWNER admitted, through the real service path.
    centurion::store::bundle_repository   bundles(*database);
    centurion::store::workflow_repository workflows(*database);
    auto                                  installed = bundles.install(centurion::store::install_workflow_bundle_request{
        .id_ = uuid(0x01),
        .identity_ =
            centurion::store::workflow_bundle_identity{
                .name_                  = "acme.agent",
                .version_               = 1,
                .input_contract_json_   = R"json({"schema_version":1,"required":{},"additional_properties":true})json",
                .input_contract_sha256_ = std::string(64, 'c'),
                .authorized_principals_ = {std::string(owner)}},
        .definition_   = centurion::store::workflow_definition{.id_                    = std::string(definition),
                                                               .name_                  = "acme.agent",
                                                               .version_               = 1,
                                                               .source_                = "return true\n",
                                                               .source_sha256_         = std::string(64, 'b'),
                                                               .lua_version_           = "5.5",
                                                               .engine_version_        = "1",
                                                               .capabilities_json_     = "{}",
                                                               .default_policy_json_   = "{}",
                                                               .origin_                = centurion::store::workflow_origin::file,
                                                               .created_by_session_id_ = std::nullopt,
                                                               .created_at_            = fixed_time(),
                                                               .capability_grants_     = {"process.provider.agent"}},
        .installed_at_ = fixed_time()});
    INFO((installed.has_value() ? std::string_view{} : installed.error().message()));
    REQUIRE(installed.has_value());
    cs::run_service service(
        workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles);
    cs::start_bundle_run_request start;
    start.set_request_id(uuid(0x10));
    start.set_bundle_name("acme.agent");
    start.set_bundle_version(1);
    auto started = service.start_bundle_run(start, owner);
    INFO((started.has_value() ? std::string_view{} : started.error().message()));
    REQUIRE(started.has_value());
    run_id_ = started->run().id();

    seed(database_path(), std::format(R"sql(
insert into activities (id, run_id, command_key, activity_type, effect_class, reconciliation_policy_json,
  late_result_policy_json, status, input_json, input_sha256, retry_policy_json, created_at)
values ('{0}', '{1}', 'agent-1', 'provider.agent.fixture@1', 'at_most_once', '{{}}', '{{}}', 'pending', '{{}}', '{2}', '{{}}', 1);
insert into activity_attempts (id, activity_id, ordinal, worker_id, lease_generation, dispatch_state, status, started_at)
values ('{3}', '{0}', 1, 'worker-1', 1, 'dispatched', 'running', 1),
       ('{4}', '{0}', 2, 'worker-1', 2, 'dispatched', 'running', 1);
)sql",
                                      uuid(0x20), run_id_, std::string(64, 'a'), uuid(0x21), uuid(0x22)));

    centurion::store::workspace_repository workspaces(*database);
    for (const auto& [workspace, grant, principal, directory] :
         {std::tuple{owner_workspace_, uuid(0x72), owner, std::string("owner-workspace")},
          std::tuple{stranger_workspace_, uuid(0x73), stranger, std::string("stranger-workspace")}}) {
      REQUIRE(workspaces
                  .register_root(centurion::store::workspace_registration{
                      .id_                    = workspace,
                      .grant_id_              = grant,
                      .workspace_key_         = std::format("registered:{}", directory),
                      .display_name_          = std::nullopt,
                      .canonical_host_path_   = (_root / directory).string(),
                      .canonical_daemon_path_ = (_root / directory).string(),
                      .mount_mode_            = centurion::store::workspace_mount_mode::read_write,
                      .registration_mode_     = centurion::store::workspace_registration_mode::host_native,
                      .owner_principal_       = std::string(principal),
                      .created_at_            = fixed_time()})
                  .has_value());
    }

    host_.settings_          = centurion::config::provider_settings{.vendor_           = "fixture",
                                                                    .command_          = CENTURION_FIXTURE_VENDOR,
                                                                    .credential_       = {},
                                                                    .state_dir_        = (_root / "state").string(),
                                                                    .path_             = {"/usr/bin", "/bin"},
                                                                    .version_range_    = {.at_least_ = "1.4.0", .below_ = "2.0.0"},
                                                                    .default_model_    = std::nullopt,
                                                                    .default_deadline_ = std::nullopt,
                                                                    .usage_trusted_    = std::nullopt};
    host_.database_          = centurion::store::options{.path_ = database_path()};
    host_.attempts_root_     = _root / "attempts";
    host_.transcripts_root_  = _root / "transcripts";
    host_.default_deadline_  = std::chrono::seconds{20};
    host_.termination_grace_ = std::chrono::milliseconds{300};
    const auto policy        = centurion::provider::provider_policy_json(host_.settings_);
    host_.policy_digest_     = centurion::crypto::sha256_hex(policy);
    centurion::store::command_policy_repository policies(*database);
    REQUIRE(policies
                .project(uuid(0x30), centurion::provider::provider_policy_entry("fixture"), policy, host_.policy_digest_,
                         fixed_time())
                .has_value());
  }
  ~fixture() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }
  fixture(const fixture&)                    = delete;
  auto operator=(const fixture&) -> fixture& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _root / "centurion.db";
  }
  [[nodiscard]] auto root() const -> const std::filesystem::path& {
    return _root;
  }

  [[nodiscard]] auto context(std::string input_json, std::string run_id = {}) const -> centurion::activity::activity_context {
    const auto at = fixed_time();
    return centurion::activity::activity_context{
        .claim_ =
            centurion::store::activity_claim{
                .activity_ = centurion::store::activity{.id_              = uuid(0x20),
                                                        .run_id_          = run_id.empty() ? run_id_ : run_id,
                                                        .command_key_     = "agent-1",
                                                        .activity_type_   = "provider.agent.fixture@1",
                                                        .effect_          = centurion::store::activity_effect::at_most_once,
                                                        .idempotency_key_ = std::nullopt,
                                                        .reconciliation_policy_json_ = "{}",
                                                        .late_result_policy_json_    = "{}",
                                                        .status_                     = centurion::store::activity_status::running,
                                                        .input_json_                 = std::move(input_json),
                                                        .input_sha256_               = "0",
                                                        .result_json_                = std::nullopt,
                                                        .error_json_                 = std::nullopt,
                                                        .retry_policy_json_          = "{}",
                                                        .timeout_at_                 = std::nullopt,
                                                        .next_attempt_at_            = std::nullopt,
                                                        .lease_owner_                = "worker-1",
                                                        .lease_expires_at_           = at,
                                                        .heartbeat_at_               = std::nullopt,
                                                        .lease_generation_           = 1,
                                                        .cancellation_generation_    = 1,
                                                        .attempt_count_              = 1,
                                                        .created_at_                 = at,
                                                        .started_at_                 = at,
                                                        .completed_at_               = std::nullopt,
                                                        .contract_id_                = std::nullopt},
                .attempt_ =
                    centurion::store::activity_attempt{.id_               = uuid(0x21),
                                                       .activity_id_      = uuid(0x20),
                                                       .ordinal_          = 1,
                                                       .worker_id_        = "worker-1",
                                                       .lease_generation_ = 1,
                                                       .dispatch_         = centurion::store::dispatch_state::dispatched,
                                                       .status_           = centurion::store::attempt_status::running,
                                                       .error_class_      = std::nullopt,
                                                       .error_message_    = std::nullopt,
                                                       .retry_after_at_   = std::nullopt,
                                                       .started_at_       = at,
                                                       .heartbeat_at_     = std::nullopt,
                                                       .completed_at_     = std::nullopt},
                .reservation_ = std::nullopt},
        .cancellation_ = std::stop_token(),
    };
  }

  [[nodiscard]] auto input(std::string_view behaviour, std::string_view workspace,
                           std::optional<std::uint64_t> token_limit = std::nullopt) const -> std::string {
    const auto limits = token_limit ? std::format(R"json(,"limits":{{"token_limit":{}}})json", *token_limit) : std::string{};
    return std::format(R"json({{"vendor":"fixture","brief":"fixture:{}","workspace":"{}","tool_access":"read-only"{}}})json",
                       behaviour, workspace, limits);
  }

  /** @brief Freeze a token ceiling onto the run's root budget, as a `token_limit` policy would have. */
  void token_ceiling(std::uint64_t ceiling) const {
    seed(database_path(),
         std::format("update run_resource_budgets set token_ceiling = {} where run_id = '{}'", ceiling, run_id_));
  }
};

auto run_attempt(centurion::extension::activity_handler& handler, centurion::async::task_scope& owned,
                 centurion::activity::activity_context context, std::optional<centurion::activity::execution_result>& result)
    -> centurion::async::task<void> {
  result = co_await handler.execute(owned, std::move(context));
}

auto execute(const fixture& test, centurion::activity::activity_context context) -> centurion::activity::execution_result {
  auto                                                 handler = centurion::provider::extension_factory(test.host_)();
  centurion::async::thread_executor                    executor;
  centurion::async::task_scope                         scope(executor);
  centurion::async::task_scope                         owned(executor);
  std::optional<centurion::activity::execution_result> result;
  REQUIRE(scope.spawn(run_attempt(*handler, owned, std::move(context), result)));
  CHECK(scope.join().failures_.empty());
  CHECK(owned.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

} // namespace

TEST_CASE("an owned attempt runs the vendor in its workspace and leaves ledger evidence", "[provider][host][6591]") {
  const fixture test("success");
  const auto    result = execute(test, test.context(test.input("succeed", test.owner_workspace_)));
  INFO((result.error_message_.empty() ? std::string{} : result.error_message_));
  REQUIRE(result.status_ == centurion::activity::execution_status::succeeded);
  REQUIRE(result.result_json_.has_value());
  CHECK(result.result_json_->contains(R"("final_text":"fixture reply")"));
  CHECK(result.result_json_->contains(R"("session_id":"fixture-session-0001")"));
  CHECK(result.result_json_->contains(R"("output_tokens":7)"));

  const auto row = [&](std::string_view column) {
    return sql_text(test.database_path(), std::format("select {} from command_executions", column));
  };
  CHECK(row("kind") == "provider_agent");
  CHECK(row("policy_entry_name") == "provider.agent.fixture");
  CHECK(row("policy_digest") == test.host_.policy_digest_);
  CHECK(row("workspace_id") == test.owner_workspace_);
  CHECK(row("terminal_class") == "completed");
  CHECK(row("network_access") == "outbound");
  CHECK(row("usage_json").contains(R"("input_tokens":12)"));
  CHECK(sql_text(test.database_path(), "select count(*) from workspace_execution_leases") == "0");
}

TEST_CASE("another principal's workspace is refused as if it did not exist", "[provider][host][6591]") {
  // The workspace exists and is active, but belongs to someone else. The
  // refusal must not reveal that: the answer is the one a missing id gets,
  // and nothing is launched or recorded.
  const fixture test("stranger");
  const auto    stranger_workspace = execute(test, test.context(test.input("succeed", test.stranger_workspace_)));
  const auto    missing_workspace  = execute(test, test.context(test.input("succeed", uuid(0x7f))));
  CHECK(stranger_workspace.error_class_ == "provider.unknown_workspace");
  CHECK(missing_workspace.error_class_ == "provider.unknown_workspace");
  CHECK(stranger_workspace.error_message_ == missing_workspace.error_message_);
  CHECK(sql_text(test.database_path(), "select count(*) from command_executions") == "0");
}

TEST_CASE("a run no principal admitted cannot launch a vendor", "[provider][host][6591]") {
  const fixture test("unowned");
  const auto    result = execute(test, test.context(test.input("succeed", test.owner_workspace_), uuid(0x99)));
  CHECK(result.error_class_ == "provider.unowned_run");
  CHECK(sql_text(test.database_path(), "select count(*) from command_executions") == "0");
}

TEST_CASE("a held workspace is refused as workspace_busy, without queueing", "[provider][host][6591]") {
  const fixture test("busy");
  auto          database = centurion::store::database::open({.path_ = test.database_path()});
  REQUIRE(database.has_value());
  centurion::store::command_execution_repository ledger(*database);
  REQUIRE(ledger
              .begin(centurion::store::command_execution_request{.id_           = uuid(0x40),
                                                                 .activity_id_  = uuid(0x20),
                                                                 .attempt_id_   = uuid(0x22),
                                                                 .workspace_id_ = test.owner_workspace_,
                                                                 .kind_         = centurion::store::command_kind::provider_agent,
                                                                 .policy_entry_name_    = "provider.agent.fixture",
                                                                 .policy_digest_        = test.host_.policy_digest_,
                                                                 .executable_path_      = CENTURION_FIXTURE_VENDOR,
                                                                 .argument_digest_      = std::string(64, 'e'),
                                                                 .intent_operation_key_ = "holder",
                                                                 .network_access_ = centurion::store::network_access::outbound,
                                                                 .started_at_     = fixed_time()},
                     fixed_time() + std::chrono::hours{1})
              ->admitted_);
  const auto result = execute(test, test.context(test.input("succeed", test.owner_workspace_)));
  CHECK(result.error_class_ == "provider.workspace_busy");
}

TEST_CASE("a vendor refusal is classified blocked and recorded as failed", "[provider][host][6600]") {
  const fixture test("blocked");
  const auto    result = execute(test, test.context(test.input("blocked-auth", test.owner_workspace_)));
  INFO(result.error_message_);
  CHECK(result.error_class_ == "provider.blocked");
  REQUIRE(result.error_json_.has_value());
  CHECK(result.error_json_->contains("provider.blocked"));
  CHECK(sql_text(test.database_path(), "select terminal_class from command_executions") == "failed");
}

TEST_CASE("an owned workspace that is not active is refused", "[provider][host][6591]") {
  const fixture test("inactive");
  seed(test.database_path(), std::format("update workspaces set status = 'unavailable', revision = revision + 1 where id = '{}'",
                                         test.owner_workspace_));
  const auto result = execute(test, test.context(test.input("succeed", test.owner_workspace_)));
  CHECK(result.error_class_ == "provider.unknown_workspace");
  CHECK(sql_text(test.database_path(), "select count(*) from command_executions") == "0");
}

TEST_CASE("a vendor whose version is outside its range is refused before launch", "[provider][host][6594][6600]") {
  // Test spec: readiness lists the vendor unavailable and admission fails
  // with version_unsupported and no ledger row.
  fixture test("version");
  test.host_.readiness_ = centurion::provider::vendor_readiness{
      .available_ = false, .version_ = "9.0.0", .diagnostic_ = "fixture-vendor 9.0.0 is outside [1.4.0, 2.0.0)"};
  const auto result = execute(test, test.context(test.input("succeed", test.owner_workspace_)));
  CHECK(result.error_class_ == "provider.version_unsupported");
  CHECK(result.error_message_.contains("9.0.0"));
  CHECK(sql_text(test.database_path(), "select count(*) from command_executions") == "0");
}

TEST_CASE("a vendor whose CLI could not report a version is refused as spawn_failed", "[provider][host][6594][6600]") {
  // Test spec: host-native with an absent command is unavailable, not a
  // violation, and admission fails with spawn_failed.
  fixture test("absent");
  test.host_.readiness_ = centurion::provider::vendor_readiness{
      .available_ = false, .version_ = std::nullopt, .diagnostic_ = "/opt/none/claude could not be started"};
  const auto result = execute(test, test.context(test.input("succeed", test.owner_workspace_)));
  CHECK(result.error_class_ == "provider.spawn_failed");
  CHECK(result.error_message_.contains("/opt/none/claude"));
  CHECK(sql_text(test.database_path(), "select count(*) from command_executions") == "0");
}

namespace {

/** @brief Every byte persisted under `root`: the database, its journal, and any file an attempt left. */
auto persisted_bytes(const std::filesystem::path& root) -> std::string {
  std::string bytes;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
    if (entry.is_regular_file()) {
      std::ifstream input(entry.path(), std::ios::binary);
      bytes.append(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }
  }
  return bytes;
}

auto hex_of(std::string_view text) -> std::string {
  std::string out;
  for (const char character : text) {
    out += std::format("{:02x}", static_cast<unsigned>(static_cast<unsigned char>(character)));
  }
  return out;
}

auto base64_of(std::string_view text) -> std::string {
  constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string                out;
  std::uint32_t              buffer = 0;
  int                        bits   = 0;
  for (const char character : text) {
    buffer = (buffer << 8U) | static_cast<unsigned char>(character);
    bits += 8;
    while (bits >= 6) {
      bits -= 6;
      out += alphabet[(buffer >> static_cast<unsigned>(bits)) & 0x3FU];
    }
  }
  return out; // unpadded prefix: enough to find an encoding of the value
}

} // namespace

TEST_CASE("a vendor that echoes its credential leaves no trace of it on any persisted surface",
          "[provider][host][canary][6599]") {
  // Vendor output is not under our control: echo-env writes the child's whole
  // environment into the answer, and codex echoes a masked fragment of a
  // rejected key. Absent BY CONSTRUCTION means the handler scrubs what the
  // vendor says before any of it is persisted.
  constexpr std::string_view canary = "cnry-6599-Q7vX2kLpT9wZ4mNb";
  REQUIRE(::setenv("CENTURION_6599_CANARY", std::string(canary).c_str(), 1) == 0);
  for (const auto* behaviour : {"echo-env", "echo-masked"}) {
    INFO(behaviour);
    fixture test(std::format("canary-{}", behaviour));
    test.host_.settings_.credential_ = centurion::config::provider_credential{
        .source_ = centurion::config::credential_source::environment, .variable_ = "CENTURION_6599_CANARY", .file_ = {}};
    const auto result = execute(test, test.context(test.input(behaviour, test.owner_workspace_)));
    REQUIRE(result.status_ == centurion::activity::execution_status::succeeded);
    // The vendor DID see the credential (the scan is not vacuous) ...
    REQUIRE(result.result_json_.has_value());
    CHECK(result.result_json_->contains("[redacted]"));

    // ... and nothing that left the handler, or reached disk, carries it.
    const auto masked   = std::format("{}***{}", canary.substr(0, 8), canary.substr(canary.size() - 4));
    const auto surfaces = persisted_bytes(test.root()) + *result.result_json_ + result.error_message_;
    CHECK_FALSE(surfaces.contains(canary));
    CHECK_FALSE(surfaces.contains(masked));
    CHECK_FALSE(surfaces.contains(canary.substr(0, 8)));
    CHECK_FALSE(surfaces.contains(hex_of(canary)));
    CHECK_FALSE(surfaces.contains(base64_of(canary)));
    // The staged transcript is one of those surfaces, and the scrub reached
    // it while streaming (decision 1152): it exists and carries the marker.
    const auto transcript = test.root() / "transcripts" / std::format("{}.jsonl", uuid(0x21));
    REQUIRE(std::filesystem::exists(transcript));
    std::ifstream     file(transcript, std::ios::binary);
    const std::string staged((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    CHECK(staged.contains("[redacted]"));
  }
  ::unsetenv("CENTURION_6599_CANARY");
}

namespace {

auto token_row(const fixture& test, std::string_view columns) -> std::string {
  return sql_text(test.database_path(), std::format("select {} from activity_attempt_token_reservations", columns));
}

auto run_tokens_used(const fixture& test) -> std::string {
  return sql_text(test.database_path(),
                  std::format("select tokens_used from run_resource_budgets where run_id = '{}'", test.run_id_));
}

} // namespace

TEST_CASE("a trusted vendor's reported usage settles the run's token budget", "[provider][host][tokens][6601]") {
  // D12: the fixture reports 12 input and 7 output tokens on its terminal
  // object; that total, not the reservation, is what the run is charged.
  fixture test("tokens-reported");
  test.host_.usage_trusted_ = true;
  test.token_ceiling(100);
  const auto result = execute(test, test.context(test.input("succeed", test.owner_workspace_, 50U)));
  INFO(result.error_message_);
  REQUIRE(result.status_ == centurion::activity::execution_status::succeeded);
  CHECK(token_row(test, "tokens_reserved || '|' || status || '|' || tokens_used || '|' || basis || '|' || overran") ==
        "50|settled|19|reported|0");
  CHECK(token_row(test, "settlement_evidence_json").contains(R"("class":"succeeded")"));
  CHECK(run_tokens_used(test) == "19");
}

TEST_CASE("a trusted vendor that reports no usage is charged its reservation once its group is gone",
          "[provider][host][tokens][6601]") {
  // No limit requested: the reservation is the ceiling's concurrency share,
  // 100 / 4. exit-zero-no-result ends unproven with no usage, after the
  // group was reaped, so nothing more can be spent: the reserved maximum.
  fixture test("tokens-maximum");
  test.host_.usage_trusted_ = true;
  test.token_ceiling(100);
  const auto result = execute(test, test.context(test.input("exit-zero-no-result", test.owner_workspace_)));
  CHECK(result.error_class_ == "provider.unproven");
  CHECK(token_row(test, "tokens_reserved || '|' || status || '|' || tokens_used || '|' || basis") ==
        "25|settled|25|reserved_maximum");
  CHECK(run_tokens_used(test) == "25");
}

TEST_CASE("an untrusted vendor is refused wherever a token ceiling or limit is in play", "[provider][host][tokens][6601]") {
  // Nothing it reports could be settled, so letting it spend would make the
  // ceiling unenforceable: refused before anything spawns or is recorded.
  SECTION("under a run ceiling") {
    fixture test("untrusted-ceiling");
    test.token_ceiling(100);
    const auto result = execute(test, test.context(test.input("succeed", test.owner_workspace_)));
    CHECK(result.error_class_ == "provider.usage_untrusted");
    CHECK(sql_text(test.database_path(), "select count(*) from command_executions") == "0");
    CHECK(sql_text(test.database_path(), "select count(*) from activity_attempt_token_reservations") == "0");
  }
  SECTION("with a limit request and no ceiling") {
    fixture    test("untrusted-limit");
    const auto result = execute(test, test.context(test.input("succeed", test.owner_workspace_, 50U)));
    CHECK(result.error_class_ == "provider.usage_untrusted");
    CHECK(sql_text(test.database_path(), "select count(*) from command_executions") == "0");
  }
  SECTION("but runs, observed only, when neither is") {
    fixture    test("untrusted-free");
    const auto result = execute(test, test.context(test.input("succeed", test.owner_workspace_)));
    REQUIRE(result.status_ == centurion::activity::execution_status::succeeded);
    CHECK(result.result_json_.value_or("").contains(R"("output_tokens":7)"));
    CHECK(sql_text(test.database_path(), "select count(*) from activity_attempt_token_reservations") == "0");
  }
}

TEST_CASE("a reservation the ceiling cannot hold is refused before anything spawns", "[provider][host][tokens][6601]") {
  fixture test("tokens-exhausted");
  test.host_.usage_trusted_ = true;
  test.token_ceiling(10);
  const auto result = execute(test, test.context(test.input("succeed", test.owner_workspace_, 50U)));
  CHECK(result.error_class_ == "provider.budget_exhausted");
  CHECK(sql_text(test.database_path(), "select count(*) from command_executions") == "0");
  CHECK(sql_text(test.database_path(), "select count(*) from activity_attempt_token_reservations") == "0");
  CHECK(run_tokens_used(test) == "0");
}

TEST_CASE("a launch that never spawned settles its reservation at zero", "[provider][host][tokens][6601]") {
  // The workspace is held, so nothing ran: the reservation is released by
  // settling what was provably spent, rather than held forever.
  fixture test("tokens-busy");
  test.host_.usage_trusted_ = true;
  test.token_ceiling(100);
  auto database = centurion::store::database::open({.path_ = test.database_path()});
  REQUIRE(database.has_value());
  centurion::store::command_execution_repository ledger(*database);
  REQUIRE(ledger
              .begin(centurion::store::command_execution_request{.id_           = uuid(0x41),
                                                                 .activity_id_  = uuid(0x20),
                                                                 .attempt_id_   = uuid(0x22),
                                                                 .workspace_id_ = test.owner_workspace_,
                                                                 .kind_         = centurion::store::command_kind::provider_agent,
                                                                 .policy_entry_name_    = "provider.agent.fixture",
                                                                 .policy_digest_        = test.host_.policy_digest_,
                                                                 .executable_path_      = CENTURION_FIXTURE_VENDOR,
                                                                 .argument_digest_      = std::string(64, 'e'),
                                                                 .intent_operation_key_ = "holder",
                                                                 .network_access_ = centurion::store::network_access::outbound,
                                                                 .started_at_     = fixed_time()},
                     fixed_time() + std::chrono::hours{1})
              ->admitted_);
  const auto result = execute(test, test.context(test.input("succeed", test.owner_workspace_, 30U)));
  CHECK(result.error_class_ == "provider.workspace_busy");
  CHECK(token_row(test, "status || '|' || tokens_used || '|' || basis") == "settled|0|reported");
  CHECK(token_row(test, "settlement_evidence_json").contains(R"("spawned":false)"));
  CHECK(run_tokens_used(test) == "0");
}

TEST_CASE("the result names the staged transcript, whose digest is the file on disk", "[provider][host][transcript][6591]") {
  fixture    test("transcript");
  const auto result = execute(test, test.context(test.input("succeed", test.owner_workspace_)));
  REQUIRE(result.status_ == centurion::activity::execution_status::succeeded);
  const auto transcript = test.root() / "transcripts" / std::format("{}.jsonl", uuid(0x21));
  REQUIRE(std::filesystem::exists(transcript));
  std::ifstream     file(transcript, std::ios::binary);
  const std::string staged((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  CHECK(staged.contains("fixture reply"));
  REQUIRE(result.result_json_.has_value());
  CHECK(result.result_json_->contains(std::format(R"("digest":"{}")", centurion::crypto::sha256_hex(staged))));
  CHECK(result.result_json_->contains(std::format(R"("object_key":"{}.jsonl")", uuid(0x21))));
  CHECK(result.result_json_->contains(std::format(R"("bytes":{})", staged.size())));
  // Staged, not published: the ledger's artifact reference stays empty until
  // publication creates an artifact row for it.
  CHECK(sql_text(test.database_path(), "select transcript_artifact_id from command_executions") == "<null>");
}

TEST_CASE("an unconfirmed kill keeps the workspace, the attempt directory and the token reservation", "[provider][host][6940]") {
  // ADR-0072: a survivor of the process group may still be writing, so the
  // lease stays held, the attempt's scratch stays for recovery (scenario
  // 2803), and the tokens stay charged for the survivor check.
  fixture test("unconfirmed");
  test.host_.usage_trusted_ = true;
  test.token_ceiling(100);
  test.host_.run_ =
      [](const centurion::exec::command_request&,
         const centurion::exec::launch_observer&) -> std::expected<centurion::exec::command_outcome, centurion::exec::error> {
    centurion::exec::command_outcome outcome;
    outcome.disposition_        = centurion::exec::disposition::timed_out;
    outcome.termination_signal_ = 9;
    outcome.termination_        = centurion::exec::termination_confirmation::unconfirmed;
    return outcome;
  };
  const auto result = execute(test, test.context(test.input("hang", test.owner_workspace_, 40U)));
  CHECK(result.error_class_ == "provider.termination_unconfirmed");
  CHECK(sql_text(test.database_path(), "select terminal_class || '|' || termination_unconfirmed from command_executions") ==
        "timed_out|1");
  CHECK(sql_text(test.database_path(), "select count(*) from workspace_execution_leases") == "1");
  CHECK(std::filesystem::exists(test.root() / "attempts" / uuid(0x21)));
  CHECK(token_row(test, "status") == "reserved");
}

namespace {

/** @brief command.exec@2 over the fixture's run: one `workspace_cwd` entry printing where it ran. */
auto command_v2(const fixture& test, std::string_view input, std::string run_id = {}) -> centurion::activity::execution_result {
  auto policy = centurion::exec::parse_command_policy(
      R"json({"entries":[{"name":"where","binary":"/bin/pwd","verb":["-P"],"effect":"idempotent","workspace_cwd":true}]})json");
  REQUIRE(policy.has_value());
  {
    auto database = centurion::store::database::open({.path_ = test.database_path()});
    REQUIRE(database.has_value());
    centurion::store::command_policy_repository policies(*database);
    auto                                        current = policies.current("command.exec");
    REQUIRE(current.has_value());
    if (!*current) {
      REQUIRE(policies.project(uuid(0x31), "command.exec", policy->canonical_json_, policy->digest_, fixed_time()).has_value());
    }
  }
  auto handler = centurion::command_exec::extension_factory(
      centurion::command_exec::descriptor_kind::read,
      centurion::command_exec::handler_settings{.policy_           = *policy,
                                                .daemon_directory_ = test.root(),
                                                .deadline_         = std::chrono::seconds{20},
                                                .output_limit_     = 1U << 16U,
                                                .ledger_           = centurion::store::options{.path_ = test.database_path()},
                                                .policy_digest_    = policy->digest_},
      2)();
  auto context                            = test.context(std::string(input), std::move(run_id));
  context.claim_.activity_.activity_type_ = "command.exec.read@2";
  centurion::async::thread_executor                    executor;
  centurion::async::task_scope                         scope(executor);
  centurion::async::task_scope                         owned(executor);
  std::optional<centurion::activity::execution_result> result;
  REQUIRE(scope.spawn(run_attempt(*handler, owned, std::move(context), result)));
  CHECK(scope.join().failures_.empty());
  CHECK(owned.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

auto where_input(std::string_view workspace) -> std::string {
  return std::format(R"json({{"entry":"where","workspace":"{}"}})json", workspace);
}

} // namespace

TEST_CASE("command.exec@2 runs in its owner's workspace and leases it for the launch", "[command_exec][host][6937]") {
  fixture    test("command-owned");
  const auto result = command_v2(test, where_input(test.owner_workspace_));
  INFO(result.error_message_);
  REQUIRE(result.status_ == centurion::activity::execution_status::succeeded);
  // It ran in the workspace the id names.
  const auto expected = std::filesystem::canonical(test.root() / "owner-workspace").string();
  CHECK(result.result_json_.value_or("").contains(std::format(R"("standard_output":"{}\n")", expected)));
  // The ledger names the workspace, and the lease was given back.
  CHECK(sql_text(test.database_path(), "select workspace_id || '|' || kind || '|' || terminal_class from command_executions") ==
        std::format("{}|command|completed", test.owner_workspace_));
  CHECK(sql_text(test.database_path(), "select count(*) from workspace_execution_leases") == "0");
}

TEST_CASE("command.exec@2 refuses another principal's workspace, an unowned run, and a held workspace",
          "[command_exec][host][6937]") {
  SECTION("another principal's workspace reads as missing") {
    fixture    test("command-stranger");
    const auto theirs  = command_v2(test, where_input(test.stranger_workspace_));
    const auto missing = command_v2(test, where_input(uuid(0x7f)));
    CHECK(theirs.error_class_ == "command_exec.unknown_workspace");
    CHECK(missing.error_class_ == "command_exec.unknown_workspace");
    CHECK(theirs.error_message_ == missing.error_message_);
    CHECK(sql_text(test.database_path(), "select count(*) from command_executions") == "0");
  }
  SECTION("a run no principal admitted") {
    fixture    test("command-unowned");
    const auto result = command_v2(test, where_input(test.owner_workspace_), uuid(0x99));
    CHECK(result.error_class_ == "command_exec.unowned_run");
    CHECK(sql_text(test.database_path(), "select count(*) from command_executions") == "0");
  }
  SECTION("a held workspace is refused without queueing") {
    fixture test("command-busy");
    auto    database = centurion::store::database::open({.path_ = test.database_path()});
    REQUIRE(database.has_value());
    centurion::store::command_policy_repository policies(*database);
    auto                                        policy = centurion::exec::parse_command_policy(
        R"json({"entries":[{"name":"where","binary":"/bin/pwd","verb":["-P"],"effect":"idempotent","workspace_cwd":true}]})json");
    REQUIRE(policy.has_value());
    REQUIRE(policies.project(uuid(0x31), "command.exec", policy->canonical_json_, policy->digest_, fixed_time()).has_value());
    centurion::store::command_execution_repository ledger(*database);
    REQUIRE(ledger
                .begin(centurion::store::command_execution_request{.id_                = uuid(0x42),
                                                                   .activity_id_       = uuid(0x20),
                                                                   .attempt_id_        = uuid(0x22),
                                                                   .workspace_id_      = test.owner_workspace_,
                                                                   .kind_              = centurion::store::command_kind::command,
                                                                   .policy_entry_name_ = "command.exec",
                                                                   .policy_digest_     = policy->digest_,
                                                                   .executable_path_   = "/bin/pwd",
                                                                   .argument_digest_   = std::string(64, 'e'),
                                                                   .intent_operation_key_ = "holder",
                                                                   .network_access_ = centurion::store::network_access::none,
                                                                   .started_at_     = fixed_time()},
                       fixed_time() + std::chrono::hours{1})
                ->admitted_);
    const auto result = command_v2(test, where_input(test.owner_workspace_));
    CHECK(result.error_class_ == "command_exec.workspace_busy");
  }
}

namespace {

/** @brief filesystem.workspace.read over the fixture's run, with a small ceiling to reach. */
auto read_file(const fixture& test, std::string_view input, std::string run_id = {}) -> centurion::activity::execution_result {
  centurion::store::workspace_read_tool_limits limits;
  limits.maximum_read_bytes_ = 16;
  auto handler               = centurion::workspace_activity::extension_factory(centurion::workspace_activity::handler_settings{
      .database_ = centurion::store::options{.path_ = test.database_path()}, .limits_ = limits})();
  auto context               = test.context(std::string(input), std::move(run_id));
  centurion::async::thread_executor                    executor;
  centurion::async::task_scope                         scope(executor);
  centurion::async::task_scope                         owned(executor);
  std::optional<centurion::activity::execution_result> result;
  REQUIRE(scope.spawn(run_attempt(*handler, owned, std::move(context), result)));
  CHECK(scope.join().failures_.empty());
  CHECK(owned.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

auto read_input(std::string_view workspace, std::string_view path) -> std::string {
  return std::format(R"json({{"workspace":"{}","path":"{}"}})json", workspace, path);
}

} // namespace

TEST_CASE("filesystem.workspace.read reads a file of its owner's workspace, by identity", "[workspace_read][host][6602]") {
  fixture test("read-owned");
  std::ofstream(test.root() / "owner-workspace" / "notes.txt") << "hello workspace";
  const auto result = read_file(test, read_input(test.owner_workspace_, "notes.txt"));
  INFO(result.error_message_);
  REQUIRE(result.status_ == centurion::activity::execution_status::succeeded);
  const auto json = result.result_json_.value_or("");
  CHECK(json.contains(R"("content":"hello workspace")"));
  CHECK(json.contains(R"("content_encoding":"utf8")"));
  CHECK(json.contains(std::format(R"("sha256":"{}")", centurion::crypto::sha256_hex("hello workspace"))));
  CHECK(json.contains(R"("truncated":false)"));

  // The byte ceiling: 16 bytes are returned and the read says it stopped.
  std::ofstream(test.root() / "owner-workspace" / "long.txt") << std::string(40, 'x');
  const auto capped = read_file(test, read_input(test.owner_workspace_, "long.txt"));
  REQUIRE(capped.status_ == centurion::activity::execution_status::succeeded);
  CHECK(capped.result_json_.value_or("").contains(R"("actual_length":16)"));
  CHECK(capped.result_json_.value_or("").contains(R"("truncated":true)"));

  // Not UTF-8: returned losslessly as base64, and marked so.
  std::ofstream(test.root() / "owner-workspace" / "blob.bin", std::ios::binary) << std::string("\xff\xfe\x00\x01", 4);
  const auto binary = read_file(test, read_input(test.owner_workspace_, "blob.bin"));
  REQUIRE(binary.status_ == centurion::activity::execution_status::succeeded);
  CHECK(binary.result_json_.value_or("").contains(R"("content_encoding":"base64")"));
}

TEST_CASE("filesystem.workspace.read refuses escapes, strangers and unowned runs", "[workspace_read][host][6602]") {
  fixture test("read-refusals");
  std::ofstream(test.root() / "stranger-workspace" / "secret.txt") << "theirs";
  std::ofstream(test.root() / "outside.txt") << "outside";
  std::filesystem::create_symlink(test.root() / "outside.txt", test.root() / "owner-workspace" / "escape.txt");

  SECTION("another principal's workspace reads as missing") {
    const auto theirs  = read_file(test, read_input(test.stranger_workspace_, "secret.txt"));
    const auto missing = read_file(test, read_input(uuid(0x7f), "secret.txt"));
    CHECK(theirs.error_class_ == "workspace_read.unknown_workspace");
    CHECK(theirs.error_message_ == missing.error_message_);
  }
  SECTION("a run no principal admitted") {
    CHECK(read_file(test, read_input(test.owner_workspace_, "escape.txt"), uuid(0x99)).error_class_ ==
          "workspace_read.unowned_run");
  }
  SECTION("paths that leave the workspace") {
    CHECK(read_file(test, read_input(test.owner_workspace_, (test.root() / "outside.txt").string())).error_class_ ==
          "workspace_read.invalid_path");
    CHECK(read_file(test, read_input(test.owner_workspace_, "../outside.txt")).error_class_ == "workspace_read.invalid_path");
    CHECK(read_file(test, read_input(test.owner_workspace_, "escape.txt")).error_class_ == "workspace_read.symlink_rejected");
  }
  SECTION("a closed input") {
    CHECK(read_file(test, R"json({"workspace":"x","path":"a","follow":true})json").error_class_ ==
          "workspace_read.invalid_input");
  }
}

namespace {

auto registry_run(const fixture& test, centurion::extension::activity_factory factory, std::string_view input,
                  std::string run_id = {}, std::string activity_id = {}) -> centurion::activity::execution_result {
  auto handler = factory();
  auto context = test.context(std::string(input), std::move(run_id));
  // Each activity is its own request: its id is the registration's request id.
  if (!activity_id.empty()) {
    context.claim_.activity_.id_ = std::move(activity_id);
  }
  centurion::async::thread_executor                    executor;
  centurion::async::task_scope                         scope(executor);
  centurion::async::task_scope                         owned(executor);
  std::optional<centurion::activity::execution_result> result;
  REQUIRE(scope.spawn(run_attempt(*handler, owned, std::move(context), result)));
  CHECK(scope.join().failures_.empty());
  CHECK(owned.join().failures_.empty());
  REQUIRE(result.has_value());
  return std::move(*result);
}

auto registry_settings(const fixture& test) -> centurion::workspace_activity::registry_settings {
  return centurion::workspace_activity::registry_settings{.database_ = centurion::store::options{.path_ = test.database_path()}};
}

auto workspace_of(const centurion::activity::execution_result& result) -> std::string {
  const auto json = result.result_json_.value_or("");
  const auto at   = json.find(R"("workspace":")");
  REQUIRE(at != std::string::npos);
  return json.substr(at + 13, 36);
}

} // namespace

TEST_CASE("a workflow registers a directory for its owner, replays a retry, and unregisters it",
          "[workspace_registry][host][6704]") {
  fixture    test("registry");
  const auto lane = test.root() / "lane-worktree";
  std::filesystem::create_directories(lane);
  std::ofstream(lane / "README") << "lane";
  const auto input = std::format(R"json({{"root":"{}","display_name":"lane 7"}})json", lane.string());

  const auto registered =
      registry_run(test, centurion::workspace_activity::register_factory(registry_settings(test)), input, {}, uuid(0x50));
  INFO(registered.error_message_);
  REQUIRE(registered.status_ == centurion::activity::execution_status::succeeded);
  CHECK(registered.result_json_.value_or("").contains(R"("replayed":false)"));
  const auto workspace_id = workspace_of(registered);
  // Owned by the run's admitting principal, and active.
  CHECK(sql_text(test.database_path(),
                 std::format("select g.principal || '|' || w.status from workspace_grants g join workspaces w on w.id = "
                             "g.workspace_id where w.id = '{}'",
                             workspace_id)) == std::format("{}|active", owner));

  // The same activity retried replays its registration: same workspace, no second root.
  const auto retried =
      registry_run(test, centurion::workspace_activity::register_factory(registry_settings(test)), input, {}, uuid(0x50));
  REQUIRE(retried.status_ == centurion::activity::execution_status::succeeded);
  CHECK(workspace_of(retried) == workspace_id);
  CHECK(retried.result_json_.value_or("").contains(R"("replayed":true)"));

  // A different activity is a different request: its root becomes its own workspace.
  const auto other_lane = test.root() / "other-lane";
  std::filesystem::create_directories(other_lane);
  const auto other = registry_run(test, centurion::workspace_activity::register_factory(registry_settings(test)),
                                  std::format(R"json({{"root":"{}"}})json", other_lane.string()), {}, uuid(0x52));
  INFO(other.error_message_);
  REQUIRE(other.status_ == centurion::activity::execution_status::succeeded);
  CHECK(workspace_of(other) != workspace_id);

  // What it registered, the read activity can read, by identity.
  const auto read = read_file(test, read_input(workspace_id, "README"));
  REQUIRE(read.status_ == centurion::activity::execution_status::succeeded);
  CHECK(read.result_json_.value_or("").contains(R"("content":"lane")"));

  // Unregistered, it is no longer readable.
  const auto released = registry_run(test, centurion::workspace_activity::unregister_factory(registry_settings(test)),
                                     std::format(R"json({{"workspace":"{}"}})json", workspace_id), {}, uuid(0x51));
  INFO(released.error_message_);
  REQUIRE(released.status_ == centurion::activity::execution_status::succeeded);
  CHECK(read_file(test, read_input(workspace_id, "README")).error_class_ == "workspace_read.unknown_workspace");
}

TEST_CASE("workspace registration refuses what the owner could not do", "[workspace_registry][host][6704]") {
  fixture test("registry-refusals");
  SECTION("another principal's workspace cannot be unregistered") {
    const auto result = registry_run(test, centurion::workspace_activity::unregister_factory(registry_settings(test)),
                                     std::format(R"json({{"workspace":"{}"}})json", test.stranger_workspace_));
    CHECK(result.error_class_ == "workspace.unregister.unknown_workspace");
    CHECK(sql_text(test.database_path(),
                   std::format("select status from workspaces where id = '{}'", test.stranger_workspace_)) == "active");
  }
  SECTION("a run no principal admitted") {
    const auto result = registry_run(test, centurion::workspace_activity::register_factory(registry_settings(test)),
                                     std::format(R"json({{"root":"{}"}})json", test.root().string()), uuid(0x99));
    CHECK(result.error_class_ == "workspace.register.unowned_run");
  }
  SECTION("a root that does not exist") {
    const auto result = registry_run(test, centurion::workspace_activity::register_factory(registry_settings(test)),
                                     std::format(R"json({{"root":"{}"}})json", (test.root() / "absent").string()));
    CHECK(result.error_class_ == "workspace.register.invalid_root");
  }
  SECTION("a closed input") {
    const auto result = registry_run(test, centurion::workspace_activity::register_factory(registry_settings(test)),
                                     R"json({"root":"/tmp","follow":true})json");
    CHECK(result.error_class_ == "workspace.register.invalid_input");
  }
}
