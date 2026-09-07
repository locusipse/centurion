/**
 * @file
 * @brief Verifies canonical artifact service and restart reconciliation behavior.
 *
 * The suite exercises authorization, metadata, resumable upload/download, publication, digest validation, filesystem
 * failures, request replay, and staged-state recovery across service and store boundaries.
 */
#include "artifact_service.hpp"

#include <catch2/catch_test_macros.hpp>
#include <centurion/v1/artifact.pb.h>
#include <sqlite3.h>

import centurion.crypto;
import centurion.runtime.policy;
import centurion.store;
import std;

namespace {

using centurion::service::error_code;

// Fixed canonical identities used to seed the console/run lineage.
constexpr std::string_view definition_id = "01990000-0000-7000-8000-000000000001";
constexpr std::string_view run_id        = "01990000-0000-7000-8000-000000000010";
constexpr std::string_view owner_console = "01990000-0000-7000-8000-000000000080";
constexpr std::string_view owner_entry   = "01990000-0000-7000-8000-000000000081";
constexpr std::string_view owner         = "principal:owner";
constexpr std::string_view intruder      = "principal:intruder";
// Default service-plane artifact transfer limits used by the ordinary fixture.
constexpr std::size_t   chunk_size        = 256U * 1024U;
constexpr std::uint64_t max_artifact_size = 64U * 1024U * 1024U;

auto fixed_time() -> centurion::store::timestamp {
  return centurion::store::timestamp{std::chrono::milliseconds{1000}};
}

auto default_admission_snapshots() -> std::pair<std::string, std::string> {
  const auto configuration = centurion::runtime_policy::resolve_configuration({}, {});
  REQUIRE(configuration.has_value());
  return {centurion::runtime_policy::policy_snapshot_json(*configuration),
          centurion::runtime_policy::budget_snapshot_json(*configuration)};
}

auto digest_bytes(std::string_view content) -> std::string {
  const auto  hex    = centurion::crypto::sha256_hex(content);
  const auto  nibble = [](char c) -> int { return c <= '9' ? c - '0' : c - 'a' + 10; };
  std::string raw(hex.size() / 2U, '\0');
  for (std::size_t index = 0; index < raw.size(); ++index)
    raw[index] = static_cast<char>((nibble(hex[index * 2U]) << 4) | nibble(hex[index * 2U + 1U]));
  return raw;
}

class fixture {
  std::filesystem::path _root;

public:
  // Advanceable clock so TTL-expiry and reconciliation tests can move time forward.
  std::shared_ptr<centurion::store::timestamp> clock_now_;
  centurion::store::database                   database_;
  centurion::store::workflow_repository        workflows_;
  centurion::store::console_repository         consoles_;
  centurion::store::artifact_repository        artifacts_;
  centurion::service::artifact_service         service_;

  explicit fixture(std::size_t configured_chunk_size = chunk_size, std::uint64_t configured_total_size = max_artifact_size)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-artifact-{}", std::chrono::steady_clock::now().time_since_epoch().count())),
        clock_now_(std::make_shared<centurion::store::timestamp>(fixed_time())), database_(open_database()),
        workflows_(database_), consoles_(database_), artifacts_(database_),
        service_(artifacts_, consoles_, _root / "staging", _root / "published", configured_chunk_size, configured_total_size,
                 [now = clock_now_] { return *now; }) {
    auto migrator = centurion::store::migrator::load(CENTURION_MIGRATIONS);
    REQUIRE(migrator.has_value());
    REQUIRE(migrator->run(database_).has_value());
    seed_lineage();
  }

  ~fixture() {
    database_.close();
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }

  [[nodiscard]] auto staging_object_count() const -> std::size_t {
    std::size_t     count = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(_root / "staging", ec))
      if (entry.is_regular_file())
        ++count;
    return count;
  }

  [[nodiscard]] auto staging_path(std::string_view key) const -> std::filesystem::path {
    return _root / "staging" / std::string(key);
  }

