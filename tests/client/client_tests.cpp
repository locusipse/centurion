/**
 * @file
 * @brief Verifies the protocol client (`centurion.client`, task 6471) against a real owner-only Unix gRPC listener.
 *
 * The suite drives `centurion::client` -- never generated Protobuf/gRPC types directly, and never `centurion::store`,
 * `centurion::workflow`, `centurion::activity`, `centurion::model`, or `centurion::extension` -- against a real
 * `centurion::daemon::unix_listener` bound to a temporary socket, proving the client-observable half of scenarios
 * 2662-2665 and the client-only half of 2672 end to end, plus the negative controls the task calls for.
 *
 * `cmake/architecture.cmake`'s `CLIENT_LIBRARY_DIRECTORY` rule is the structural proof that `centurion::client` links
 * no execution component; `tests/architecture/` exercises that rule directly. This suite additionally seeds a run
 * through the server side (`centurion::store`) precisely because *this test target* needs it to set up fixtures --
 * that dependency belongs to the harness, never to `centurion::client` itself.
 */
#include "console_engine.hpp"
#include "local_reference.hpp"
#include "rpc_dispatch.hpp"
#include "rpc_semantics.hpp"
#include "run_service.hpp"
#include "unix_listener.hpp"

#include <catch2/catch_test_macros.hpp>
#include <google/protobuf/util/json_util.h>

import centurion.async;
import centurion.client;
import centurion.identity;
import centurion.notify;
import centurion.store;

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <optional>
#include <sqlite3.h>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

namespace cc      = centurion::client;
namespace cs      = centurion::service;
namespace cstore  = centurion::store;
namespace casync  = centurion::async;
namespace cdaemon = centurion::daemon;

constexpr std::string_view mapped_principal = "acme.host";
constexpr std::string_view other_principal  = "acme.intruder";

auto next_counter() -> unsigned {
  static std::atomic<unsigned> counter{0};
  return counter.fetch_add(1, std::memory_order_relaxed);
}

auto fixed_time() -> cstore::timestamp {
  return cstore::timestamp(std::chrono::milliseconds(1'800'000'000'000));
}

// Short owner-only runtime directory, mirroring tests/grpc_unix's rationale:
// macOS $TMPDIR paths overflow AF_UNIX's ~104-byte sun_path once the socket
// name is appended.
struct temp_runtime {
  std::filesystem::path dir;

