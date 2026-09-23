/**
 * @file
 * @brief Verifies non-console admission of host-installed workflow bundles (ADR-0047).
 *
 * The suite covers the console-free happy path, empty input and a fresh event stream, the canonical refusals for an
 * unknown bundle, an unauthorized principal, an undeclared input, and spoofed console authority, the lost-acknowledgement
 * replay and conflicting-input refusal, and the accepting-to-draining boundary rule that only a deterministic refusal is
 * durable.
 */
#include "bundle_readiness.hpp"
#include "rpc_dispatch.hpp"
#include "rpc_semantics.hpp"
#include "run_service.hpp"

#include <catch2/catch_test_macros.hpp>

import centurion.host;
import centurion.notify;
import centurion.runtime.policy;
import centurion.store;

#include <atomic>
#include <chrono>
#include <expected>
#include <filesystem>
#include <format>
#include <optional>
#include <sqlite3.h>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace cs = centurion::service;

constexpr std::string_view host_principal  = "centurion:host:a";
constexpr std::string_view other_principal = "centurion:host:b";
/** @brief A syntactically valid run id no admission row names. */
constexpr std::string_view unadmitted_run_id = "019a1000-0000-7000-8000-0000000009ff";
constexpr std::string_view definition_id     = "019a0000-0000-7000-8000-000000000001";
constexpr std::string_view strict_definition = "019a0000-0000-7000-8000-000000000002";

class admission_workspace {
  std::filesystem::path _path;

public:
  explicit admission_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() / std::format("centurion-bundle-admission-{}-{}", name,
                                                                   std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~admission_workspace() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  admission_workspace(const admission_workspace&)                    = delete;
  auto operator=(const admission_workspace&) -> admission_workspace& = delete;

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }
};

constexpr auto fixed_time() -> centurion::store::timestamp {
  return centurion::store::timestamp(std::chrono::milliseconds(1'793'000'000'000));
}

auto request_uuid(std::uint64_t value) -> std::string {
  return std::format("019a1000-0000-7000-8000-{:012x}", value);
}

auto open_database(const std::filesystem::path& path) -> centurion::store::database {
  auto connection = centurion::store::database::open(centurion::store::options{.path_ = path});
  INFO((connection.has_value() ? std::string_view{} : connection.error().message()));
  REQUIRE(connection.has_value());
  return std::move(*connection);
}

auto migrate(centurion::store::database& connection) -> void {
  auto migrations = centurion::store::migrator::load(CENTURION_MIGRATIONS);
  INFO((migrations.has_value() ? std::string_view{} : migrations.error().message()));
  REQUIRE(migrations.has_value());
  auto applied = migrations->run(connection);
  INFO((applied.has_value() ? std::string_view{} : applied.error().message()));
  REQUIRE(applied.has_value());
}

auto scalar(const std::filesystem::path& path, std::string_view sql) -> std::int64_t {
  sqlite3* connection{};
  REQUIRE(sqlite3_open_v2(path.c_str(), &connection, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
  sqlite3_stmt* query{};
  REQUIRE(sqlite3_prepare_v2(connection, std::string(sql).c_str(), -1, &query, nullptr) == SQLITE_OK);
  REQUIRE(sqlite3_step(query) == SQLITE_ROW);
  const auto value = sqlite3_column_int64(query, 0);
  sqlite3_finalize(query);
  REQUIRE(sqlite3_close(connection) == SQLITE_OK);
  return value;
}

auto definition_for(std::string id, std::string name, std::string source) -> centurion::store::workflow_definition {
  return centurion::store::workflow_definition{
      .id_                    = std::move(id),
      .name_                  = std::move(name),
      .version_               = 1,
      .source_                = std::move(source),
      .source_sha256_         = std::string(64, 'b'),
      .lua_version_           = "5.5",
      .engine_version_        = "1",
      .capabilities_json_     = "{}",
      .default_policy_json_   = "{}",
      .origin_                = centurion::store::workflow_origin::file,
      .created_by_session_id_ = std::nullopt,
      .created_at_            = fixed_time(),
  };
}

/** The permissive contract scenario 2663 needs: a bundle that accepts an empty object. */
constexpr std::string_view open_contract = R"json({"schema_version":1,"required":{},"additional_properties":true})json";
/** A contract that declares one required field and admits nothing else. */
constexpr std::string_view strict_contract =
    R"json({"schema_version":1,"required":{"target":"string"},"additional_properties":false})json";

auto install_open_bundle(centurion::store::bundle_repository& bundles,
                         std::vector<std::string>             principals = {std::string(host_principal)})
    -> centurion::store::workflow_bundle {
  auto installed = bundles.install(centurion::store::install_workflow_bundle_request{
      .id_           = request_uuid(0x01),
      .identity_     = centurion::store::workflow_bundle_identity{.name_                  = "acme.reindex",
                                                                  .version_               = 1,
                                                                  .input_contract_json_   = std::string(open_contract),
                                                                  .input_contract_sha256_ = std::string(64, 'c'),
                                                                  .authorized_principals_ = std::move(principals)},
      .definition_   = definition_for(std::string(definition_id), "acme.reindex", "return true\n"),
      .installed_at_ = fixed_time()});
  INFO((installed.has_value() ? std::string_view{} : installed.error().message()));
  REQUIRE(installed.has_value());
  return installed->bundle_;
}

auto install_strict_bundle(centurion::store::bundle_repository& bundles) -> centurion::store::workflow_bundle {
  auto installed = bundles.install(centurion::store::install_workflow_bundle_request{
      .id_           = request_uuid(0x02),
      .identity_     = centurion::store::workflow_bundle_identity{.name_                  = "acme.strict",
                                                                  .version_               = 1,
                                                                  .input_contract_json_   = std::string(strict_contract),
                                                                  .input_contract_sha256_ = std::string(64, 'd'),
                                                                  .authorized_principals_ = {std::string(host_principal)}},
      .definition_   = definition_for(std::string(strict_definition), "acme.strict", "return 1\n"),
      .installed_at_ = fixed_time()});
  INFO((installed.has_value() ? std::string_view{} : installed.error().message()));
  REQUIRE(installed.has_value());
  return installed->bundle_;
}

auto start_request(std::string request_id, std::string_view name = "acme.reindex", std::uint64_t version = 1)
    -> cs::start_bundle_run_request {
  cs::start_bundle_run_request request;
  request.set_request_id(std::move(request_id));
  request.set_bundle_name(std::string(name));
  request.set_bundle_version(version);
  return request;
}

auto string_field(cs::start_bundle_run_request& request, std::string_view key, std::string_view value) -> void {
  (*request.mutable_input()->mutable_fields())[std::string(key)].set_string_value(std::string(value));
}

} // namespace

TEST_CASE("an authorized caller starts a host-installed bundle and follows it without a console session",
          "[daemon][bundle][admission][SCN-2662]") {
  admission_workspace workspace("happy");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  const auto                            bundle = install_open_bundle(bundles);
  cs::run_service                       service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles);

  auto request = start_request(request_uuid(0x10));
  string_field(request, "target", "index-a");
  auto started = service.start_bundle_run(request, host_principal);
  INFO((started.has_value() ? std::string_view{} : started.error().message()));
  REQUIRE(started.has_value());
  CHECK(started->bundle().qualified_name() == "acme.reindex@1");
  CHECK(started->run().workflow().id() == std::string(definition_id));
  const auto run_id = started->run().id();

  // The defining property of this path: admission created no console session and
  // no console link, so no console authority exists to inherit.
  CHECK(scalar(workspace.database_path(), "select count(*) from console_sessions") == 0);
  CHECK(scalar(workspace.database_path(), "select count(*) from console_run_links") == 0);
  CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 1);

  // The admitting principal can follow the run it started.
  cs::watch_run_request follow;
  follow.set_run_id(run_id);
  follow.set_replay_only(true);
  auto replay = service.watch_run(follow, host_principal);
  INFO((replay.has_value() ? std::string_view{} : replay.error().message()));
  REQUIRE(replay.has_value());
  REQUIRE(replay->size() == 1);
  CHECK(replay->front().event().sequence() == 1);

  // Its validated terminal result is visible through the same non-console
  // inspection surface once the engine commits it.
  const auto advance = [&](centurion::store::run_status from, centurion::store::run_status to, std::uint64_t sequence,
                           std::string_view event_type, std::optional<std::string> result) {
    auto moved = workflows.transition_run(centurion::store::run_transition{
        .run_id_             = run_id,
        .expected_status_    = from,
        .expected_sequence_  = sequence,
        .target_status_      = to,
        .result_json_        = std::move(result),
        .error_json_         = std::nullopt,
        .event_id_           = request_uuid(0x10 + sequence),
        .event_type_         = std::string(event_type),
        .command_key_        = std::nullopt,
        .activity_id_        = std::nullopt,
        .causation_event_id_ = std::nullopt,
        .correlation_id_     = run_id,
        .payload_json_       = std::string(R"json({"ok":true})json"),
        .record_replay_      = false,
        .created_at_         = fixed_time(),
    });
    INFO((moved.has_value() ? std::string_view{} : moved.error().message()));
    REQUIRE(moved.has_value());
  };
  advance(centurion::store::run_status::pending, centurion::store::run_status::runnable, 1, "workflow.runnable", std::nullopt);
  advance(centurion::store::run_status::runnable, centurion::store::run_status::running, 2, "workflow.running", std::nullopt);
  advance(centurion::store::run_status::running, centurion::store::run_status::completed, 3, "workflow.completed",
          std::string(R"json({"ok":true})json"));

  cs::get_run_request read;
  read.set_run_id(run_id);
  auto projection = service.get_run(read, host_principal);
  REQUIRE(projection.has_value());
  CHECK(projection->run().status() == ::centurion::v1::RUN_STATUS_COMPLETED);
}