  [[nodiscard]] auto published_path(std::string_view key) const -> std::filesystem::path {
    return _root / "published" / std::string(key);
  }

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _root / "centurion.db";
  }

  void advance_clock(centurion::store::timestamp to) {
    *clock_now_ = to;
  }

  void execute_sql(std::string_view sql) {
    sqlite3* raw = nullptr;
    REQUIRE(sqlite3_open_v2(database_path().c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    char* failure = nullptr;
    INFO(sql);
    REQUIRE(sqlite3_exec(raw, std::string(sql).c_str(), nullptr, nullptr, &failure) == SQLITE_OK);
    sqlite3_free(failure);
    sqlite3_close(raw);
  }

private:
  auto open_database() -> centurion::store::database {
    std::filesystem::create_directories(_root);
    auto opened = centurion::store::database::open({.path_ = _root / "centurion.db"});
    REQUIRE(opened.has_value());
    return std::move(*opened);
  }

  void seed_lineage() {
    auto inserted = workflows_.insert_definition(centurion::store::workflow_definition{
        .id_                    = std::string(definition_id),
        .name_                  = "artifact-test",
        .version_               = 1,
        .source_                = "return true\n",
        .source_sha256_         = std::string(64, 'a'),
        .lua_version_           = "5.5",
        .engine_version_        = "1",
        .capabilities_json_     = "{}",
        .default_policy_json_   = "{}",
        .origin_                = centurion::store::workflow_origin::builtin,
        .created_by_session_id_ = std::nullopt,
        .created_at_            = fixed_time(),
    });
    REQUIRE(inserted.has_value());
    auto created = workflows_.create_run(centurion::store::new_workflow_run{
        .id_                    = std::string(run_id),
        .definition_id_         = std::string(definition_id),
        .parent_run_id_         = std::nullopt,
        .root_run_id_           = std::nullopt,
        .continued_from_run_id_ = std::nullopt,
        .history_generation_    = 0,
        .parent_command_key_    = std::nullopt,
        .input_json_            = "{}",
        .policy_snapshot_json_  = default_admission_snapshots().first,
        .budget_snapshot_json_  = default_admission_snapshots().second,
        .auto_resume_           = true,
        .event_id_              = "01990000-0000-7000-8000-0000000000f0",
        .correlation_id_        = std::string(run_id),
        .started_payload_json_  = "{}",
        .created_at_            = fixed_time(),
    });
    REQUIRE(created.has_value());
    const auto sql = std::format(R"sql(
insert into console_sessions (id, owner_principal, status, created_at, updated_at)
values ('{}', '{}', 'open', 1, 1);
insert into console_entries (id, console_session_id, sequence, kind, content_json, created_at)
values ('{}', '{}', 1, 'command_request', '{{}}', 1);
insert into console_run_links (console_session_id, run_id, source_entry_id, relationship, created_at)
values ('{}', '{}', '{}', 'workflow_command', 1);
)sql",
                                 owner_console, owner, owner_entry, owner_console, owner_console, run_id, owner_entry);
    sqlite3*   raw = nullptr;
    REQUIRE(sqlite3_open_v2((_root / "centurion.db").c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
    char* failure = nullptr;
    INFO(sql);
    REQUIRE(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, &failure) == SQLITE_OK);
    sqlite3_free(failure);
    sqlite3_close(raw);
  }
};

auto begin_request(std::string request_id, std::string_view content, std::string digest_override = {})
    -> centurion::v1::BeginArtifactUploadRequest {
  centurion::v1::BeginArtifactUploadRequest request;
  request.set_request_id(std::move(request_id));
  request.set_console_session_id(std::string(owner_console));
  request.set_run_id(std::string(run_id));
  request.set_kind(centurion::v1::ARTIFACT_KIND_BINARY);
  request.set_media_type("application/octet-stream");
  request.set_size_bytes(content.size());
  request.mutable_digest()->set_algorithm(centurion::v1::ARTIFACT_DIGEST_ALGORITHM_SHA256);
  request.mutable_digest()->set_value(digest_override.empty() ? digest_bytes(content) : std::move(digest_override));
  return request;
}

auto upload_request(std::string_view upload_id, std::uint64_t generation, std::uint64_t offset, std::string_view data)
    -> centurion::v1::UploadArtifactRequest {
  centurion::v1::UploadArtifactRequest request;
  request.set_request_id("01990000-0000-7000-8000-0000000000c1");
  request.set_console_session_id(std::string(owner_console));
  request.set_upload_id(std::string(upload_id));
  request.set_generation(generation);
  request.set_offset(offset);
  request.set_data(std::string(data));
  return request;
}

// Drive begin -> upload (chunked) -> commit and return the published artifact id.
auto publish(fixture& f, std::string request_id, std::string_view content) -> std::string {
  auto begun = f.service_.begin_artifact_upload(begin_request(std::move(request_id), content), owner);
  REQUIRE(begun.has_value());
  const auto upload_id = begun->upload().id();
  for (std::uint64_t offset = 0; offset < content.size();) {
    const auto length   = std::min<std::uint64_t>(chunk_size, content.size() - offset);
    auto       uploaded = f.service_.upload_artifact(upload_request(upload_id, 1, offset, content.substr(offset, length)), owner);
    REQUIRE(uploaded.has_value());
    offset += length;
  }
  centurion::v1::CommitArtifactUploadRequest commit;
  commit.set_request_id("01990000-0000-7000-8000-0000000000d1");
  commit.set_console_session_id(std::string(owner_console));
  commit.set_upload_id(upload_id);
  commit.set_generation(1);
  auto committed = f.service_.commit_artifact_upload(commit, owner);
  REQUIRE(committed.has_value());
  CHECK_FALSE(committed->achieved_state());
  return committed->artifact().id();
}

// Begin an upload and flush every chunk, leaving it fully staged but uncommitted.
auto stage_full(fixture& f, std::string request_id, std::string_view content) -> std::string {
  auto begun = f.service_.begin_artifact_upload(begin_request(std::move(request_id), content), owner);
  REQUIRE(begun.has_value());
  const auto upload_id = begun->upload().id();
  for (std::uint64_t offset = 0; offset < content.size();) {
    const auto length = std::min<std::uint64_t>(chunk_size, content.size() - offset);
    REQUIRE(f.service_.upload_artifact(upload_request(upload_id, 1, offset, content.substr(offset, length)), owner).has_value());
    offset += length;
  }
  return upload_id;
}

auto upload_status(fixture& f, std::string_view upload_id) -> centurion::v1::ArtifactUploadStatus {
  centurion::v1::GetArtifactUploadRequest probe;
  probe.set_console_session_id(std::string(owner_console));
  probe.set_upload_id(std::string(upload_id));
  auto got = f.service_.get_artifact_upload(probe, owner);
  REQUIRE(got.has_value());
  return got->upload().status();
}

void exec_sql(const std::filesystem::path& path, const std::string& sql) {
  sqlite3* raw = nullptr;
  REQUIRE(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
  char*      failure = nullptr;
  const auto rc      = sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, &failure);
  INFO((failure != nullptr ? failure : ""));
  CHECK(rc == SQLITE_OK);
  sqlite3_free(failure);
  sqlite3_close(raw);
}

} // namespace

TEST_CASE("artifact metadata reads are authorized without leaking existence", "[daemon][artifact][authorization]") {
  fixture    f;
  const auto content     = std::string(64, 'x');
  const auto artifact_id = publish(f, "01990000-0000-7000-8000-0000000000a1", content);

  centurion::v1::GetArtifactRequest owned;
  owned.set_console_session_id(std::string(owner_console));
  owned.set_artifact_id(artifact_id);
  auto visible = f.service_.get_artifact(owned, owner);
  REQUIRE(visible.has_value());
  CHECK(visible->artifact().size_bytes() == content.size());
  CHECK(visible->artifact().digest().value() == digest_bytes(content));

  // A foreign principal and an absent artifact must be byte-identical rejections.
  auto foreign = f.service_.get_artifact(owned, intruder);
  REQUIRE_FALSE(foreign.has_value());
  centurion::v1::GetArtifactRequest absent;
  absent.set_console_session_id(std::string(owner_console));
  absent.set_artifact_id("01990000-0000-7000-8000-0000000009ff");
  auto missing = f.service_.get_artifact(absent, owner);
  REQUIRE_FALSE(missing.has_value());
  CHECK(foreign.error().code() == error_code::not_found);
  CHECK(missing.error().code() == error_code::not_found);
  CHECK(foreign.error().message() == missing.error().message());
}