  temp_runtime() : dir(std::filesystem::path("/tmp") / std::format("cc-{}-{}", ::getpid(), next_counter())) {
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    std::filesystem::permissions(dir, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
  }

  ~temp_runtime() {
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
  }

  temp_runtime(const temp_runtime&)                    = delete;
  auto operator=(const temp_runtime&) -> temp_runtime& = delete;

  [[nodiscard]] auto socket(std::string_view name) const -> std::filesystem::path {
    return dir / std::format("{}.sock", name);
  }
};

auto migrate(cstore::database& connection) -> void {
  auto migrations = cstore::migrator::load(CENTURION_MIGRATIONS);
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
}

auto open_database(const std::filesystem::path& path) -> cstore::database {
  auto connection = cstore::database::open(cstore::options{.path_ = path});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

auto request_uuid(std::uint64_t value) -> std::string {
  return std::format("019c1000-0000-7000-8000-{:012x}", value);
}

auto workflow_definition_for(std::string id, std::string name, std::string source) -> cstore::workflow_definition {
  return cstore::workflow_definition{
      .id_                    = std::move(id),
      .name_                  = std::move(name),
      .version_               = 1,
      .source_                = std::move(source),
      .source_sha256_         = std::string(64, 'b'),
      .lua_version_           = "5.5",
      .engine_version_        = "1",
      .capabilities_json_     = "{}",
      .default_policy_json_   = "{}",
      .origin_                = cstore::workflow_origin::file,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = fixed_time(),
  };
}

/** Scenario 2663's permissive contract: a bundle allowing an empty object. */
constexpr std::string_view open_contract = R"json({"schema_version":1,"required":{},"additional_properties":true})json";

auto install_open_bundle(cstore::bundle_repository& bundles,
                         std::vector<std::string>   principals = {std::string(mapped_principal)}) -> cstore::workflow_bundle {
  auto installed = bundles.install(cstore::install_workflow_bundle_request{
      .id_           = request_uuid(0x01),
      .identity_     = cstore::workflow_bundle_identity{.name_                  = "acme.client-fixture",
                                                        .version_               = 1,
                                                        .input_contract_json_   = std::string(open_contract),
                                                        .input_contract_sha256_ = std::string(64, 'c'),
                                                        .authorized_principals_ = std::move(principals)},
      .definition_   = workflow_definition_for(request_uuid(0x02), "acme.client-fixture", "return true\n"),
      .installed_at_ = fixed_time(),
  });
  INFO((installed.has_value() ? std::string_view{} : installed.error().message()));
  REQUIRE(installed.has_value());
  return installed->bundle_;
}

// The harness this suite drives: one migrated database and one running Unix
// listener, mapped to `principal`. Declaration order fixes safe teardown --
// the listener shuts down (joining every gRPC-owned thread) before its
// executors are destroyed.
struct client_harness {
  temp_runtime                            runtime;
  std::filesystem::path                   database_path;
  casync::io_executor                     io;
  casync::blocking_executor               blocking;
  casync::thread_executor                 writer;
  std::optional<cs::console_engine>       consoles_engine;
  std::unique_ptr<cdaemon::unix_listener> listener;
  cc::endpoint                            endpoint;

  // `existing_database` lets a second listener attach to a database another
  // harness already created and populated, exactly as a second transport
  // (here, a second Unix listener under a distinct principal) can read the
  // same durable state a first one wrote -- readers coexist under WAL.
  explicit client_harness(std::string_view principal, std::string_view socket_name = "centuriond-v1",
                          std::optional<std::filesystem::path> existing_database = std::nullopt)
      : database_path(existing_database.value_or(runtime.dir / "state.db")) {
    if (!existing_database) {
      auto database = open_database(database_path);
      migrate(database);
    }
    consoles_engine.emplace(database_path);
    auto created = cdaemon::unix_listener::create({
        .socket_            = runtime.socket(socket_name),
        .principal_         = std::string(principal),
        .scopes_            = {"centurion.local.v1"},
        .database_path_     = database_path,
        .io_executor_       = &io,
        .blocking_executor_ = &blocking,
        .writer_executor_   = &writer,
        .console_engine_    = &*consoles_engine,
    });
    INFO((created.has_value() ? std::string{} : created.error()));
    REQUIRE(created.has_value());
    listener = std::move(*created);
    endpoint =
        cc::endpoint{.target_ = std::format("unix:{}", listener->socket_path().string()), .deadline_ = std::chrono::seconds{5}};
  }

  client_harness(const client_harness&)                    = delete;
  auto operator=(const client_harness&) -> client_harness& = delete;
};

// A durable-database handle a fixture keeps open across an install; matches
// the shape `bundle_admission_tests.cpp` uses (repository holds its own
// connection object, not a borrowed one).
struct database_owner {
  cstore::database            connection;
  cstore::bundle_repository   bundles;
  cstore::workflow_repository workflows;

  explicit database_owner(const std::filesystem::path& path)
      : connection(open_database(path)), bundles(connection), workflows(connection) {
  }
};

// A follow against a run with no live producer would otherwise block for the
// endpoint's full deadline: this stops it shortly after connecting, giving
// already-committed events time to be delivered first. The returned
// `jthread` must outlive the `watch_run` call it feeds.
auto stop_shortly(std::chrono::milliseconds delay = std::chrono::milliseconds{150}) -> std::pair<std::jthread, std::stop_token> {
  auto source = std::make_shared<std::stop_source>();
  auto token  = source->get_token();
  return {std::jthread([source, delay] {
            std::this_thread::sleep_for(delay);
            source->request_stop();
          }),
          token};
}

auto link_console_session(const std::filesystem::path& path, std::string_view owner_principal, std::string_view console_id,
                          std::string_view run_id) -> void {
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  const auto sql     = std::format(R"sql(
insert into console_sessions (id, owner_principal, status, created_at, updated_at)
values ('{0}', '{1}', 'open', 1, 1);
insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at)
values ('019c1000-0000-7000-8000-0000000000c1', '{0}', 1, 'command_request', '{{}}', 1);
insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
values ('{0}', '{2}', '019c1000-0000-7000-8000-0000000000c1', 'workflow_command', 1);
)sql",
                                   console_id, owner_principal, run_id);
  char*      failure = nullptr;
  INFO(sql);
  REQUIRE(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, &failure) == SQLITE_OK);
  sqlite3_free(failure);
  sqlite3_close(raw);
}

} // namespace