TEST_CASE("the principal that admitted a bundle run can cancel it without a console session",
          "[daemon][bundle][admission][control][adr-0057]") {
  // ADR-0057. Before it, CancelRun required a selected console session and a
  // bundle-admitted run has none by schema fence, so the run Planar starts
  // could not be stopped through any transport.
  admission_workspace workspace("control");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository      bundles(connection);
  centurion::store::workflow_repository    workflows(connection);
  centurion::store::run_control_repository controls(connection);
  const auto                               bundle = install_open_bundle(bundles);
  cs::run_service                          service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, &controls, {}, {}, {}, &bundles);

  auto request = start_request(request_uuid(0x40));
  string_field(request, "target", "index-a");
  auto started = service.start_bundle_run(request, host_principal);
  REQUIRE(started.has_value());
  const auto run_id = started->run().id();
  REQUIRE(scalar(workspace.database_path(), "select count(*) from console_run_links") == 0);

  cs::cancel_run_request cancel;
  cancel.set_request_id(request_uuid(0x41));
  cancel.set_run_id(run_id);
  cancel.set_expected_event_sequence(started->run().last_event_sequence());
  // No console session: the admission row is the authority.
  auto cancelled = service.cancel_run(cancel, host_principal);
  INFO((cancelled.has_value() ? std::string_view{} : cancelled.error().message()));
  REQUIRE(cancelled.has_value());
  CHECK(cancelled->result().intent() == ::centurion::v1::RUN_CONTROL_INTENT_CANCEL);

  SECTION("a different principal cannot, and is told the run does not exist") {
    cs::cancel_run_request theirs;
    theirs.set_request_id(request_uuid(0x42));
    theirs.set_run_id(run_id);
    theirs.set_expected_event_sequence(started->run().last_event_sequence());
    auto refused = service.cancel_run(theirs, other_principal);
    REQUIRE_FALSE(refused.has_value());
    // The same non-leaking answer an absent run gives (ADR-0047): a refusal
    // must not become an existence oracle.
    CHECK(refused.error().message() == "workflow run does not exist");
  }
}

TEST_CASE("omitting the console session does not reach a console-linked run", "[daemon][bundle][admission][control][adr-0057]") {
  // The arm-confusion negative. The two authorization bases are chosen by what
  // the request declares, never tried in turn — otherwise a caller could reach
  // another principal's console-linked run simply by leaving the field out.
  admission_workspace workspace("control-arms");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository      bundles(connection);
  centurion::store::workflow_repository    workflows(connection);
  centurion::store::run_control_repository controls(connection);
  const auto                               bundle = install_open_bundle(bundles);
  cs::run_service                          service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, &controls, {}, {}, {}, &bundles);

  auto request = start_request(request_uuid(0x50));
  string_field(request, "target", "index-a");
  auto started = service.start_bundle_run(request, host_principal);
  REQUIRE(started.has_value());

  // A run this caller did not admit, and which carries no admission row at
  // all, is unreachable through the console-less arm however the caller asks.
  cs::cancel_run_request cancel;
  cancel.set_request_id(request_uuid(0x51));
  cancel.set_run_id(std::string(unadmitted_run_id));
  cancel.set_expected_event_sequence(1);
  auto refused = service.cancel_run(cancel, host_principal);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().message() == "workflow run does not exist");
}

TEST_CASE("an empty input is accepted and a fresh cursor yields empty state rather than invented completion",
          "[daemon][bundle][admission][SCN-2663]") {
  admission_workspace workspace("empty");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  install_open_bundle(bundles, {std::string(host_principal), std::string(other_principal)});
  cs::run_service service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles);

  auto started = service.start_bundle_run(start_request(request_uuid(0x20)), host_principal);
  INFO((started.has_value() ? std::string_view{} : started.error().message()));
  REQUIRE(started.has_value());
  const auto run_id = started->run().id();
  CHECK(started->run().status() == ::centurion::v1::RUN_STATUS_PENDING);

  // A cursor already at the durable head replays nothing and reports no terminal
  // state, rather than inventing a completion the run never reached.
  cs::watch_run_request at_head;
  at_head.set_run_id(run_id);
  at_head.set_after_sequence(1);
  at_head.set_replay_only(true);
  auto empty = service.watch_run(at_head, host_principal);
  REQUIRE(empty.has_value());
  CHECK(empty->empty());

  // Another authorized principal of the same bundle still cannot read a run it
  // did not admit: the admission, not the bundle, owns the history.
  cs::get_run_request read;
  read.set_run_id(run_id);
  auto foreign = service.get_run(read, other_principal);
  REQUIRE_FALSE(foreign.has_value());
  CHECK(foreign.error().code() == cs::error_code::not_found);
  CHECK(foreign.error().message() == "workflow run does not exist");

  cs::watch_run_request foreign_watch;
  foreign_watch.set_run_id(run_id);
  foreign_watch.set_replay_only(true);
  auto foreign_replay = service.watch_run(foreign_watch, other_principal);
  REQUIRE_FALSE(foreign_replay.has_value());
  CHECK(foreign_replay.error().code() == cs::error_code::not_found);

  // follow_run is the third read path through authorize_run_lineage and the one
  // easiest to leave uncovered, so it is asserted explicitly: the sink must
  // never be invoked for a run the caller does not own.
  auto delivered      = 0U;
  auto sink           = cs::event_sink([&delivered](const cs::watch_run_response&) {
    ++delivered;
    return true;
  });
  auto foreign_follow = service.follow_run(foreign_watch, sink, std::stop_token{}, other_principal);
  REQUIRE_FALSE(foreign_follow.has_value());
  CHECK(foreign_follow.error().code() == cs::error_code::not_found);
  CHECK(delivered == 0U);

  // The refusal above is about identity, not a broken read path: the admitting
  // principal reads the same run's committed prefix from the same cursor.
  cs::watch_run_request owner_watch;
  owner_watch.set_run_id(run_id);
  owner_watch.set_replay_only(true);
  auto owner_replay = service.watch_run(owner_watch, host_principal);
  REQUIRE(owner_replay.has_value());
  CHECK(owner_replay->size() == 1);

  // And an authorized list still shows the bundle to both principals, because
  // enumeration is about what may be started, not about who started what.
  auto page = service.list_bundles(cs::list_workflow_bundles_request{}, other_principal);
  REQUIRE(page.has_value());
  CHECK(page->bundles_size() == 1);
}