TEST_CASE("upload admission proves exact linked-run or active-console workspace authority",
          "[daemon][artifact][authorization][workspace]") {
  fixture                    f;
  constexpr std::string_view run_workspace      = "01990000-0000-7000-8000-0000000000e1";
  constexpr std::string_view selected_workspace = "01990000-0000-7000-8000-0000000000e2";
  constexpr std::string_view foreign_workspace  = "01990000-0000-7000-8000-0000000000e3";
  constexpr std::string_view selected_grant     = "01990000-0000-7000-8000-0000000000e4";
  f.execute_sql(std::format(R"sql(
insert into workspaces
  (id, run_id, kind, workspace_key, canonical_host_path, canonical_daemon_path, mount_mode, registration_mode,
   revision, checkout_policy_json, credential_refs_json, artifact_policy_json, status, created_at, updated_at)
values
  ('{}', '{}', 'worktree', 'run-workspace', '/run-workspace', '/run-workspace', 'read_write', 'host_native',
   1, '{{}}', '[]', '{{}}', 'active', 1, 1),
  ('{}', null, 'registered_root', 'selected-workspace', '/selected-workspace', '/selected-workspace', 'read_write',
   'host_native', 1, '{{}}', '[]', '{{}}', 'active', 1, 1),
  ('{}', null, 'registered_root', 'foreign-workspace', '/foreign-workspace', '/foreign-workspace', 'read_write',
   'host_native', 1, '{{}}', '[]', '{{}}', 'active', 1, 1);
insert into workspace_grants
  (id, workspace_id, principal, scopes_json, revision, status, created_at)
values ('{}', '{}', '{}', '["filesystem.workspace.read"]', 1, 'active', 1);
insert into console_session_workspaces
  (console_session_id, workspace_id, workspace_revision, workspace_grant_id, grant_revision, selected_at, updated_at)
values ('{}', '{}', 1, '{}', 1, 1, 1);
)sql",
                            run_workspace, run_id, selected_workspace, foreign_workspace, selected_grant, selected_workspace,
                            owner, owner_console, selected_workspace, selected_grant));

  const auto admit = [&](std::string request_id, std::string_view workspace_id) {
    auto request = begin_request(std::move(request_id), "x");
    request.set_workspace_id(std::string(workspace_id));
    return f.service_.begin_artifact_upload(request, owner);
  };
  CHECK(admit("01990000-0000-7000-8000-0000000000e5", run_workspace).has_value());
  CHECK(admit("01990000-0000-7000-8000-0000000000e6", selected_workspace).has_value());
  auto rejected = admit("01990000-0000-7000-8000-0000000000e7", foreign_workspace);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::not_found);
}

TEST_CASE("upload admission enforces the total artifact-size ceiling", "[daemon][artifact][validation][size]") {
  fixture f;
  auto    request = begin_request("01990000-0000-7000-8000-0000000000e8", "");
  request.set_size_bytes(max_artifact_size + 1U);
  auto rejected = f.service_.begin_artifact_upload(request, owner);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::invalid_argument);
  CHECK(f.staging_object_count() == 0U);
}

TEST_CASE("artifact service consumes the frozen configured chunk and total limits",
          "[daemon][artifact][validation][service-plane-limits]") {
  fixture f(4U, 9U);

  const auto content = std::string{"12345678"};
  auto       begun   = f.service_.begin_artifact_upload(begin_request("01990000-0000-7000-8000-0000000000e8", content), owner);
  REQUIRE(begun.has_value());
  CHECK(begun->upload().chunk_size_bytes() == 4U);

  auto over_chunk = f.service_.upload_artifact(upload_request(begun->upload().id(), 1U, 0U, "12345"), owner);
  REQUIRE_FALSE(over_chunk.has_value());
  CHECK(over_chunk.error().code() == error_code::invalid_argument);

  REQUIRE(f.service_.upload_artifact(upload_request(begun->upload().id(), 1U, 0U, "1234"), owner).has_value());
  REQUIRE(f.service_.upload_artifact(upload_request(begun->upload().id(), 1U, 4U, "5678"), owner).has_value());

  auto over_total = begin_request("01990000-0000-7000-8000-0000000000e9", "1234567890");
  auto rejected   = f.service_.begin_artifact_upload(over_total, owner);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::invalid_argument);
}

TEST_CASE("artifact boundary matrix atomically publishes text and binary objects", "[daemon][artifact][matrix][boundaries]") {
  // Keep the ceiling small enough to exercise its exact boundary without making
  // the unit suite allocate the production 64 MiB maximum.
  fixture                           f(4U, 9U);
  centurion::crypto::uuid_v7_source request_ids;

  const auto publish_declared = [&](std::string request_id, std::string_view content, centurion::v1::ArtifactKind kind,
                                    std::string_view media_type) {
    auto request = begin_request(std::move(request_id), content);
    request.set_kind(kind);
    request.set_media_type(std::string(media_type));
    auto begun = f.service_.begin_artifact_upload(request, owner);
    REQUIRE(begun.has_value());
    const auto upload_id = begun->upload().id();
    for (std::uint64_t offset = 0; offset < content.size();) {
      const auto length = std::min<std::uint64_t>(begun->upload().chunk_size_bytes(), content.size() - offset);
      REQUIRE(
          f.service_.upload_artifact(upload_request(upload_id, 1U, offset, content.substr(offset, length)), owner).has_value());
      offset += length;
    }
    centurion::v1::CommitArtifactUploadRequest commit;
    commit.set_request_id(request_ids());
    commit.set_console_session_id(std::string(owner_console));
    commit.set_upload_id(upload_id);
    commit.set_generation(1U);
    auto committed = f.service_.commit_artifact_upload(commit, owner);
    REQUIRE(committed.has_value());
    CHECK(committed->artifact().size_bytes() == content.size());
    CHECK(committed->artifact().digest().value() == digest_bytes(content));
    CHECK(f.staging_object_count() == 0U);
    return committed->artifact();
  };

  // Zero-byte text has no chunks to write but still requires digest-verified,
  // atomic publication rather than a visible staging record.
  const auto zero = publish_declared("01990000-0000-7000-8000-0000000000f2", "", centurion::v1::ARTIFACT_KIND_TEXT,
                                     "text/plain; charset=utf-8");
  CHECK(zero.kind() == centurion::v1::ARTIFACT_KIND_TEXT);
  CHECK(zero.media_type() == "text/plain; charset=utf-8");

  const std::string binary{"\x00\xff\x01", 3U};
  const auto        one = publish_declared("01990000-0000-7000-8000-0000000000f3", binary, centurion::v1::ARTIFACT_KIND_BINARY,
                                           "application/octet-stream");
  CHECK(one.kind() == centurion::v1::ARTIFACT_KIND_BINARY);

  // Exact chunk and exact total ceilings must be accepted, not treated as an
  // off-by-one overflow. The latter also crosses an unaligned final chunk.
  publish_declared("01990000-0000-7000-8000-0000000000f4", "1234", centurion::v1::ARTIFACT_KIND_TEXT, "text/plain");
  publish_declared("01990000-0000-7000-8000-0000000000f5", "123456789", centurion::v1::ARTIFACT_KIND_BINARY,
                   "application/octet-stream");
}