TEST_CASE("SCN-2662 an authenticated caller starts a host-installed bundle, follows it, and gets its result without a "
          "console session",
          "[client][bundle][happy][SCN-2662]") {
  client_harness harness(mapped_principal);
  {
    database_owner setup(harness.database_path);
    install_open_bundle(setup.bundles);
  }

  auto started = cc::start_bundle_run(
      harness.endpoint, {.bundle_name_ = "acme.client-fixture", .bundle_version_ = 1U, .input_json_ = R"({"target":"reindex"})"});
  INFO((started.has_value() ? std::string{} : started.error().message_));
  REQUIRE(started.has_value());
  CHECK(started->bundle_.name_ == "acme.client-fixture");
  CHECK(started->bundle_.version_ == 1U);
  CHECK_FALSE(started->run_.run_id_.empty());

  // Get without a console session: a bundle-admitted run is owned by its
  // admitting principal, and this is that principal.
  auto fetched = cc::get_run(harness.endpoint, started->run_.run_id_);
  REQUIRE(fetched.has_value());
  CHECK(fetched->run_id_ == started->run_.run_id_);
  CHECK(fetched->input_json_.find("reindex") != std::string::npos);

  // Follow: replay the committed history from the start, stopping shortly
  // after connecting so a run at rest (no live producer) does not block the
  // suite for the endpoint's full deadline.
  std::vector<std::string> event_types;
  auto [stopper, token] = stop_shortly();
  auto watched          = cc::watch_run(
      harness.endpoint, started->run_.run_id_, 0U,
      [&](const cc::run_event& event) -> std::expected<void, cc::error> {
        event_types.push_back(event.event_type_);
        return {};
      },
      token);
  REQUIRE(watched.has_value());
  REQUIRE_FALSE(event_types.empty());
  CHECK(event_types.front() == "workflow.started");
}

TEST_CASE("SCN-2663 empty input is accepted and a fresh follow never invents completion", "[client][bundle][empty][SCN-2663]") {
  client_harness harness(mapped_principal);
  {
    database_owner setup(harness.database_path);
    install_open_bundle(setup.bundles);
  }

  auto started =
      cc::start_bundle_run(harness.endpoint, {.bundle_name_ = "acme.client-fixture", .bundle_version_ = 1U, .input_json_ = "{}"});
  INFO((started.has_value() ? std::string{} : started.error().message_));
  REQUIRE(started.has_value());
  CHECK(started->run_.input_json_ == "{}");

  // Inspect a cursor already at the durable head with an immediately stopped
  // follow: no event may be delivered, and the call must not hang or fabricate
  // a completion event that was never committed.
  std::stop_source stop;
  stop.request_stop();
  bool sink_called = false;
  auto watched     = cc::watch_run(
      harness.endpoint, started->run_.run_id_, started->run_.last_event_sequence_,
      [&](const cc::run_event&) -> std::expected<void, cc::error> {
        sink_called = true;
        return {};
      },
      stop.get_token());
  REQUIRE(watched.has_value());
  CHECK_FALSE(sink_called);
}

TEST_CASE("SCN-2685 literal values with spaces, quotes, newlines, backslashes, Unicode, and shell metacharacters retain "
          "their exact content through the client and a durable bundle admission",
          "[client][bundle][literal-data][SCN-2685]") {
  client_harness harness(mapped_principal);
  {
    database_owner setup(harness.database_path);
    install_open_bundle(setup.bundles);
  }

  // Hand-built JSON, the way a real caller supplies `--input`: every value
  // below is escaped only as JSON syntax requires, never altered in content.
  const std::string input_json = R"({)"
                                 R"("path":"/var/lib/a dir with spaces/file.txt",)"
                                 R"("quoted":"she said \"hello\" and 'goodbye'",)"
                                 R"("multiline":"line one\nline two\ttabbed",)"
                                 R"("escaped":"C:\\Users\\name\\AppData",)"
                                 R"("unicode":"héllo wörld — файл — 名前 — 🎉",)"
                                 R"("shell":"$(rm -rf /); echo pwned && cat /etc/passwd | grep x > out.txt; `id`",)"
                                 R"("flag_like":"--evil-flag=1")"
                                 R"(})";

  auto started = cc::start_bundle_run(harness.endpoint,
                                      {.bundle_name_ = "acme.client-fixture", .bundle_version_ = 1U, .input_json_ = input_json});
  INFO((started.has_value() ? std::string{} : started.error().message_));
  REQUIRE(started.has_value());

  // The assertion that fails if the client's or the service's serialization
  // boundary mangles a value: the durably stored, re-read JSON must contain
  // each literal's exact decoded content. A fetch (rather than reusing the
  // start response) proves the value survived a full round trip through
  // storage, not merely reflection in one process's own request handling.
  auto fetched = cc::get_run(harness.endpoint, started->run_.run_id_);
  REQUIRE(fetched.has_value());
  ::google::protobuf::Struct decoded;
  REQUIRE(::google::protobuf::util::JsonStringToMessage(fetched->input_json_, &decoded).ok());
  CHECK(decoded.fields().at("path").string_value() == "/var/lib/a dir with spaces/file.txt");
  CHECK(decoded.fields().at("quoted").string_value() == R"(she said "hello" and 'goodbye')");
  CHECK(decoded.fields().at("multiline").string_value() == "line one\nline two\ttabbed");
  CHECK(decoded.fields().at("escaped").string_value() == R"(C:\Users\name\AppData)");
  CHECK(decoded.fields().at("unicode").string_value() == "héllo wörld — файл — 名前 — 🎉");
  CHECK(decoded.fields().at("shell").string_value() == "$(rm -rf /); echo pwned && cat /etc/passwd | grep x > out.txt; `id`");
  // Option-like content remains a plain string value, never reinterpreted.
  CHECK(decoded.fields().at("flag_like").string_value() == "--evil-flag=1");
}