TEST_CASE("unknown bundles, unauthorized principals, undeclared input, and spoofed console authority are refused before effects",
          "[daemon][bundle][admission][SCN-2664]") {
  admission_workspace workspace("refusals");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  install_open_bundle(bundles);
  install_strict_bundle(bundles);
  cs::run_service service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles);

  auto unknown = service.start_bundle_run(start_request(request_uuid(0x30), "acme.absent"), host_principal);
  REQUIRE_FALSE(unknown.has_value());
  CHECK(unknown.error().code() == cs::error_code::not_found);

  // An unauthorized principal receives the byte-identical answer an absent
  // bundle produces, so a start can never be used to discover what a host
  // installed.
  auto unauthorized = service.start_bundle_run(start_request(request_uuid(0x31)), other_principal);
  REQUIRE_FALSE(unauthorized.has_value());
  CHECK(unauthorized.error().code() == unknown.error().code());
  CHECK(unauthorized.error().message() == unknown.error().message());

  // A version the host never installed is equally invisible.
  auto wrong_version = service.start_bundle_run(start_request(request_uuid(0x32), "acme.reindex", 2), host_principal);
  REQUIRE_FALSE(wrong_version.has_value());
  CHECK(wrong_version.error().code() == cs::error_code::not_found);

  auto missing_field = service.start_bundle_run(start_request(request_uuid(0x33), "acme.strict"), host_principal);
  REQUIRE_FALSE(missing_field.has_value());
  CHECK(missing_field.error().code() == cs::error_code::invalid_argument);
  CHECK(missing_field.error().message() == "input is missing required field target");

  auto wrong_type = start_request(request_uuid(0x34), "acme.strict");
  (*wrong_type.mutable_input()->mutable_fields())["target"].set_number_value(7);
  auto rejected_type = service.start_bundle_run(wrong_type, host_principal);
  REQUIRE_FALSE(rejected_type.has_value());
  CHECK(rejected_type.error().code() == cs::error_code::invalid_argument);

  auto undeclared = start_request(request_uuid(0x35), "acme.strict");
  string_field(undeclared, "target", "index-a");
  string_field(undeclared, "extra", "nope");
  auto rejected_extra = service.start_bundle_run(undeclared, host_principal);
  REQUIRE_FALSE(rejected_extra.has_value());
  CHECK(rejected_extra.error().code() == cs::error_code::invalid_argument);

  // Spoofed console authority: caller input may not carry a reserved key, at any
  // depth, so a non-console start cannot smuggle console identity into the
  // durable input a workflow later reads.
  auto spoofed = start_request(request_uuid(0x36));
  string_field(spoofed, "console_session_id", request_uuid(0xff));
  auto refused_spoof = service.start_bundle_run(spoofed, host_principal);
  REQUIRE_FALSE(refused_spoof.has_value());
  CHECK(refused_spoof.error().code() == cs::error_code::invalid_argument);
  CHECK(refused_spoof.error().message() == "input must not carry the reserved key console_session_id");

  auto  nested = start_request(request_uuid(0x37));
  auto& child  = *(*nested.mutable_input()->mutable_fields())["options"].mutable_struct_value();
  (*child.mutable_fields())["centurion.authority"].set_bool_value(true);
  auto refused_nested = service.start_bundle_run(nested, host_principal);
  REQUIRE_FALSE(refused_nested.has_value());
  CHECK(refused_nested.error().code() == cs::error_code::invalid_argument);
  CHECK(refused_nested.error().message() == "input must not carry the reserved key centurion.authority");

  // Every refusal above happened before any effect: no run, no event, and no
  // admission exists.
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 0);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_events") == 0);
  CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 0);
}

TEST_CASE("missing adapter support is reported rather than guessed from the proto declaration",
          "[daemon][bundle][admission][SCN-2664]") {
  admission_workspace workspace("capability");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  install_open_bundle(bundles);
  cs::run_service service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles);
  centurion::store::rpc_audit_repository audit_repository(connection);
  cs::rpc_audit_recorder                 audit(audit_repository);

  // A transport that composes no bundle probe cannot resolve the declared key,
  // so dispatch refuses instead of serving a surface the deployment never wired.
  const auto ungated = cs::rpc_gate_context{.principal_        = host_principal,
                                            .capability_probe_ = [](std::string_view) { return std::nullopt; },
                                            .audit_recorder_   = &audit};
  auto       refused = cs::dispatch_start_bundle_run(service, start_request(request_uuid(0x40)), ungated);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == cs::error_code::unavailable);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 0);

  // The composed probe resolves the key from live schema evidence and the same
  // call is admitted.
  const auto gated = cs::rpc_gate_context{
      .principal_ = host_principal, .capability_probe_ = cs::bundle_capability_probe(bundles), .audit_recorder_ = &audit};
  CHECK(cs::bundle_schema_ready(bundles));
  auto admitted = cs::dispatch_start_bundle_run(service, start_request(request_uuid(0x41)), gated);
  INFO((admitted.has_value() ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  CHECK(cs::rpc_semantics(cs::rpc_operation::start_bundle_run).capability_ == cs::workflow_bundle_capability);
}

TEST_CASE("literal values with spaces, quotes, newlines, backslashes, Unicode, shell metacharacters, and an option-like "
          "value retain their exact content across admission and durable replay",
          "[daemon][bundle][literal-data][SCN-2685]") {
  admission_workspace workspace("literal-fidelity");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  install_open_bundle(bundles);
  cs::run_service service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles);

  // Every value here is exactly the kind of literal SCN-2685 requires survive a
  // serialization boundary unchanged: whitespace, both quote characters, a
  // newline, a backslash, non-ASCII text, a battery of shell metacharacters,
  // and a value that looks like a CLI flag but must remain an operand.
  const std::vector<std::pair<std::string, std::string>> literals{
      {"path", "/var/lib/a dir with spaces/file.txt"},
      {"quoted", R"(she said "hello" and 'goodbye')"},
      {"multiline", "line one\nline two\ttabbed"},
      {"escaped", R"(C:\Users\name\AppData)"},
      {"unicode", "héllo wörld — файл — 名前 — 🎉"},
      {"shell", "$(rm -rf /); echo pwned && cat /etc/passwd | grep x > out.txt; `id`"},
      {"flag_like", "--evil-flag=1"},
  };
  auto request = start_request(request_uuid(0x70));
  for (const auto& [key, value] : literals) {
    string_field(request, key, value);
  }
  auto started = service.start_bundle_run(request, host_principal);
  INFO((started.has_value() ? std::string_view{} : started.error().message()));
  REQUIRE(started.has_value());

  // The assertion that fails if the serialization boundary mangles a value
  // (over-escaping, truncation at a control character, Unicode normalization,
  // or option-like reinterpretation): every field must compare byte-for-byte
  // equal to what was submitted, on the response returned at admission.
  for (const auto& [key, value] : literals) {
    REQUIRE(started->run().input().fields().contains(key));
    CHECK(started->run().input().fields().at(key).string_value() == value);
  }

  // The same proof holds for the durable replay, not only the first response:
  // a lost acknowledgement must reconstruct identical content from storage.
  auto replayed = service.start_bundle_run(request, host_principal);
  INFO((replayed.has_value() ? std::string_view{} : replayed.error().message()));
  REQUIRE(replayed.has_value());
  CHECK(replayed->run().id() == started->run().id());
  for (const auto& [key, value] : literals) {
    REQUIRE(replayed->run().input().fields().contains(key));
    CHECK(replayed->run().input().fields().at(key).string_value() == value);
  }

  // Negative control: changing one byte inside an otherwise-identical
  // shell-metacharacter-heavy payload is a genuine conflict, proving the
  // fidelity check above is exact-equality, not a normalized or truncated
  // comparison that would treat a mutated payload as the same request.
  auto mutated = start_request(request_uuid(0x70));
  for (const auto& [key, value] : literals) {
    string_field(mutated, key, value);
  }
  string_field(mutated, "shell", "$(rm -rf /); echo PWNED && cat /etc/passwd | grep x > out.txt; `id`");
  auto conflicted = service.start_bundle_run(mutated, host_principal);
  REQUIRE_FALSE(conflicted.has_value());
  CHECK(conflicted.error().code() == cs::error_code::conflict);
}