TEST_CASE("cancelled download exposes no partial terminal projection and resumes exactly",
          "[daemon][artifact][download][cancel]") {
  fixture    f;
  const auto content     = std::string(chunk_size, 'a') + std::string(17U, 'b');
  const auto artifact_id = publish(f, "01990000-0000-7000-8000-0000000000f6", content);

  centurion::v1::DownloadArtifactRequest request;
  request.set_console_session_id(std::string(owner_console));
  request.set_artifact_id(artifact_id);
  std::stop_source                                     stop;
  std::vector<centurion::v1::DownloadArtifactResponse> interrupted;
  auto                                                 cancelled = f.service_.download_artifact(
      request,
      [&](const centurion::v1::DownloadArtifactResponse& frame) {
        interrupted.push_back(frame);
        stop.request_stop();
        return true;
      },
      stop.get_token(), owner);
  REQUIRE(cancelled.has_value());
  REQUIRE(interrupted.size() == 1U);
  CHECK(interrupted.front().has_chunk());
  CHECK_FALSE(interrupted.front().has_complete());

  // Cancellation is read-only: a fresh request resumes at the last complete
  // chunk boundary and emits verified terminal evidence.
  request.set_offset(chunk_size);
  std::vector<centurion::v1::DownloadArtifactResponse> resumed;
  REQUIRE(f.service_
              .download_artifact(
                  request,
                  [&](const centurion::v1::DownloadArtifactResponse& frame) {
                    resumed.push_back(frame);
                    return true;
                  },
                  std::stop_token{}, owner)
              .has_value());
  REQUIRE(resumed.size() == 2U);
  CHECK(resumed.front().chunk().data() == content.substr(chunk_size));
  REQUIRE(resumed.back().has_complete());
  CHECK(resumed.back().complete().digest().value() == digest_bytes(content));
}

TEST_CASE("foreign artifact mutation and upload inspection do not reveal staging state",
          "[daemon][artifact][authorization][non-leaking]") {
  fixture f;
  auto    begun = f.service_.begin_artifact_upload(begin_request("01990000-0000-7000-8000-0000000000f7", "secret"), owner);
  REQUIRE(begun.has_value());

  centurion::v1::GetArtifactUploadRequest upload;
  upload.set_console_session_id(std::string(owner_console));
  upload.set_upload_id(begun->upload().id());
  auto foreign = f.service_.get_artifact_upload(upload, intruder);
  REQUIRE_FALSE(foreign.has_value());
  upload.set_upload_id("01990000-0000-7000-8000-0000000009fe");
  auto absent = f.service_.get_artifact_upload(upload, owner);
  REQUIRE_FALSE(absent.has_value());
  CHECK(foreign.error().code() == error_code::not_found);
  CHECK(foreign.error().message() == absent.error().message());

  auto mutation = upload_request(begun->upload().id(), 1U, 0U, "secret");
  auto rejected = f.service_.upload_artifact(mutation, intruder);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::not_found);
  CHECK(f.staging_object_count() == 1U);
  CHECK(upload_status(f, begun->upload().id()) == centurion::v1::ARTIFACT_UPLOAD_STATUS_STAGING);
}

TEST_CASE("artifact upload commits with digest verification and reports the committed offset",
          "[daemon][artifact][upload][commit]") {
  fixture    f;
  const auto content = std::string(chunk_size, 'a') + std::string(chunk_size, 'b');

  auto begun = f.service_.begin_artifact_upload(begin_request("01990000-0000-7000-8000-0000000000a2", content), owner);
  REQUIRE(begun.has_value());
  CHECK_FALSE(begun->replayed());
  const auto upload_id = begun->upload().id();
  CHECK(begun->upload().committed_offset() == 0U);
  CHECK(f.staging_object_count() == 1U);

  auto first = f.service_.upload_artifact(upload_request(upload_id, 1, 0, content.substr(0, chunk_size)), owner);
  REQUIRE(first.has_value());
  CHECK(first->upload().committed_offset() == chunk_size);

  // GetArtifactUpload reports the last committed offset.
  centurion::v1::GetArtifactUploadRequest probe;
  probe.set_console_session_id(std::string(owner_console));
  probe.set_upload_id(upload_id);
  auto progress = f.service_.get_artifact_upload(probe, owner);
  REQUIRE(progress.has_value());
  CHECK(progress->upload().committed_offset() == chunk_size);

  auto second = f.service_.upload_artifact(upload_request(upload_id, 1, chunk_size, content.substr(chunk_size)), owner);
  REQUIRE(second.has_value());
  CHECK(second->upload().committed_offset() == content.size());

  centurion::v1::CommitArtifactUploadRequest commit;
  commit.set_request_id("01990000-0000-7000-8000-0000000000d2");
  commit.set_console_session_id(std::string(owner_console));
  commit.set_upload_id(upload_id);
  commit.set_generation(1);
  auto committed = f.service_.commit_artifact_upload(commit, owner);
  REQUIRE(committed.has_value());
  CHECK(committed->artifact().size_bytes() == content.size());
  CHECK(committed->artifact().digest().value() == digest_bytes(content));
  CHECK(f.staging_object_count() == 0U);

  // A repeated commit is achieved-state idempotent and yields the same artifact.
  auto again = f.service_.commit_artifact_upload(commit, owner);
  REQUIRE(again.has_value());
  CHECK(again->achieved_state());
  CHECK(again->artifact().id() == committed->artifact().id());
}

TEST_CASE("begin replay returns the original staging result", "[daemon][artifact][ledger][replay]") {
  fixture    f;
  const auto content = std::string(32, 'q');
  auto       request = begin_request("01990000-0000-7000-8000-0000000000a3", content);

  auto first = f.service_.begin_artifact_upload(request, owner);
  REQUIRE(first.has_value());
  CHECK_FALSE(first->replayed());
  auto second = f.service_.begin_artifact_upload(request, owner);
  REQUIRE(second.has_value());
  CHECK(second->replayed());
  CHECK(second->upload().id() == first->upload().id());
  CHECK(f.staging_object_count() == 1U);

  // Reusing the request_id for a different declaration is a conflict.
  request.set_size_bytes(content.size() + 1U);
  auto conflict = f.service_.begin_artifact_upload(request, owner);
  REQUIRE_FALSE(conflict.has_value());
  CHECK(conflict.error().code() == error_code::conflict);
}

TEST_CASE("commit fails closed on a digest mismatch", "[daemon][artifact][commit][digest]") {
  fixture    f;
  const auto content = std::string(48, 'z');
  // Declare a digest for different content; the staged bytes will not verify.
  auto begun = f.service_.begin_artifact_upload(
      begin_request("01990000-0000-7000-8000-0000000000a4", content, digest_bytes("other")), owner);
  REQUIRE(begun.has_value());
  const auto upload_id = begun->upload().id();
  auto       uploaded  = f.service_.upload_artifact(upload_request(upload_id, 1, 0, content), owner);
  REQUIRE(uploaded.has_value());

  centurion::v1::CommitArtifactUploadRequest commit;
  commit.set_request_id("01990000-0000-7000-8000-0000000000d3");
  commit.set_console_session_id(std::string(owner_console));
  commit.set_upload_id(upload_id);
  commit.set_generation(1);
  auto committed = f.service_.commit_artifact_upload(commit, owner);
  REQUIRE_FALSE(committed.has_value());
  CHECK(committed.error().code() == error_code::failed_precondition);
  // No artifact was published; the staged object survives for a later abort.
  CHECK(f.staging_object_count() == 1U);
}