TEST_CASE("SCN-2685 a malformed input JSON parse failure never echoes the rejected text, so a credential inside it "
          "cannot reach a diagnostic",
          "[client][literal-data][redaction][SCN-2685]") {
  client_harness harness(mapped_principal);
  {
    database_owner setup(harness.database_path);
    install_open_bundle(setup.bundles);
  }
  const std::string secret_bearing =
      R"({"api_key":"sk-live-should-not-leak-into-any-diagnostic",)"; // deliberately truncated JSON

  SECTION("start_run") {
    auto failed = cc::start_run(harness.endpoint, {.input_json_ = secret_bearing});
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error().code_ == cc::error_code::invalid_argument);
    // The assertion that fails if this mechanism is reverted: the message
    // would otherwise interpolate the whole rejected string via '{}'.
    CHECK(failed.error().message_.find("sk-live-should-not-leak") == std::string::npos);
    CHECK(failed.error().message_.find("api_key") == std::string::npos);
  }

  SECTION("start_bundle_run") {
    auto failed = cc::start_bundle_run(
        harness.endpoint, {.bundle_name_ = "acme.client-fixture", .bundle_version_ = 1U, .input_json_ = secret_bearing});
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error().code_ == cc::error_code::invalid_argument);
    CHECK(failed.error().message_.find("sk-live-should-not-leak") == std::string::npos);
    CHECK(failed.error().message_.find("api_key") == std::string::npos);
  }
}

TEST_CASE("SCN-2664 an unknown bundle and an unauthorized principal are the same non-leaking refusal",
          "[client][bundle][error][SCN-2664]") {
  client_harness harness(mapped_principal);
  {
    database_owner setup(harness.database_path);
    install_open_bundle(setup.bundles); // authorizes only mapped_principal
  }

  SECTION("unknown bundle") {
    auto started = cc::start_bundle_run(harness.endpoint,
                                        {.bundle_name_ = "acme.does-not-exist", .bundle_version_ = 1U, .input_json_ = "{}"});
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error().code_ == cc::error_code::not_found);
  }

  SECTION("spoofed console authority is refused before effects") {
    auto started = cc::start_bundle_run(
        harness.endpoint,
        {.bundle_name_ = "acme.client-fixture", .bundle_version_ = 1U, .input_json_ = R"({"console_session_id":"x"})"});
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error().code_ == cc::error_code::invalid_argument);
  }

  SECTION("unauthorized principal gets the identical not_found a missing bundle gives") {
    // A second Unix listener, mapped to a DIFFERENT principal, attached to the
    // SAME database the first harness installed the bundle into.
    client_harness intruder(other_principal, "intruder", harness.database_path);
    auto started = cc::start_bundle_run(intruder.endpoint,
                                        {.bundle_name_ = "acme.client-fixture", .bundle_version_ = 1U, .input_json_ = "{}"});
    REQUIRE_FALSE(started.has_value());
    CHECK(started.error().code_ == cc::error_code::not_found);
  }

  SECTION("answering an interaction reports missing adapter support rather than guessing or hanging") {
    // InteractionService is not registered on this listener at all
    // (src/lib/daemon_service/grpc/unix/README.md), so gRPC synthesizes
    // UNIMPLEMENTED immediately -- this must never be confused with a
    // deadline/hang, and it must never be silently treated as `not_found`.
    auto answered = cc::answer_interaction(
        harness.endpoint, {.console_session_id_ = request_uuid(0x10), .interaction_id_ = request_uuid(0x11), .answer_ = "42"});
    REQUIRE_FALSE(answered.has_value());
    CHECK(answered.error().code_ == cc::error_code::unimplemented);
  }
}