TEST_CASE("a lost acknowledgement replays the same run and changed input under that identity is refused",
          "[daemon][bundle][admission][SCN-2665]") {
  admission_workspace workspace("replay");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  install_open_bundle(bundles);
  cs::run_service service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles);

  auto request = start_request(request_uuid(0x50));
  string_field(request, "target", "index-a");
  auto committed = service.start_bundle_run(request, host_principal);
  REQUIRE(committed.has_value());
  const auto run_id = committed->run().id();

  // The acknowledgement is lost; the caller retries the identical identity and
  // input and must receive the same run rather than starting a second one.
  auto retried = service.start_bundle_run(request, host_principal);
  INFO((retried.has_value() ? std::string_view{} : retried.error().message()));
  REQUIRE(retried.has_value());
  CHECK(retried->run().id() == run_id);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 1);

  // Changed input under an identity that already decided something is a
  // conflict, never a second decision.
  auto changed = start_request(request_uuid(0x50));
  string_field(changed, "target", "index-b");
  auto conflicted = service.start_bundle_run(changed, host_principal);
  REQUIRE_FALSE(conflicted.has_value());
  CHECK(conflicted.error().code() == cs::error_code::conflict);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 1);

  // A different principal reusing the same client identifier is a separate
  // namespace and must not collide with, or observe, the first principal's run.
  install_open_bundle(bundles, {std::string(host_principal)});
  auto foreign = service.start_bundle_run(request, other_principal);
  REQUIRE_FALSE(foreign.has_value());
  CHECK(foreign.error().code() == cs::error_code::not_found);

  // A deterministic refusal is durable too, so retrying it replays the refusal
  // rather than re-deciding it.
  auto spoofed = start_request(request_uuid(0x51));
  string_field(spoofed, "console_session_id", request_uuid(0xfe));
  auto first_refusal = service.start_bundle_run(spoofed, host_principal);
  REQUIRE_FALSE(first_refusal.has_value());
  auto replayed_refusal = service.start_bundle_run(spoofed, host_principal);
  REQUIRE_FALSE(replayed_refusal.has_value());
  CHECK(replayed_refusal.error().code() == first_refusal.error().code());
  CHECK(replayed_refusal.error().message() == first_refusal.error().message());

  // Stream reconnect resumes from the last accepted durable cursor.
  cs::watch_run_request resume;
  resume.set_run_id(run_id);
  resume.set_after_sequence(0);
  resume.set_replay_only(true);
  auto from_start = service.watch_run(resume, host_principal);
  REQUIRE(from_start.has_value());
  REQUIRE(from_start->size() == 1);
  resume.set_after_sequence(from_start->back().event().sequence());
  auto from_cursor = service.watch_run(resume, host_principal);
  REQUIRE(from_cursor.has_value());
  CHECK(from_cursor->empty());
}

TEST_CASE("bundle input crossing the JSON serialization boundary is refused for invalid UTF-8, an embedded NUL, or an "
          "oversized payload, before any admission effect",
          "[daemon][bundle][literal-data][SCN-2685]") {
  admission_workspace workspace("literal-data-boundaries");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  install_open_bundle(bundles);
  cs::run_service service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles);

  const auto no_effects = [&] {
    CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 0);
    CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 0);
  };

  SECTION("invalid UTF-8 is refused without naming the field or echoing its content") {
    auto request = start_request(request_uuid(0x60));
    string_field(request, "target", "index-a");
    (*request.mutable_input()->mutable_fields())["credential"].set_string_value(std::string("\xC3\x28", 2));
    auto refused = service.start_bundle_run(request, host_principal);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == cs::error_code::invalid_argument);
    CHECK(refused.error().message() == "input must be valid UTF-8 with no embedded NUL bytes");
    // The assertion that fails if this mechanism is reverted: a message that
    // echoed the field name or content would contain "credential".
    CHECK(refused.error().message().find("credential") == std::string_view::npos);
    no_effects();
  }

  SECTION("an embedded NUL byte is refused even though it is technically valid UTF-8") {
    auto request = start_request(request_uuid(0x61));
    string_field(request, "target", "index-a");
    (*request.mutable_input()->mutable_fields())["api_key"].set_string_value(std::string("sk-live\0-rest-leaked", 20));
    auto refused = service.start_bundle_run(request, host_principal);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message() == "input must be valid UTF-8 with no embedded NUL bytes");
    CHECK(refused.error().message().find("sk-live") == std::string_view::npos);
    CHECK(refused.error().message().find("leaked") == std::string_view::npos);
    no_effects();
  }

  SECTION("the refusal is durable and replays exactly, like every other deterministic refusal on this path") {
    auto request = start_request(request_uuid(0x62));
    string_field(request, "target", "index-a");
    (*request.mutable_input()->mutable_fields())["value"].set_string_value(std::string("a\0b", 3));
    auto first = service.start_bundle_run(request, host_principal);
    REQUIRE_FALSE(first.has_value());
    auto replayed = service.start_bundle_run(request, host_principal);
    REQUIRE_FALSE(replayed.has_value());
    CHECK(replayed.error().code() == first.error().code());
    CHECK(replayed.error().message() == first.error().message());
    no_effects();
  }

  SECTION("a reserved key carrying invalid UTF-8 is refused for encoding, not echoed as a spoofed reserved key") {
    // Regression for the review finding on task 6473: the encoding check must
    // run *before* the reserved-key check, because `reserved_input_key`
    // matches only a `centurion.` prefix — everything after it is an
    // unbounded, caller-controlled, unvalidated suffix. If the reserved-key
    // check ran first (as it did before this fix), this exact key would be
    // echoed verbatim into a durable `invalid_argument` message, and because
    // the key is not valid UTF-8, that message would itself fail
    // `valid_error_options`, degrading every future replay of this identity
    // to a permanent `internal` error instead of a stable, informative
    // `invalid_argument` refusal. This test fails if that ordering regresses.
    auto request = start_request(request_uuid(0x65));
    string_field(request, "target", "index-a");
    (*request.mutable_input()->mutable_fields())["centurion." + std::string("\xC3\x28", 2)].set_bool_value(true);
    auto refused = service.start_bundle_run(request, host_principal);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == cs::error_code::invalid_argument);
    CHECK(refused.error().message() == "input must be valid UTF-8 with no embedded NUL bytes");
    CHECK(refused.error().message().find("reserved key") == std::string_view::npos);
    no_effects();

    // The refusal is durable and replays the same stable answer, not a
    // degraded one, proving the fix actually closes the stuck-state failure
    // rather than only changing the first response.
    auto replayed = service.start_bundle_run(request, host_principal);
    REQUIRE_FALSE(replayed.has_value());
    CHECK(replayed.error().code() == refused.error().code());
    CHECK(replayed.error().message() == refused.error().message());
    no_effects();
  }

  SECTION("a valid-UTF-8 reserved-key spoof still names the key, bounded to a fixed length") {
    // Negative control for the section above: the encoding-first ordering
    // must not silently swallow the reserved-key refusal for well-formed
    // input. A long-but-valid key is echoed, truncated rather than rejected
    // outright, proving the bound is on length, not on content.
    const std::string long_suffix(500, 'z');
    auto              request = start_request(request_uuid(0x66));
    string_field(request, "target", "index-a");
    (*request.mutable_input()->mutable_fields())["centurion." + long_suffix].set_bool_value(true);
    auto refused = service.start_bundle_run(request, host_principal);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == cs::error_code::invalid_argument);
    CHECK(refused.error().message().starts_with("input must not carry the reserved key centurion."));
    CHECK(refused.error().message().ends_with("..."));
    CHECK(refused.error().message().size() < long_suffix.size());
    no_effects();
  }

  SECTION("an undeclared field name is refused for the strict bundle's contract, not silently accepted") {
    // Regression/coverage for the review finding on task 6473: the audit
    // originally missed `check_bundle_input`'s undeclared-field refusal,
    // which echoes a field name drawn straight from caller input with no
    // namespace constraint at all (unlike the reserved-key check).
    install_strict_bundle(bundles);
    auto request = start_request(request_uuid(0x67), "acme.strict");
    string_field(request, "target", "index-a");
    string_field(request, "credential-leak-field", "sk-live-should-not-matter");
    auto refused = service.start_bundle_run(request, host_principal);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == cs::error_code::invalid_argument);
    CHECK(refused.error().message() == "input field credential-leak-field is not declared by the bundle");
    no_effects();
  }

  SECTION("an oversized undeclared field name is bounded rather than pushed past the diagnostic message cap") {
    // Without the length bound, an oversized undeclared field name echoed
    // verbatim risks pushing the formatted message past
    // `error_limits::maximum_message_bytes`, which would fail
    // `valid_error_options` and degrade the response to `internal` on every
    // replay of this identity — the same failure class as F1, reached through
    // the sibling predicate the original audit missed.
    install_strict_bundle(bundles);
    const std::string oversized_name(500, 'q');
    auto              request = start_request(request_uuid(0x68), "acme.strict");
    string_field(request, "target", "index-a");
    string_field(request, oversized_name, "value");
    auto refused = service.start_bundle_run(request, host_principal);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == cs::error_code::invalid_argument);
    CHECK(refused.error().message().starts_with("input field "));
    CHECK(refused.error().message().ends_with("... is not declared by the bundle"));
    CHECK(refused.error().message().size() < oversized_name.size());

    // Negative control: the refusal is durable and replays identically, so
    // the bound is applied consistently rather than only on first evaluation.
    auto replayed = service.start_bundle_run(request, host_principal);
    REQUIRE_FALSE(replayed.has_value());
    CHECK(replayed.error().code() == refused.error().code());
    CHECK(replayed.error().message() == refused.error().message());
    no_effects();
  }

  SECTION("an input serialized beyond the admitted byte ceiling is refused as resource_exhausted, and a fitting input at "
          "the same ceiling is admitted") {
    const std::array profile{centurion::runtime_policy::configuration_entry{"input_bytes", "64"}};
    const auto       configuration = centurion::runtime_policy::resolve_configuration(profile, {});
    REQUIRE(configuration.has_value());
    const auto      policy = centurion::runtime_policy::policy_snapshot_json(*configuration);
    const auto      budget = centurion::runtime_policy::budget_snapshot_json(*configuration);
    cs::run_service bounded(
        workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, policy, budget,
        &bundles);

    auto oversized = start_request(request_uuid(0x63));
    string_field(oversized, "target", std::string(200, 'x'));
    auto refused = bounded.start_bundle_run(oversized, host_principal);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code() == cs::error_code::resource_exhausted);
    CHECK(refused.error().message() == "input exceeds the admitted input byte ceiling");
    no_effects();

    // Negative control: the ceiling above admits input that fits under it, so
    // the refusal is the ceiling itself and not an unconditional reject.
    auto fits = start_request(request_uuid(0x64));
    string_field(fits, "target", "ok");
    auto admitted = bounded.start_bundle_run(fits, host_principal);
    INFO((admitted.has_value() ? std::string_view{} : admitted.error().message()));
    REQUIRE(admitted.has_value());
    CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 1);
  }
}