TEST_CASE("out-of-order and overrunning chunks are rejected", "[daemon][artifact][upload][validation]") {
  fixture    f;
  const auto content = std::string(chunk_size + 32U, 'c');
  auto       begun   = f.service_.begin_artifact_upload(begin_request("01990000-0000-7000-8000-0000000000a5", content), owner);
  REQUIRE(begun.has_value());
  const auto upload_id = begun->upload().id();

  // An offset ahead of the committed offset is out of order.
  auto ahead = f.service_.upload_artifact(upload_request(upload_id, 1, 16, content.substr(0, chunk_size)), owner);
  REQUIRE_FALSE(ahead.has_value());
  CHECK(ahead.error().code() == error_code::invalid_argument);

  // A stale generation is fenced.
  auto stale = f.service_.upload_artifact(upload_request(upload_id, 5, 0, content.substr(0, chunk_size)), owner);
  REQUIRE_FALSE(stale.has_value());
  CHECK(stale.error().code() == error_code::failed_precondition);

  // A first chunk overrunning the fixed chunk size is rejected.
  auto overrun = f.service_.upload_artifact(upload_request(upload_id, 1, 0, std::string(chunk_size + 1U, 'c')), owner);
  REQUIRE_FALSE(overrun.has_value());
  CHECK(overrun.error().code() == error_code::invalid_argument);
  CHECK(begun->upload().committed_offset() == 0U);
}

TEST_CASE("artifact upload rejects offset arithmetic overflow", "[daemon][artifact][upload][validation]") {
  fixture f;
  auto    begun = f.service_.begin_artifact_upload(begin_request("01990000-0000-7000-8000-0000000000e9", "x"), owner);
  REQUIRE(begun.has_value());
  auto overflow = upload_request(begun->upload().id(), 1, std::numeric_limits<std::uint64_t>::max(), "x");
  auto rejected = f.service_.upload_artifact(overflow, owner);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::invalid_argument);
}

TEST_CASE("mutating artifact operations require canonical request identities", "[daemon][artifact][validation][request-id]") {
  fixture f;
  auto    begun = f.service_.begin_artifact_upload(begin_request("01990000-0000-7000-8000-0000000000ea", "x"), owner);
  REQUIRE(begun.has_value());

  auto upload = upload_request(begun->upload().id(), 1, 0, "x");
  upload.set_request_id("not-a-uuid");
  auto upload_rejected = f.service_.upload_artifact(upload, owner);
  REQUIRE_FALSE(upload_rejected.has_value());
  CHECK(upload_rejected.error().code() == error_code::invalid_argument);

  centurion::v1::CommitArtifactUploadRequest commit;
  commit.set_request_id("not-a-uuid");
  commit.set_console_session_id(std::string(owner_console));
  commit.set_upload_id(begun->upload().id());
  commit.set_generation(1);
  auto commit_rejected = f.service_.commit_artifact_upload(commit, owner);
  REQUIRE_FALSE(commit_rejected.has_value());
  CHECK(commit_rejected.error().code() == error_code::invalid_argument);

  centurion::v1::AbortArtifactUploadRequest abort;
  abort.set_request_id("not-a-uuid");
  abort.set_console_session_id(std::string(owner_console));
  abort.set_upload_id(begun->upload().id());
  abort.set_generation(1);
  auto abort_rejected = f.service_.abort_artifact_upload(abort, owner);
  REQUIRE_FALSE(abort_rejected.has_value());
  CHECK(abort_rejected.error().code() == error_code::invalid_argument);
}

TEST_CASE("abort removes the temp object and is idempotent", "[daemon][artifact][abort]") {
  fixture    f;
  const auto content = std::string(chunk_size, 'm') + std::string(16, 'n');
  auto       begun   = f.service_.begin_artifact_upload(begin_request("01990000-0000-7000-8000-0000000000a6", content), owner);
  REQUIRE(begun.has_value());
  const auto upload_id = begun->upload().id();
  REQUIRE(f.service_.upload_artifact(upload_request(upload_id, 1, 0, content.substr(0, chunk_size)), owner).has_value());
  CHECK(f.staging_object_count() == 1U);

  centurion::v1::AbortArtifactUploadRequest abort;
  abort.set_request_id("01990000-0000-7000-8000-0000000000d4");
  abort.set_console_session_id(std::string(owner_console));
  abort.set_upload_id(upload_id);
  abort.set_generation(1);
  auto aborted = f.service_.abort_artifact_upload(abort, owner);
  REQUIRE(aborted.has_value());
  CHECK(aborted->upload().status() == centurion::v1::ARTIFACT_UPLOAD_STATUS_ABORTED);
  CHECK_FALSE(aborted->achieved_state());
  CHECK(f.staging_object_count() == 0U);

  auto again = f.service_.abort_artifact_upload(abort, owner);
  REQUIRE(again.has_value());
  CHECK(again->achieved_state());
}

TEST_CASE("download streams bounded chunks and resumes from an aligned offset", "[daemon][artifact][download]") {
  fixture    f;
  const auto content     = std::string(chunk_size, 'p') + std::string(chunk_size, 'r');
  const auto artifact_id = publish(f, "01990000-0000-7000-8000-0000000000a7", content);

  const auto collect = [&](std::uint64_t offset) {
    centurion::v1::DownloadArtifactRequest request;
    request.set_console_session_id(std::string(owner_console));
    request.set_artifact_id(artifact_id);
    request.set_offset(offset);
    std::vector<centurion::v1::DownloadArtifactResponse> frames;
    auto                                                 result = f.service_.download_artifact(
        request,
        [&](const centurion::v1::DownloadArtifactResponse& frame) {
          frames.push_back(frame);
          return true;
        },
        std::stop_token{}, owner);
    REQUIRE(result.has_value());
    return frames;
  };

  auto full = collect(0);
  REQUIRE(full.size() == 3U); // two content chunks + terminal completion
  CHECK(full[0].chunk().offset() == 0U);
  CHECK(full[0].chunk().data().size() == chunk_size);
  CHECK(full[1].chunk().offset() == chunk_size);
  REQUIRE(full[2].has_complete());
  CHECK(full[2].complete().total_size_bytes() == content.size());
  CHECK(full[2].complete().digest().value() == digest_bytes(content));

  // Resume from an aligned offset yields only the trailing chunk and completion.
  auto resumed = collect(chunk_size);
  REQUIRE(resumed.size() == 2U);
  CHECK(resumed[0].chunk().offset() == chunk_size);
  CHECK(resumed[0].chunk().data() == content.substr(chunk_size));
  REQUIRE(resumed[1].has_complete());

  // An unaligned offset is rejected.
  centurion::v1::DownloadArtifactRequest bad;
  bad.set_console_session_id(std::string(owner_console));
  bad.set_artifact_id(artifact_id);
  bad.set_offset(7);
  auto rejected = f.service_.download_artifact(
      bad, [](const centurion::v1::DownloadArtifactResponse&) { return true; }, std::stop_token{}, owner);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::invalid_argument);
}