TEST_CASE("SCN-2665 a lost acknowledgement replays the same run and a changed input under the same identity conflicts",
          "[client][bundle][edge][SCN-2665]") {
  client_harness harness(mapped_principal);
  {
    database_owner setup(harness.database_path);
    install_open_bundle(setup.bundles);
  }

  const auto request_id = request_uuid(0x20);
  auto       first      = cc::start_bundle_run(harness.endpoint, {.bundle_name_    = "acme.client-fixture",
                                                                  .bundle_version_ = 1U,
                                                                  .input_json_     = R"({"target":"reindex"})",
                                                                  .request_id_     = request_id});
  REQUIRE(first.has_value());

  SECTION("same identity, same input: replays the identical run") {
    auto replay = cc::start_bundle_run(harness.endpoint, {.bundle_name_    = "acme.client-fixture",
                                                          .bundle_version_ = 1U,
                                                          .input_json_     = R"({"target":"reindex"})",
                                                          .request_id_     = request_id});
    REQUIRE(replay.has_value());
    CHECK(replay->run_.run_id_ == first->run_.run_id_);
  }

  SECTION("same identity, changed input: refused as a conflict, not a second run") {
    auto conflicting = cc::start_bundle_run(harness.endpoint, {.bundle_name_    = "acme.client-fixture",
                                                               .bundle_version_ = 1U,
                                                               .input_json_     = R"({"target":"something-else"})",
                                                               .request_id_     = request_id});
    REQUIRE_FALSE(conflicting.has_value());
    // The gRPC *status code* collapses the service's distinct `conflict` and
    // `aborted` classifications onto the same `ABORTED` value, but the
    // listener also serializes the service's `ErrorDetail` (with its own
    // `code`) into `grpc::Status::error_details()`; `classify()` decodes it,
    // so this idempotency conflict comes back as the dedicated, never-retry
    // `error_code::conflict`, not the retryable `aborted`. Reverting the
    // `classify()` decode step in `client_bridge.cpp` collapses this
    // assertion back to `error_code::aborted` and fails it.
    CHECK(conflicting.error().code_ == cc::error_code::conflict);
  }

  SECTION("stream reconnect resumes strictly after the last accepted cursor") {
    std::vector<std::uint64_t> sequences;
    auto [stopper, token] = stop_shortly();
    auto watched          = cc::watch_run(
        harness.endpoint, first->run_.run_id_, 0U,
        [&](const cc::run_event& event) -> std::expected<void, cc::error> {
          sequences.push_back(event.sequence_);
          return {};
        },
        token);
    REQUIRE(watched.has_value());
    REQUIRE_FALSE(sequences.empty());
    const auto resumed_from = sequences.back();

    std::vector<std::uint64_t> resumed_sequences;
    auto [resumed_stopper, resumed_token] = stop_shortly();
    auto resumed                          = cc::watch_run(
        harness.endpoint, first->run_.run_id_, resumed_from,
        [&](const cc::run_event& event) -> std::expected<void, cc::error> {
          resumed_sequences.push_back(event.sequence_);
          return {};
        },
        resumed_token);
    REQUIRE(resumed.has_value());
    for (const auto sequence : resumed_sequences)
      CHECK(sequence > resumed_from);
  }
}

TEST_CASE("cancel_run authorizes by console lineage or by bundle admission, chosen by the request", "[client][cancel]") {
  client_harness harness(mapped_principal);
  std::string    run_id;
  {
    database_owner setup(harness.database_path);
    auto           inserted = setup.workflows.insert_definition(
        workflow_definition_for(std::string(centurion::identity::builtin_workflow_definition_id), "embedded-service",
                                "return workflow.complete({ ok = true })\n"));
    INFO((inserted.has_value() ? std::string_view{} : inserted.error().message()));
    REQUIRE(inserted.has_value());
  }

  auto started = cc::start_run(harness.endpoint, {.input_json_ = "{}"});
  REQUIRE(started.has_value());
  run_id = started->run_id_;

  SECTION("a console-linked run can be cancelled") {
    const auto console_id = request_uuid(0x30);
    link_console_session(harness.database_path, mapped_principal, console_id, run_id);
    auto cancelled =
        cc::cancel_run(harness.endpoint, {.console_session_id_ = console_id, .run_id_ = run_id, .expected_event_sequence_ = 1U});
    INFO((cancelled.has_value() ? std::string{} : cancelled.error().message_));
    REQUIRE(cancelled.has_value());
    CHECK(cancelled->run_.status_ == "RUN_STATUS_CANCELLED");
  }

  SECTION("omitting the console session is a request shape, and reaches only a run this caller admitted") {
    // ADR-0057 changed this contract. An absent console session used to be
    // refused as `invalid_argument` before any control decision; it is now the
    // bundle-admitted path, authorized against `bundle_run_admissions`.
    //
    // This run came from `start_run`, so it carries NO admission row, and the
    // console-less arm must not reach it: the answer is the same non-leaking
    // `not_found` an absent run gives, never `invalid_argument` (which would
    // confirm the run exists) and never success (which would let any caller
    // control any console-less run by omitting one field).
    //
    // The positive case — the admitting principal cancelling its own bundle
    // run — is covered at the service level in
    // tests/daemon/bundle_admission_tests.cpp, where a bundle can be installed.
    auto cancelled =
        cc::cancel_run(harness.endpoint, {.console_session_id_ = "", .run_id_ = run_id, .expected_event_sequence_ = 1U});
    REQUIRE_FALSE(cancelled.has_value());
    CHECK(cancelled.error().code_ == cc::error_code::not_found);
  }

  SECTION("a console session that is present must still be canonical") {
    // The arms are chosen by what the request declares: a malformed session is
    // a malformed request, not a switch to the admission basis.
    auto cancelled = cc::cancel_run(harness.endpoint,
                                    {.console_session_id_ = "not-a-uuid", .run_id_ = run_id, .expected_event_sequence_ = 1U});
    REQUIRE_FALSE(cancelled.has_value());
    CHECK(cancelled.error().code_ == cc::error_code::invalid_argument);
  }
}