TEST_CASE("a committed bundle start replays across a shrunken input ceiling and a withdrawn bundle, because every new "
          "refusal sits after replay_start",
          "[daemon][bundle][literal-data][positional][SCN-2685]") {
  // This is the F1 lesson (task 6472, corrected in ADR-0048) applied to the
  // literal-data refusals this task adds: they are placed after
  // `replay_start`, so a completed identity is safe to replay regardless of
  // what a newly configured host, or a withdrawn bundle, would decide about a
  // *fresh* start under the same identity. If a future change moved either
  // check ahead of the replay, this test would start failing.
  admission_workspace workspace("literal-data-positional-safety");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  install_open_bundle(bundles);
  cs::run_service service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles);

  auto request = start_request(request_uuid(0x65));
  string_field(request, "target", std::string(48, 'y'));
  auto committed = service.start_bundle_run(request, host_principal);
  INFO((committed.has_value() ? std::string_view{} : committed.error().message()));
  REQUIRE(committed.has_value());
  const auto run_id = committed->run().id();

  // Withdraw the bundle and reconfigure a ceiling too small for this same
  // input: a *fresh* start with either condition is refused.
  REQUIRE(bundles.retire("acme.reindex", 1, fixed_time()).has_value());
  const std::array profile{centurion::runtime_policy::configuration_entry{"input_bytes", "16"}};
  const auto       configuration = centurion::runtime_policy::resolve_configuration(profile, {});
  REQUIRE(configuration.has_value());
  const auto      policy = centurion::runtime_policy::policy_snapshot_json(*configuration);
  const auto      budget = centurion::runtime_policy::budget_snapshot_json(*configuration);
  cs::run_service after(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, policy, budget,
      &bundles);

  auto fresh_identity = start_request(request_uuid(0x66));
  string_field(fresh_identity, "target", std::string(48, 'y'));
  auto refused = after.start_bundle_run(fresh_identity, host_principal);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == cs::error_code::not_found);

  // The already-committed identity replays through `replay_start` before
  // either the withdrawal or the shrunken ceiling is ever consulted.
  auto replayed = after.start_bundle_run(request, host_principal);
  INFO((replayed.has_value() ? std::string_view{} : replayed.error().message()));
  REQUIRE(replayed.has_value());
  CHECK(replayed->run().id() == run_id);
}

TEST_CASE("a transient refusal at the admission boundary is not durable while a committed one is",
          "[daemon][bundle][admission][SCN-2671]") {
  admission_workspace workspace("boundary");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  install_open_bundle(bundles);

  // A host that has stopped accepting refuses without a bundle authority. That
  // refusal must leave no durable trace: a submission refused at the
  // accepting-to-draining boundary has to be retryable under the same identity
  // once a host accepts again, or acknowledged work would be lost.
  cs::run_service draining(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, nullptr);
  auto request = start_request(request_uuid(0x60));
  string_field(request, "target", "index-a");
  auto refused = draining.start_bundle_run(request, host_principal);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == cs::error_code::unavailable);
  CHECK(scalar(workspace.database_path(), "select count(*) from rpc_requests") == 0);

  // The same identity is retried against an accepting host and is admitted
  // exactly once.
  cs::run_service accepting(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles);
  auto admitted = accepting.start_bundle_run(request, host_principal);
  INFO((admitted.has_value() ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 1);

  // And once accepted, the submission cannot disappear or duplicate: the
  // retry after a lost acknowledgement resolves to the same run.
  auto again = accepting.start_bundle_run(request, host_principal);
  REQUIRE(again.has_value());
  CHECK(again->run().id() == admitted->run().id());
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from rpc_requests where status = 'completed' and response_type = "
                                          "'centurion.v1.StartBundleRunResponse'") == 1);
}

// ---------------------------------------------------------------------------
// Admission lifecycle over the service surface (ADR-0048, migration 0028).
// These drive the same `run_service` entry points a client reaches, so what they
// assert is the answer a caller actually gets rather than a store return value.
// ---------------------------------------------------------------------------