TEST_CASE("download sink refusal is a resumable resource exhaustion", "[daemon][artifact][download][backpressure]") {
  fixture                                f;
  const auto                             artifact_id = publish(f, "01990000-0000-7000-8000-0000000000eb", "content");
  centurion::v1::DownloadArtifactRequest request;
  request.set_console_session_id(std::string(owner_console));
  request.set_artifact_id(artifact_id);

  auto chunk_refused = f.service_.download_artifact(
      request, [](const centurion::v1::DownloadArtifactResponse&) { return false; }, std::stop_token{}, owner);
  REQUIRE_FALSE(chunk_refused.has_value());
  CHECK(chunk_refused.error().code() == error_code::resource_exhausted);

  auto terminal_refused = f.service_.download_artifact(
      request, [](const centurion::v1::DownloadArtifactResponse& frame) { return frame.has_chunk(); }, std::stop_token{}, owner);
  REQUIRE_FALSE(terminal_refused.has_value());
  CHECK(terminal_refused.error().code() == error_code::resource_exhausted);
}

TEST_CASE("download seeks each chunk instead of slurping the whole object into memory", "[daemon][artifact][download][memory]") {
  fixture f;
  // A multi-chunk artifact with a partial final chunk: streaming it must never
  // materialize more than one chunk at a time, so resident memory is O(chunk_size)
  // rather than O(total size). We prove the seeked/chunked contract behaviorally --
  // every delivered frame is bounded by the fixed chunk size, the reassembled bytes
  // are identical to the source, and the terminal digest still binds the whole object.
  const auto content =
      std::string(chunk_size, 'a') + std::string(chunk_size, 'b') + std::string(chunk_size, 'c') + std::string(123, 'd');
  const auto artifact_id = publish(f, "01990000-0000-7000-8000-0000000000d2", content);

  centurion::v1::DownloadArtifactRequest request;
  request.set_console_session_id(std::string(owner_console));
  request.set_artifact_id(artifact_id);
  request.set_offset(0);
  std::vector<centurion::v1::DownloadArtifactResponse> frames;
  auto                                                 result = f.service_.download_artifact(
      request,
      [&](const centurion::v1::DownloadArtifactResponse& frame) {
        frames.push_back(frame);
        return true;
      },
      std::stop_token{}, owner);
  REQUIRE(result.has_value());

  // Four content chunks (three full + one partial) plus the terminal completion.
  REQUIRE(frames.size() == 5U);
  std::string   reassembled;
  std::uint64_t expected_offset = 0;
  for (std::size_t index = 0; index + 1U < frames.size(); ++index) {
    REQUIRE(frames[index].has_chunk());
    CHECK(frames[index].chunk().offset() == expected_offset);
    CHECK(frames[index].chunk().data().size() <= chunk_size); // bounded by the fixed chunk size
    reassembled += frames[index].chunk().data();
    expected_offset += frames[index].chunk().data().size();
  }
  CHECK(reassembled == content); // byte-identical to the pre-change slurped delivery
  REQUIRE(frames.back().has_complete());
  CHECK(frames.back().complete().total_size_bytes() == content.size());
  CHECK(frames.back().complete().digest().value() == digest_bytes(content)); // terminal digest preserved

  // Resuming from an aligned interior offset seeks straight to that chunk.
  std::vector<centurion::v1::DownloadArtifactResponse> tail;
  request.set_offset(chunk_size * 2U);
  REQUIRE(f.service_
              .download_artifact(
                  request,
                  [&](const centurion::v1::DownloadArtifactResponse& frame) {
                    tail.push_back(frame);
                    return true;
                  },
                  std::stop_token{}, owner)
              .has_value());
  REQUIRE(tail.size() == 3U); // third full chunk + partial chunk + completion
  CHECK(tail[0].chunk().offset() == chunk_size * 2U);
  CHECK(tail[0].chunk().data() == content.substr(chunk_size * 2U, chunk_size));
}

TEST_CASE("a commit stranded committing by a rename failure is recovered in-session on retry",
          "[daemon][artifact][commit][reconcile][in-session]") {
  fixture    f;
  const auto content   = std::string(chunk_size, 'a') + std::string(64, 'b');
  const auto upload_id = stage_full(f, "01990000-0000-7000-8000-0000000000d3", content);

  centurion::v1::CommitArtifactUploadRequest commit;
  commit.set_request_id("01990000-0000-7000-8000-0000000000d5");
  commit.set_console_session_id(std::string(owner_console));
  commit.set_upload_id(upload_id);
  commit.set_generation(1);

  // Inject a transient rename failure: with the published root absent, the atomic
  // rename after begin_committing fails, durably stranding the row in `committing`
  // exactly as a transient EIO/EXDEV would (the row is data-safe but, before this
  // fix, invisible until the next daemon startup reconcile).
  const auto published_root = f.published_path("seed").parent_path();
  std::filesystem::remove_all(published_root);
  auto failed = f.service_.commit_artifact_upload(commit, owner);
  REQUIRE_FALSE(failed.has_value());
  CHECK(failed.error().code() == error_code::internal);
  CHECK(upload_status(f, upload_id) == centurion::v1::ARTIFACT_UPLOAD_STATUS_COMMITTING);

  // The transient condition clears; a retry re-drives the SAME reconcile core and
  // completes the publication within the running daemon, without any restart.
  std::filesystem::create_directories(published_root);
  auto recovered = f.service_.commit_artifact_upload(commit, owner);
  REQUIRE(recovered.has_value());
  CHECK(recovered->achieved_state()); // recovered through reconciliation, not a fresh publish
  CHECK(recovered->artifact().size_bytes() == content.size());
  CHECK(recovered->artifact().digest().value() == digest_bytes(content));
  CHECK(upload_status(f, upload_id) == centurion::v1::ARTIFACT_UPLOAD_STATUS_COMMITTED);
  CHECK(f.staging_object_count() == 0U);

  // The recovered artifact is readable and byte-identical to a normal publication.
  centurion::v1::GetArtifactRequest get;
  get.set_console_session_id(std::string(owner_console));
  get.set_artifact_id(recovered->artifact().id());
  auto artifact = f.service_.get_artifact(get, owner);
  REQUIRE(artifact.has_value());
  CHECK(artifact->artifact().digest().value() == digest_bytes(content));
  CHECK(std::filesystem::exists(f.published_path(recovered->artifact().id())));
}