TEST_CASE("probe_bundle_capability distinguishes an unarmed bundle surface from a genuine transport failure",
          "[client][readiness]") {
  SECTION("armed: the Unix listener always composes the bundle repository") {
    client_harness harness(mapped_principal);
    auto           readiness = cc::probe_bundle_capability(harness.endpoint);
    REQUIRE(readiness.has_value());
    CHECK(*readiness == cc::capability_readiness::ready);
  }

  SECTION("an endpoint with nothing listening is a genuine transport failure, not unsupported") {
    temp_runtime unused_runtime;
    cc::endpoint dangling{.target_   = std::format("unix:{}", unused_runtime.socket("nothing-here").string()),
                          .deadline_ = std::chrono::milliseconds{200}};
    auto         readiness = cc::probe_bundle_capability(dangling);
    REQUIRE_FALSE(readiness.has_value());
    // Unavailable, but NOT the capability-refusal message: a caller must not
    // confuse "nothing is listening" with "this deployment never armed the
    // bundle surface" -- exactly the distinction this function exists to draw.
    CHECK(readiness.error().code_ == cc::error_code::unavailable);
  }
}

// `probe_bundle_capability` distinguishes "unsupported" from a bare "unavailable" by matching
// `client_bridge.cpp`'s `bundle_capability_message` constant against the wire refusal, exactly and
// case-for-case, with no fallback: `client_bridge.cpp`'s
// `failure.message_ == bundle_capability_message` check. Neither committed listener composition this suite can
// drive end to end actually exercises that specific wording mismatch, though: the owner-only Unix listener always
// composes the bundle repository (SECTION "armed" above), and neither the TLS nor in-process listener routes
// `ListWorkflowBundles` as a served method at all -- an unrouted method on a registered gRPC service never gets a
// completion-queue `Request*` posted for it, so a call against it hangs to the client's deadline instead of
// returning any refusal (`DEADLINE_EXCEEDED`, verified directly against a live `tls_listener` while authoring this
// test), which would prove nothing about the message match this constant exists to keep aligned.
//
// So this pins the coupling at its real source instead: `centurion::service::dispatch_list_workflow_bundles`
// (`rpc_dispatch.hpp`) is the same production capability-refusal path docs/roadmap.md's "the loopback TCP,
// in-process, and TLS transports resolve its capability key to `nullopt`" describes -- a transport that composes no
// bundle probe reaches it via `local_reference.cpp`'s and `tcp_listener.cpp`'s identical `rpc_gate_context` shape.
// Driving it directly here, with a probe that resolves no key at all, reproduces byte-for-byte the wire message any
// such transport actually sends, and asserts it against a third copy of `client_bridge.cpp`'s literal (that
// constant is `constexpr` in an anonymous namespace, so it has internal linkage and cannot be referenced from this
// translation unit): if `rpc_semantics.cpp`'s wording ever changes, this fails without needing a listener that
// would only hang instead of refusing.
TEST_CASE("the client's bundle-capability-refusal literal matches the service's actual wording",
          "[client][readiness][SCN-2664]") {
  temp_runtime runtime;
  auto         database_path = runtime.dir / "state.db";
  {
    auto database = open_database(database_path);
    migrate(database);
  }
  database_owner setup(database_path);
  install_open_bundle(setup.bundles);
  cs::run_service service(setup.workflows, {}, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, nullptr);
  cstore::rpc_audit_repository audit_repository(setup.connection);
  cs::rpc_audit_recorder       audit(audit_repository);

  // A probe that resolves no key at all (returns `nullopt`), not the absence of a probe: exactly what a transport
  // that never arms `centurion.workflow.bundles` (`tcp_listener.cpp`'s `unrouted_on_loopback`, or a hypothetical
  // TLS/in-process route) hands the dispatcher. The distinction matters -- `authorize_rpc_capability` returns
  // success on a genuinely absent probe (no probe composed at all), so only a probe that resolves and comes back
  // empty reaches this refusal.
  const cs::rpc_gate_context                  ungated{.principal_        = mapped_principal,
                                                      .capability_probe_ = [](std::string_view) { return std::nullopt; },
                                                      .audit_recorder_   = &audit};
  ::centurion::v1::ListWorkflowBundlesRequest request;
  request.mutable_page()->set_page_size(1U);
  auto refused = cs::dispatch_list_workflow_bundles(service, request, ungated);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == cs::error_code::unavailable);
  // A third copy of the literal `client_bridge.cpp`'s anonymous-namespace `bundle_capability_message` constant
  // hardcodes, reproduced here rather than shared by inclusion: that constant is `constexpr` in an anonymous
  // namespace and so has internal linkage, not shareable across translation units regardless of what links what --
  // it is this internal linkage, not `CLIENT_LIBRARY_DIRECTORY`'s link-dependency rule, that is the actual barrier
  // (this test target links both `centurion::client` and `centurion::daemon_service`). This test therefore catches
  // drift in the dominant direction, service wording changing out from under the client's literal, but not drift of
  // this file's own copy of the literal against `client_bridge.cpp`'s.
  CHECK(refused.error().message() == "required capability centurion.workflow.bundles is not advertised");
}