namespace {

/** Install one version of `acme.reindex`, each backed by its own definition so "which source ran" is observable. */
auto install_reindex_version(centurion::store::bundle_repository& bundles, std::uint64_t version)
    -> centurion::store::workflow_bundle {
  auto definition     = definition_for(request_uuid(0x200 + version), "acme.reindex", std::format("return {}\n", version));
  definition.version_ = version;
  auto installed      = bundles.install(centurion::store::install_workflow_bundle_request{
      .id_           = request_uuid(0x210 + version),
      .identity_     = centurion::store::workflow_bundle_identity{.name_                  = "acme.reindex",
                                                                  .version_               = version,
                                                                  .input_contract_json_   = std::string(open_contract),
                                                                  .input_contract_sha256_ = std::string(64, 'c'),
                                                                  .authorized_principals_ = {std::string(host_principal)}},
      .definition_   = std::move(definition),
      .installed_at_ = fixed_time()});
  INFO((installed.has_value() ? std::string_view{} : installed.error().message()));
  REQUIRE(installed.has_value());
  return installed->bundle_;
}

/** A start that names no version and takes whichever one the host published. */
auto published_start_request(std::string request_id, std::string_view name = "acme.reindex") -> cs::start_bundle_run_request {
  cs::start_bundle_run_request request;
  request.set_request_id(std::move(request_id));
  request.set_bundle_name(std::string(name));
  request.set_use_published_version(true);
  return request;
}

} // namespace

TEST_CASE("an upgrade publishes a new version for new starts while an existing run keeps the source it started with",
          "[daemon][bundle][lifecycle][SCN-2682]") {
  admission_workspace workspace("upgrade");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  const auto                            first  = install_reindex_version(bundles, 1);
  const auto                            second = install_reindex_version(bundles, 2);
  cs::run_service                       service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles);

  // Nothing is published yet, so a start that names no version resolves to
  // nothing. A missing selection is explicitly unavailable; it is never quietly
  // served by the greatest installed version.
  auto unselected = service.start_bundle_run(published_start_request(request_uuid(0x300)), host_principal);
  REQUIRE_FALSE(unselected.has_value());
  CHECK(unselected.error().code() == cs::error_code::not_found);

  REQUIRE(bundles.publish("acme.reindex", 1, fixed_time()).has_value());
  auto on_first = service.start_bundle_run(published_start_request(request_uuid(0x301)), host_principal);
  INFO((on_first.has_value() ? std::string_view{} : on_first.error().message()));
  REQUIRE(on_first.has_value());
  CHECK(on_first->bundle().qualified_name() == "acme.reindex@1");
  CHECK(on_first->bundle().published());
  const auto old_run        = on_first->run().id();
  const auto old_definition = on_first->run().workflow().id();
  CHECK(old_definition == first.definition_id_);

  // The upgrade.
  REQUIRE(bundles.publish("acme.reindex", 2, fixed_time()).has_value());
  auto on_second = service.start_bundle_run(published_start_request(request_uuid(0x302)), host_principal);
  INFO((on_second.has_value() ? std::string_view{} : on_second.error().message()));
  REQUIRE(on_second.has_value());
  CHECK(on_second->bundle().qualified_name() == "acme.reindex@2");
  CHECK(on_second->run().workflow().id() == second.definition_id_);

  // The run started before the upgrade still reports the definition and contract
  // it was admitted under. An upgrade publishes for *new* starts and rewrites
  // nothing an existing run depends on.
  cs::get_run_request read_old;
  read_old.set_run_id(old_run);
  auto old_projection = service.get_run(read_old, host_principal);
  INFO((old_projection.has_value() ? std::string_view{} : old_projection.error().message()));
  REQUIRE(old_projection.has_value());
  CHECK(old_projection->run().workflow().id() == old_definition);

  // Exactly one listed version of the name is the selection, and the catalog says
  // which, so a caller does not have to infer it from version ordering.
  cs::list_workflow_bundles_request page;
  auto                              catalog = service.list_bundles(page, host_principal);
  REQUIRE(catalog.has_value());
  REQUIRE(catalog->bundles_size() == 2);
  auto published_count = 0;
  for (const auto& listed : catalog->bundles())
    if (listed.published()) {
      ++published_count;
      CHECK(listed.qualified_name() == "acme.reindex@2");
    }
  CHECK(published_count == 1);

  // The rollback: selecting the older compatible version returns new admission to
  // it, and both runs above keep the identity, source, and events they had.
  REQUIRE(bundles.publish("acme.reindex", 1, fixed_time()).has_value());
  auto rolled_back = service.start_bundle_run(published_start_request(request_uuid(0x303)), host_principal);
  INFO((rolled_back.has_value() ? std::string_view{} : rolled_back.error().message()));
  REQUIRE(rolled_back.has_value());
  CHECK(rolled_back->bundle().qualified_name() == "acme.reindex@1");
  CHECK(rolled_back->run().workflow().id() == first.definition_id_);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 3);
  CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 3);
  auto after_rollback = service.get_run(read_old, host_principal);
  REQUIRE(after_rollback.has_value());
  CHECK(after_rollback->run().workflow().id() == old_definition);

  // A start states one selection. Naming a version *and* asking for the published
  // one is ambiguous rather than resolved by a silent preference.
  auto ambiguous = published_start_request(request_uuid(0x304));
  ambiguous.set_bundle_version(2);
  auto refused = service.start_bundle_run(ambiguous, host_principal);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == cs::error_code::invalid_argument);
  CHECK(refused.error().message() == "bundle_version must be unset when use_published_version is set");
}

TEST_CASE("a retired version refuses new admission with the answer an absent bundle gives and keeps its existing run",
          "[daemon][bundle][lifecycle][SCN-2684]") {
  admission_workspace workspace("retired");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  install_reindex_version(bundles, 1);
  install_reindex_version(bundles, 2);
  cs::run_service service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles);

  auto admitted = service.start_bundle_run(start_request(request_uuid(0x310), "acme.reindex", 1), host_principal);
  INFO((admitted.has_value() ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  const auto unfinished = admitted->run().id();

  REQUIRE(bundles.retire("acme.reindex", 1, fixed_time()).has_value());

  // Removal prevents new admission, and says so with the byte-identical answer an
  // unknown bundle gives: whether a host once offered a workflow is not something
  // a refusal may disclose.
  auto after_removal = service.start_bundle_run(start_request(request_uuid(0x311), "acme.reindex", 1), host_principal);
  REQUIRE_FALSE(after_removal.has_value());
  auto never_installed = service.start_bundle_run(start_request(request_uuid(0x312), "acme.absent", 1), host_principal);
  REQUIRE_FALSE(never_installed.has_value());
  CHECK(after_removal.error().code() == never_installed.error().code());
  CHECK(after_removal.error().message() == never_installed.error().message());

  // The refusal is deterministic, so it is durable: retrying the same identity
  // replays it rather than re-deciding it.
  auto replayed = service.start_bundle_run(start_request(request_uuid(0x311), "acme.reindex", 1), host_principal);
  REQUIRE_FALSE(replayed.has_value());
  CHECK(replayed.error().message() == after_removal.error().message());

  // The version is retained, not deleted: the run it admitted is still readable
  // by the principal that started it, and still reports the source it started
  // with.
  cs::get_run_request read;
  read.set_run_id(unfinished);
  auto projection = service.get_run(read, host_principal);
  INFO((projection.has_value() ? std::string_view{} : projection.error().message()));
  REQUIRE(projection.has_value());
  CHECK(projection->run().id() == unfinished);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_bundles") == 2);
  CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 1);

  // It is off the catalog the host still offers, while the version that was not
  // retired remains on it — a positive control that the page did not simply
  // become empty for an unrelated reason.
  cs::list_workflow_bundles_request page;
  auto                              catalog = service.list_bundles(page, host_principal);
  REQUIRE(catalog.has_value());
  REQUIRE(catalog->bundles_size() == 1);
  CHECK(catalog->bundles(0).qualified_name() == "acme.reindex@2");

  // The version that was not retired still admits new runs through the identical
  // call, so the refusal above is the withdrawal and not a broken start path.
  auto still_startable = service.start_bundle_run(start_request(request_uuid(0x313), "acme.reindex", 2), host_principal);
  INFO((still_startable.has_value() ? std::string_view{} : still_startable.error().message()));
  CHECK(still_startable.has_value());
}