TEST_CASE("upload resumes exactly at the committed offset after a reconnect", "[daemon][artifact][upload][resume]") {
  fixture    f;
  const auto content = std::string(chunk_size, 'a') + std::string(chunk_size, 'b') + std::string(64, 'c');
  auto       begun   = f.service_.begin_artifact_upload(begin_request("01990000-0000-7000-8000-0000000000b1", content), owner);
  REQUIRE(begun.has_value());
  const auto upload_id = begun->upload().id();

  // Flush the first chunk; the durable committed offset advances to one chunk.
  REQUIRE(f.service_.upload_artifact(upload_request(upload_id, 1, 0, content.substr(0, chunk_size)), owner).has_value());

  // Simulate a reconnect: the client reads the committed offset and re-declares.
  centurion::v1::GetArtifactUploadRequest probe;
  probe.set_console_session_id(std::string(owner_console));
  probe.set_upload_id(upload_id);
  auto progress = f.service_.get_artifact_upload(probe, owner);
  REQUIRE(progress.has_value());
  REQUIRE(progress->upload().committed_offset() == chunk_size);

  // Re-sending an already-committed chunk is acknowledged as a replay and never
  // rewrites bytes nor advances the durable offset.
  auto replay = f.service_.upload_artifact(upload_request(upload_id, 1, 0, content.substr(0, chunk_size)), owner);
  REQUIRE(replay.has_value());
  CHECK(replay->replayed());
  CHECK(replay->upload().committed_offset() == chunk_size);

  // A chunk that would skip past the committed offset (leaving a gap) is rejected.
  auto gap = f.service_.upload_artifact(upload_request(upload_id, 1, chunk_size * 2, content.substr(chunk_size * 2)), owner);
  REQUIRE_FALSE(gap.has_value());
  CHECK(gap.error().code() == error_code::invalid_argument);

  // Resuming exactly at the committed offset continues gap-free to completion.
  REQUIRE(f.service_.upload_artifact(upload_request(upload_id, 1, chunk_size, content.substr(chunk_size, chunk_size)), owner)
              .has_value());
  auto tail = f.service_.upload_artifact(upload_request(upload_id, 1, chunk_size * 2, content.substr(chunk_size * 2)), owner);
  REQUIRE(tail.has_value());
  CHECK(tail->upload().committed_offset() == content.size());

  // The commit verifies the digest, proving no byte was double-written or skipped.
  centurion::v1::CommitArtifactUploadRequest commit;
  commit.set_request_id("01990000-0000-7000-8000-0000000000d6");
  commit.set_console_session_id(std::string(owner_console));
  commit.set_upload_id(upload_id);
  commit.set_generation(1);
  auto committed = f.service_.commit_artifact_upload(commit, owner);
  REQUIRE(committed.has_value());
  CHECK(committed->artifact().digest().value() == digest_bytes(content));
}

TEST_CASE("reconciliation truncates uncommitted trailing staging bytes", "[daemon][artifact][reconcile][truncate]") {
  fixture    f;
  const auto content   = std::string(chunk_size, 'a');
  const auto upload_id = stage_full(f, "01990000-0000-7000-8000-0000000000b2", content);

  // Simulate a crash that flushed extra trailing bytes to disk whose durable
  // offset advance never committed.
  {
    std::ofstream out(f.staging_path(upload_id), std::ios::binary | std::ios::app);
    out << std::string(128, 'x');
  }
  REQUIRE(std::filesystem::file_size(f.staging_path(upload_id)) == content.size() + 128U);

  auto reconciled = f.service_.reconcile_pending_uploads();
  REQUIRE(reconciled.has_value());
  CHECK(reconciled->scanned_ == 1U);
  CHECK(reconciled->truncated_ == 1U);
  CHECK(reconciled->failed_closed_ == 0U);
  CHECK(std::filesystem::file_size(f.staging_path(upload_id)) == content.size());

  // The upload remains staging and resumable; a second pass is a consistent no-op.
  CHECK(upload_status(f, upload_id) == centurion::v1::ARTIFACT_UPLOAD_STATUS_STAGING);
  auto again = f.service_.reconcile_pending_uploads();
  REQUIRE(again.has_value());
  CHECK(again->consistent_ == 1U);
  CHECK(again->truncated_ == 0U);
}

TEST_CASE("reconciliation fails closed on missing, short, or symlinked staging", "[daemon][artifact][reconcile][fail-closed]") {
  const auto content = std::string(chunk_size, 'a');

  SECTION("a missing staging object fails closed") {
    fixture    f;
    const auto upload_id = stage_full(f, "01990000-0000-7000-8000-0000000000b3", content);
    std::filesystem::remove(f.staging_path(upload_id));
    auto reconciled = f.service_.reconcile_pending_uploads();
    REQUIRE(reconciled.has_value());
    CHECK(reconciled->failed_closed_ == 1U);
    CHECK(upload_status(f, upload_id) == centurion::v1::ARTIFACT_UPLOAD_STATUS_FAILED);
  }

  SECTION("a short staging object fails closed") {
    fixture    f;
    const auto upload_id = stage_full(f, "01990000-0000-7000-8000-0000000000b4", content);
    std::filesystem::resize_file(f.staging_path(upload_id), content.size() - 16U);
    auto reconciled = f.service_.reconcile_pending_uploads();
    REQUIRE(reconciled.has_value());
    CHECK(reconciled->failed_closed_ == 1U);
    CHECK(upload_status(f, upload_id) == centurion::v1::ARTIFACT_UPLOAD_STATUS_FAILED);
  }

  SECTION("a symlinked staging object fails closed") {
    fixture    f;
    const auto upload_id = stage_full(f, "01990000-0000-7000-8000-0000000000b5", content);
    const auto path      = f.staging_path(upload_id);
    std::filesystem::remove(path);
    std::filesystem::create_symlink(f.database_path(), path);
    auto reconciled = f.service_.reconcile_pending_uploads();
    REQUIRE(reconciled.has_value());
    CHECK(reconciled->failed_closed_ == 1U);
    CHECK(upload_status(f, upload_id) == centurion::v1::ARTIFACT_UPLOAD_STATUS_FAILED);
  }
}