// ---------------------------------------------------------------------------
// Admission lifecycle through the extracted client (ADR-0048). Everything below
// travels the real owner-only Unix transport, so what it asserts is what a
// consuming product observes rather than what a repository returns in-process.
// ---------------------------------------------------------------------------

namespace {

/** Install one version of `acme.client-fixture`, each backed by its own definition. */
auto install_fixture_version(cstore::bundle_repository& bundles, std::uint64_t version) -> cstore::workflow_bundle {
  auto definition =
      workflow_definition_for(request_uuid(0x40 + version), "acme.client-fixture", std::format("return {}\n", version));
  definition.version_ = version;
  auto installed      = bundles.install(cstore::install_workflow_bundle_request{
      .id_           = request_uuid(0x50 + version),
      .identity_     = cstore::workflow_bundle_identity{.name_                  = "acme.client-fixture",
                                                        .version_               = version,
                                                        .input_contract_json_   = std::string(open_contract),
                                                        .input_contract_sha256_ = std::string(64, 'c'),
                                                        .authorized_principals_ = {std::string(mapped_principal)}},
      .definition_   = std::move(definition),
      .installed_at_ = fixed_time(),
  });
  INFO((installed.has_value() ? std::string_view{} : installed.error().message()));
  REQUIRE(installed.has_value());
  return installed->bundle_;
}

} // namespace

TEST_CASE("SCN-2682 a client sees an upgrade take new starts while its earlier run keeps the version that admitted it",
          "[client][bundle][lifecycle][SCN-2682]") {
  client_harness harness(mapped_principal);
  std::string    first_definition;
  std::string    second_definition;
  {
    database_owner setup(harness.database_path);
    first_definition  = install_fixture_version(setup.bundles, 1).definition_id_;
    second_definition = install_fixture_version(setup.bundles, 2).definition_id_;
    REQUIRE(setup.bundles.publish("acme.client-fixture", 1, fixed_time()).has_value());
  }

  // The catalog names the selection rather than leaving the client to guess it
  // from version ordering.
  auto listed = cc::list_workflow_bundles(harness.endpoint, {});
  INFO((listed.has_value() ? std::string{} : listed.error().message_));
  REQUIRE(listed.has_value());
  REQUIRE(listed->bundles_.size() == 2);
  for (const auto& entry : listed->bundles_)
    CHECK(entry.published_ == (entry.version_ == 1U));

  auto on_first = cc::start_bundle_run(
      harness.endpoint,
      {.bundle_name_ = "acme.client-fixture", .use_published_version_ = true, .input_json_ = R"({"target":"reindex"})"});
  INFO((on_first.has_value() ? std::string{} : on_first.error().message_));
  REQUIRE(on_first.has_value());
  CHECK(on_first->bundle_.version_ == 1U);
  CHECK(on_first->bundle_.published_);
  const auto old_run = on_first->run_.run_id_;

  {
    database_owner upgrade(harness.database_path);
    REQUIRE(upgrade.bundles.publish("acme.client-fixture", 2, fixed_time()).has_value());
  }
  auto on_second = cc::start_bundle_run(
      harness.endpoint,
      {.bundle_name_ = "acme.client-fixture", .use_published_version_ = true, .input_json_ = R"({"target":"reindex"})"});
  INFO((on_second.has_value() ? std::string{} : on_second.error().message_));
  REQUIRE(on_second.has_value());
  CHECK(on_second->bundle_.version_ == 2U);
  CHECK(on_second->run_.run_id_ != old_run);
  CHECK(first_definition != second_definition);

  // The run started before the upgrade is untouched by it: same identity, still
  // readable, still the run the older version admitted.
  auto old_projection = cc::get_run(harness.endpoint, old_run);
  INFO((old_projection.has_value() ? std::string{} : old_projection.error().message_));
  REQUIRE(old_projection.has_value());
  CHECK(old_projection->run_id_ == old_run);

  // The rollback: an older compatible version is selected again and takes new
  // admission, while both earlier runs stay exactly as they were.
  {
    database_owner rollback(harness.database_path);
    REQUIRE(rollback.bundles.publish("acme.client-fixture", 1, fixed_time()).has_value());
  }
  auto rolled_back = cc::start_bundle_run(
      harness.endpoint,
      {.bundle_name_ = "acme.client-fixture", .use_published_version_ = true, .input_json_ = R"({"target":"reindex"})"});
  INFO((rolled_back.has_value() ? std::string{} : rolled_back.error().message_));
  REQUIRE(rolled_back.has_value());
  CHECK(rolled_back->bundle_.version_ == 1U);
  CHECK(cc::get_run(harness.endpoint, on_second->run_.run_id_).has_value());
  CHECK(cc::get_run(harness.endpoint, old_run).has_value());
}