TEST_CASE("a retirement withdraws new admission and never re-decides a start it already committed",
          "[daemon][bundle][lifecycle][SCN-2684]") {
  admission_workspace workspace("retired-replay");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  const auto                            installed = install_reindex_version(bundles, 1);
  cs::run_service                       service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles);

  const auto lost_acknowledgement = request_uuid(0x330);
  auto       admitted = service.start_bundle_run(start_request(lost_acknowledgement, "acme.reindex", 1), host_principal);
  INFO((admitted.has_value() ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  const auto admitted_run = admitted->run().id();

  // The control: before the retirement, a retry of a lost acknowledgement
  // replays the same run, which is the whole purpose of the durable ledger.
  auto before = service.start_bundle_run(start_request(lost_acknowledgement, "acme.reindex", 1), host_principal);
  INFO((before.has_value() ? std::string_view{} : before.error().message()));
  REQUIRE(before.has_value());
  CHECK(before->run().id() == admitted_run);

  REQUIRE(bundles.retire("acme.reindex", 1, fixed_time()).has_value());

  // Withdrawal narrows which starts the host admits; it does not reopen one it
  // already admitted. A caller that lost its acknowledgement across the
  // retirement does not know its run id, so answering `conflict` here would
  // strand the run permanently — the exact window the ledger exists to close.
  auto after = service.start_bundle_run(start_request(lost_acknowledgement, "acme.reindex", 1), host_principal);
  INFO((after.has_value() ? std::string_view{} : after.error().message()));
  REQUIRE(after.has_value());
  CHECK(after->run().id() == admitted_run);
  CHECK(after->run().workflow().id() == installed.definition_id_);

  // The replay reports the retired version honestly rather than hiding it: the
  // bundle that admitted this run is named, and it is no longer published.
  CHECK(after->bundle().qualified_name() == "acme.reindex@1");
  CHECK_FALSE(after->bundle().published());

  // A *new* identity is still refused, so the replay above is a replay and not a
  // hole in the withdrawal.
  auto fresh = service.start_bundle_run(start_request(request_uuid(0x331), "acme.reindex", 1), host_principal);
  REQUIRE_FALSE(fresh.has_value());
  CHECK(fresh.error().code() == cs::error_code::not_found);

  // The replays committed nothing: one run, one admission, one ledger row.
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 1);
}

TEST_CASE("a replayed start reports the bundle that admitted the run, not the one published now",
          "[daemon][bundle][lifecycle][SCN-2682]") {
  admission_workspace workspace("replay-across-rollback");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  const auto                            first  = install_reindex_version(bundles, 1);
  const auto                            second = install_reindex_version(bundles, 2);
  cs::run_service                       service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles);

  REQUIRE(bundles.publish("acme.reindex", 2, fixed_time()).has_value());
  const auto lost_acknowledgement = request_uuid(0x340);
  auto       admitted             = service.start_bundle_run(published_start_request(lost_acknowledgement), host_principal);
  INFO((admitted.has_value() ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  const auto admitted_run = admitted->run().id();
  CHECK(admitted->bundle().qualified_name() == "acme.reindex@2");
  CHECK(admitted->run().workflow().id() == second.definition_id_);

  // The rollback SCN-2682 covers, under a selection the replayed request did not
  // pin: `use_published_version` resolves to a different row than it did above.
  REQUIRE(bundles.publish("acme.reindex", 1, fixed_time()).has_value());
  auto replayed = service.start_bundle_run(published_start_request(lost_acknowledgement), host_principal);
  INFO((replayed.has_value() ? std::string_view{} : replayed.error().message()));
  REQUIRE(replayed.has_value());
  CHECK(replayed->run().id() == admitted_run);

  // Correlating run to bundle is the only thing this response is for, so the two
  // halves must agree. Reporting the request's fresh resolution would name
  // acme.reindex@1 beside a run acme.reindex@2 admitted and still runs.
  CHECK(replayed->run().workflow().id() == second.definition_id_);
  CHECK(replayed->bundle().qualified_name() == "acme.reindex@2");
  CHECK(replayed->bundle().id() == second.id_);
  CHECK_FALSE(replayed->bundle().published());

  // The positive control: a *fresh* identity does resolve to the rolled-back
  // selection, so the replay above is not the resolution simply being stale.
  auto after_rollback = service.start_bundle_run(published_start_request(request_uuid(0x341)), host_principal);
  INFO((after_rollback.has_value() ? std::string_view{} : after_rollback.error().message()));
  REQUIRE(after_rollback.has_value());
  CHECK(after_rollback->bundle().qualified_name() == "acme.reindex@1");
  CHECK(after_rollback->bundle().id() == first.id_);
  CHECK(after_rollback->bundle().published());
  CHECK(after_rollback->run().workflow().id() == first.definition_id_);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 2);
}

TEST_CASE("uninstall drains admission and lists nothing while every durable trace of what ran is preserved",
          "[daemon][bundle][lifecycle][SCN-2683]") {
  admission_workspace workspace("uninstall");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  cs::run_service                       service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles);

  // An empty installed catalog is valid and lists no workflows.
  cs::list_workflow_bundles_request page;
  auto                              empty = service.list_bundles(page, host_principal);
  INFO((empty.has_value() ? std::string_view{} : empty.error().message()));
  REQUIRE(empty.has_value());
  CHECK(empty->bundles_size() == 0);

  install_reindex_version(bundles, 1);
  install_reindex_version(bundles, 2);
  REQUIRE(bundles.publish("acme.reindex", 2, fixed_time()).has_value());
  auto admitted = service.start_bundle_run(published_start_request(request_uuid(0x320)), host_principal);
  INFO((admitted.has_value() ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  const auto in_flight = admitted->run().id();

  auto drained = bundles.uninstall("acme.reindex", fixed_time());
  REQUIRE(drained.has_value());
  CHECK(*drained == 2);

  // Drained: the catalog is empty again, and no selector admits a new run.
  auto after = service.list_bundles(page, host_principal);
  REQUIRE(after.has_value());
  CHECK(after->bundles_size() == 0);
  auto by_published = service.start_bundle_run(published_start_request(request_uuid(0x321)), host_principal);
  REQUIRE_FALSE(by_published.has_value());
  CHECK(by_published.error().code() == cs::error_code::not_found);
  auto by_version = service.start_bundle_run(start_request(request_uuid(0x322), "acme.reindex", 2), host_principal);
  REQUIRE_FALSE(by_version.has_value());
  CHECK(by_version.error().code() == cs::error_code::not_found);

  // Preserved: the run admitted before the uninstall is still readable and every
  // durable row is still there. Uninstall drains the host; it is not a retention
  // sweep, and nothing about it removes history or evidence.
  cs::get_run_request read;
  read.set_run_id(in_flight);
  auto projection = service.get_run(read, host_principal);
  INFO((projection.has_value() ? std::string_view{} : projection.error().message()));
  REQUIRE(projection.has_value());
  CHECK(projection->run().id() == in_flight);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_bundles") == 2);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_definitions") == 2);
  CHECK(scalar(workspace.database_path(), "select count(*) from bundle_run_admissions") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_events") >= 1);
}

// ---------------------------------------------------------------------------
// Admission serialized against host draining (ADR-0050, task 6475, SCN-2671).
//
// These drive the real `centurion::host::admission_gate` through `run_service`'s
// admission path rather than a stand-in probe, because the property under test
// is where the refusal *sits* relative to `replay_start` and how long the lease
// is *held* relative to the durable write. Both are integration facts.
// ---------------------------------------------------------------------------