TEST_CASE("reconciliation completes a publication whose rename already occurred",
          "[daemon][artifact][reconcile][crash-after-rename]") {
  fixture    f;
  const auto content   = std::string(chunk_size, 'a') + std::string(32, 'b');
  const auto upload_id = stage_full(f, "01990000-0000-7000-8000-0000000000b6", content);

  // Reach the committing state exactly as commit does, recording the rename target.
  centurion::crypto::uuid_v7_source ids;
  const auto                        artifact_id = ids();
  REQUIRE(f.artifacts_.begin_committing(upload_id, 1, artifact_id, fixed_time()).has_value());

  // Simulate a crash AFTER the out-of-transaction rename but BEFORE publication.
  std::filesystem::rename(f.staging_path(upload_id), f.published_path(artifact_id));

  auto reconciled = f.service_.reconcile_pending_uploads();
  REQUIRE(reconciled.has_value());
  CHECK(reconciled->published_ == 1U);
  CHECK(reconciled->failed_closed_ == 0U);

  // The artifact is now published, readable, and digest-verified; staging is clear.
  centurion::v1::GetArtifactRequest get;
  get.set_console_session_id(std::string(owner_console));
  get.set_artifact_id(artifact_id);
  auto artifact = f.service_.get_artifact(get, owner);
  REQUIRE(artifact.has_value());
  CHECK(artifact->artifact().size_bytes() == content.size());
  CHECK(artifact->artifact().digest().value() == digest_bytes(content));
  CHECK(f.staging_object_count() == 0U);
  CHECK(upload_status(f, upload_id) == centurion::v1::ARTIFACT_UPLOAD_STATUS_COMMITTED);
}

TEST_CASE("reconciliation of a committing upload finishes a rename that had not occurred and fails closed without evidence",
          "[daemon][artifact][reconcile][committing]") {
  const auto content = std::string(chunk_size, 'a') + std::string(48, 'b');

  SECTION("the fully staged object still present is renamed and published") {
    fixture                           f;
    const auto                        upload_id = stage_full(f, "01990000-0000-7000-8000-0000000000c2", content);
    centurion::crypto::uuid_v7_source ids;
    const auto                        artifact_id = ids();
    REQUIRE(f.artifacts_.begin_committing(upload_id, 1, artifact_id, fixed_time()).has_value());
    // No rename performed: the fully staged temp object is still present.
    auto reconciled = f.service_.reconcile_pending_uploads();
    REQUIRE(reconciled.has_value());
    CHECK(reconciled->published_ == 1U);
    CHECK(std::filesystem::exists(f.published_path(artifact_id)));
    CHECK(f.staging_object_count() == 0U);
    CHECK(upload_status(f, upload_id) == centurion::v1::ARTIFACT_UPLOAD_STATUS_COMMITTED);
  }

  SECTION("a committing upload with neither object present fails closed") {
    fixture                           f;
    const auto                        upload_id = stage_full(f, "01990000-0000-7000-8000-0000000000c3", content);
    centurion::crypto::uuid_v7_source ids;
    REQUIRE(f.artifacts_.begin_committing(upload_id, 1, ids(), fixed_time()).has_value());
    std::filesystem::remove(f.staging_path(upload_id)); // no published object exists either
    auto reconciled = f.service_.reconcile_pending_uploads();
    REQUIRE(reconciled.has_value());
    CHECK(reconciled->failed_closed_ == 1U);
    CHECK(reconciled->published_ == 0U);
    CHECK(upload_status(f, upload_id) == centurion::v1::ARTIFACT_UPLOAD_STATUS_FAILED);
  }
}

TEST_CASE("expiry sweep removes an expired staging temp under a generation fence", "[daemon][artifact][expiry]") {
  fixture    f;
  const auto content   = std::string(chunk_size, 'a');
  const auto upload_id = stage_full(f, "01990000-0000-7000-8000-0000000000b7", content);
  CHECK(f.staging_object_count() == 1U);

  // Before the bounded TTL elapses nothing is swept.
  auto early = f.service_.sweep_expired_staging();
  REQUIRE(early.has_value());
  CHECK(*early == 0U);
  CHECK(f.staging_object_count() == 1U);

  // Advance past the 24h staging TTL: the upload is fenced expired and cleaned up.
  f.advance_clock(fixed_time() + std::chrono::hours{25});
  auto swept = f.service_.sweep_expired_staging();
  REQUIRE(swept.has_value());
  CHECK(*swept == 1U);
  CHECK(f.staging_object_count() == 0U);
  CHECK(upload_status(f, upload_id) == centurion::v1::ARTIFACT_UPLOAD_STATUS_EXPIRED);

  // A second sweep is idempotent.
  auto again = f.service_.sweep_expired_staging();
  REQUIRE(again.has_value());
  CHECK(*again == 0U);
}

TEST_CASE("expiry never sweeps a committing upload the generation fence protects", "[daemon][artifact][expiry][fence]") {
  fixture    f;
  const auto content   = std::string(chunk_size, 'a');
  const auto upload_id = stage_full(f, "01990000-0000-7000-8000-0000000000b8", content);

  // A concurrent commit advanced this row to `committing` before the sweep runs.
  centurion::crypto::uuid_v7_source ids;
  REQUIRE(f.artifacts_.begin_committing(upload_id, 1, ids(), fixed_time()).has_value());

  // Even past the TTL, the sweep's status/generation fence never touches it, so it
  // cannot race the live publication.
  f.advance_clock(fixed_time() + std::chrono::hours{25});
  auto swept = f.service_.sweep_expired_staging();
  REQUIRE(swept.has_value());
  CHECK(*swept == 0U);
  CHECK(f.staging_object_count() == 1U);
  CHECK(upload_status(f, upload_id) == centurion::v1::ARTIFACT_UPLOAD_STATUS_COMMITTING);
}

TEST_CASE("reconciliation and expiry never delete a published or audit-held artifact",
          "[daemon][artifact][retention][audit-hold]") {
  fixture    f;
  const auto content     = std::string(chunk_size, 'p');
  const auto artifact_id = publish(f, "01990000-0000-7000-8000-0000000000ba", content);

  // Place the published artifact on audit hold with an already-elapsed retention.
  exec_sql(f.database_path(),
           std::format("update artifacts set audit_hold = 1, retention_expires_at = 1 where id = '{}';", artifact_id));
  f.advance_clock(fixed_time() + std::chrono::hours{999});

  // The committed upload is terminal, so it is neither scanned nor swept, and the
  // published object is never touched by staging cleanup.
  auto reconciled = f.service_.reconcile_pending_uploads();
  REQUIRE(reconciled.has_value());
  CHECK(reconciled->scanned_ == 0U);
  auto swept = f.service_.sweep_expired_staging();
  REQUIRE(swept.has_value());
  CHECK(*swept == 0U);

  centurion::v1::GetArtifactRequest get;
  get.set_console_session_id(std::string(owner_console));
  get.set_artifact_id(artifact_id);
  auto artifact = f.service_.get_artifact(get, owner);
  REQUIRE(artifact.has_value());
  CHECK(artifact->artifact().audit_hold());
  CHECK(std::filesystem::exists(f.published_path(artifact_id)));
}