TEST_CASE("SCN-2683/2684 a client sees a withdrawn version leave the catalog while the run it admitted stays retrievable",
          "[client][bundle][lifecycle][SCN-2684]") {
  client_harness harness(mapped_principal);
  {
    database_owner setup(harness.database_path);
    install_fixture_version(setup.bundles, 1);
    install_fixture_version(setup.bundles, 2);
  }

  auto admitted =
      cc::start_bundle_run(harness.endpoint, {.bundle_name_ = "acme.client-fixture", .bundle_version_ = 1U, .input_json_ = "{}"});
  INFO((admitted.has_value() ? std::string{} : admitted.error().message_));
  REQUIRE(admitted.has_value());
  const auto referenced_run = admitted->run_.run_id_;

  {
    database_owner removal(harness.database_path);
    REQUIRE(removal.bundles.retire("acme.client-fixture", 1, fixed_time()).has_value());
  }

  // Removal prevents new admission, with the byte-identical answer a version the
  // host never installed produces.
  auto refused =
      cc::start_bundle_run(harness.endpoint, {.bundle_name_ = "acme.client-fixture", .bundle_version_ = 1U, .input_json_ = "{}"});
  REQUIRE_FALSE(refused.has_value());
  auto never_existed =
      cc::start_bundle_run(harness.endpoint, {.bundle_name_ = "acme.client-fixture", .bundle_version_ = 9U, .input_json_ = "{}"});
  REQUIRE_FALSE(never_existed.has_value());
  CHECK(refused.error().code_ == never_existed.error().code_);
  CHECK(refused.error().message_ == never_existed.error().message_);

  // Retained: the run the withdrawn version admitted is still readable by the
  // principal that started it.
  auto retrievable = cc::get_run(harness.endpoint, referenced_run);
  INFO((retrievable.has_value() ? std::string{} : retrievable.error().message_));
  REQUIRE(retrievable.has_value());
  CHECK(retrievable->run_id_ == referenced_run);

  // Positive control: the version that was not withdrawn is still listed and
  // still startable, so the refusal above is the withdrawal rather than a broken
  // transport or an empty database.
  auto listed = cc::list_workflow_bundles(harness.endpoint, {});
  REQUIRE(listed.has_value());
  REQUIRE(listed->bundles_.size() == 1);
  CHECK(listed->bundles_.front().version_ == 2U);
  CHECK(
      cc::start_bundle_run(harness.endpoint, {.bundle_name_ = "acme.client-fixture", .bundle_version_ = 2U, .input_json_ = "{}"})
          .has_value());

  // Uninstall drains what is left: an empty catalog is valid, nothing admits a
  // new run, and every run already admitted stays retrievable.
  {
    database_owner drain(harness.database_path);
    auto           drained = drain.bundles.uninstall("acme.client-fixture", fixed_time());
    REQUIRE(drained.has_value());
    CHECK(*drained == 1);
  }
  auto emptied = cc::list_workflow_bundles(harness.endpoint, {});
  REQUIRE(emptied.has_value());
  CHECK(emptied->bundles_.empty());
  CHECK_FALSE(
      cc::start_bundle_run(harness.endpoint, {.bundle_name_ = "acme.client-fixture", .bundle_version_ = 2U, .input_json_ = "{}"})
          .has_value());
  CHECK(cc::get_run(harness.endpoint, referenced_run).has_value());

  // The capability stays armed through all of it: an uninstalled catalog is an
  // empty catalog, never an absent surface.
  auto readiness = cc::probe_bundle_capability(harness.endpoint);
  REQUIRE(readiness.has_value());
  CHECK(*readiness == cc::capability_readiness::ready);
}