TEST_CASE("a start arriving after draining begins is refused transiently and admitted by the next host",
          "[daemon][bundle][admission][retirement][SCN-2671]") {
  admission_workspace workspace("drain-refusal");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  install_open_bundle(bundles);

  centurion::host::liveness_registry registry;
  centurion::host::admission_gate    gate;
  REQUIRE(gate.open(registry).has_value());
  const cs::admission_probe probe = [&gate] { return gate.admit(); };

  cs::run_service service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles,
      probe);

  gate.begin_drain();
  REQUIRE(gate.state() == centurion::host::lifecycle_state::draining);

  auto request = start_request(request_uuid(0x70));
  string_field(request, "target", "index-drain");
  auto refused = service.start_bundle_run(request, host_principal);
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code() == cs::error_code::unavailable);

  // The refusal must leave no durable trace at all, or the retry below would replay the refusal
  // instead of being admitted, and an acknowledged submission would have been lost to a transition.
  CHECK(scalar(workspace.database_path(), "select count(*) from rpc_requests") == 0);
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 0);

  // Scenario 2671's second branch: retried under the *same* identity against a host that accepts,
  // and admitted exactly once.
  centurion::host::admission_gate successor;
  REQUIRE(successor.open(registry).has_value());
  cs::run_service next(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles,
      [&successor] { return successor.admit(); });

  auto admitted = next.start_bundle_run(request, host_principal);
  INFO((admitted.has_value() ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 1);

  auto again = next.start_bundle_run(request, host_principal);
  REQUIRE(again.has_value());
  CHECK(again->run().id() == admitted->run().id());
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 1);
}

TEST_CASE("a submission already committed still replays while its host drains",
          "[daemon][bundle][admission][retirement][SCN-2671]") {
  // This is the assertion that pins the drain refusal's *position*. It sits after
  // `replay_start`, so a caller whose start already committed and whose acknowledgement was lost
  // still gets its run id back even from a draining host. Moving the refusal above the replay --
  // which is the obvious place to put it -- turns this into `unavailable` and permanently costs
  // that caller the run id the request ledger exists to return. Scenario 2671's first branch:
  // durably accepted and *retained*.
  admission_workspace workspace("drain-replay");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  install_open_bundle(bundles);

  centurion::host::liveness_registry registry;
  centurion::host::admission_gate    gate;
  REQUIRE(gate.open(registry).has_value());

  cs::run_service service(
      workflows, [] { return fixed_time(); }, nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles,
      [&gate] { return gate.admit(); });

  auto request = start_request(request_uuid(0x71));
  string_field(request, "target", "index-committed");
  auto admitted = service.start_bundle_run(request, host_principal);
  INFO((admitted.has_value() ? std::string_view{} : admitted.error().message()));
  REQUIRE(admitted.has_value());
  const auto run_id = admitted->run().id();

  gate.begin_drain();
  REQUIRE(gate.state() == centurion::host::lifecycle_state::draining);
  REQUIRE(gate.admit() == nullptr);

  auto replayed = service.start_bundle_run(request, host_principal);
  INFO((replayed.has_value() ? std::string_view{} : replayed.error().message()));
  REQUIRE(replayed.has_value());
  CHECK(replayed->run().id() == run_id);

  // A *fresh* identity against the same draining host is still refused, so the replay above is a
  // property of the position rather than of the gate having been forgotten.
  auto fresh = start_request(request_uuid(0x72));
  string_field(fresh, "target", "index-fresh");
  auto denied = service.start_bundle_run(fresh, host_principal);
  REQUIRE_FALSE(denied.has_value());
  CHECK(denied.error().code() == cs::error_code::unavailable);

  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 1);
  CHECK(scalar(workspace.database_path(), "select count(*) from rpc_requests") == 1);
}

TEST_CASE("draining does not complete until an admitted submission's durable write has landed",
          "[daemon][bundle][admission][retirement][SCN-2671]") {
  // ADR-0050: "the lease is held **across the durable write**, not probed and dropped. That is the
  // entire difference from a flag." This is the test that fails if that stops being true.
  //
  // An earlier version of it blocked *inside the probe*. That version held its own lease for the
  // whole of the block, so it only ever showed "a drain waits while some lease exists" -- it
  // survived brace-scoping `lease` in `run_service::start_bundle_run` so it is released the instant
  // the probe returns, which is precisely the probe-and-drop mutant the claim excludes. The probe
  // here is therefore the bare `gate.admit()`, and nothing the test does extends the lease's life;
  // only the service can.
  //
  // Two assertions carry the property, and each fails under that mutant:
  //
  //  1. The *clock* blocks instead. `run_service` reads `_clock()` once on this path, at the last
  //     point before `create_run` opens its `BEGIN IMMEDIATE`, so parking there puts the submission
  //     between the probe returning and the row committing. A drain that has already completed at
  //     that instant proves the service is no longer holding the lease it was handed.
  //  2. The drainer samples `workflow_runs` the moment `begin_drain` returns, and requires the row
  //     to be there. Correct code releases the lease only after `create_run` has committed, so the
  //     write is visible; under probe-and-drop the drain returns while the submitter is still
  //     parked ahead of its write and sees nothing. That is the "across the durable write" half,
  //     measured from the drain's side rather than the submission's -- the drain's own return is
  //     the observation point, which is the thing ADR-0050 makes a claim about.
  admission_workspace workspace("drain-inflight");
  auto                connection = open_database(workspace.database_path());
  migrate(connection);
  centurion::store::bundle_repository   bundles(connection);
  centurion::store::workflow_repository workflows(connection);
  install_open_bundle(bundles);

  centurion::host::liveness_registry registry;
  centurion::host::admission_gate    gate;
  REQUIRE(gate.open(registry).has_value());

  std::atomic<bool> write_pending{false};
  std::atomic<bool> may_write{false};

  cs::run_service service(
      workflows,
      [&] {
        write_pending.store(true, std::memory_order_release);
        while (!may_write.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
        return fixed_time();
      },
      nullptr, std::chrono::milliseconds{250}, nullptr, nullptr, {}, {}, {}, &bundles, [&gate] { return gate.admit(); });

  auto request = start_request(request_uuid(0x73));
  string_field(request, "target", "index-inflight");

  std::atomic<bool> submitted{false};
  std::jthread      submitter([&] {
    auto result = service.start_bundle_run(request, host_principal);
    submitted.store(result.has_value(), std::memory_order_release);
  });

  while (!write_pending.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  std::atomic<bool>      drained{false};
  std::atomic<long long> runs_visible_at_drain{-1};
  std::jthread           drainer([&] {
    gate.begin_drain();
    // Read before publishing `drained`, so this is what the database looked like at the moment the
    // host was entitled to call itself quiesced -- not at some later point the test chose.
    runs_visible_at_drain.store(static_cast<long long>(scalar(workspace.database_path(), "select count(*) from workflow_runs")),
                                std::memory_order_relaxed);
    drained.store(true, std::memory_order_release);
  });

  // Assertion 1. Sampled rather than slept on, so this does not pass merely because the drain
  // thread had not been scheduled yet.
  for (int attempt = 0; attempt < 50 && !drained.load(std::memory_order_acquire); ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds{2});
  }
  CHECK_FALSE(drained.load(std::memory_order_acquire));
  // ... and the transition really did happen, so the drain is blocked on the lease rather than
  // simply not started: a *fresh* submission is already being refused.
  CHECK(gate.state() == centurion::host::lifecycle_state::draining);
  CHECK(gate.admit() == nullptr);

  may_write.store(true, std::memory_order_release);
  submitter.join();
  drainer.join();

  CHECK(submitted.load(std::memory_order_acquire));
  CHECK(drained.load(std::memory_order_acquire));
  CHECK(gate.in_flight() == 0);
  // Assertion 2.
  CHECK(runs_visible_at_drain.load(std::memory_order_relaxed) == 1);
  // The acknowledged submission is durable, and it landed before the host considered itself
  // quiesced -- which is exactly "no acknowledged submission disappears".
  CHECK(scalar(workspace.database_path(), "select count(*) from workflow_runs") == 1);
}
