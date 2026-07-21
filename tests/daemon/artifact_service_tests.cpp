#include "artifact_service.hpp"

#include <catch2/catch_test_macros.hpp>
#include <centurion/v1/artifact.pb.h>
#include <sqlite3.h>

import centurion.crypto;
import centurion.store;
import std;

namespace {

using centurion::service::error_code;

// Fixed canonical identities used to seed the console/run lineage.
constexpr std::string_view definition_id  = "01990000-0000-7000-8000-000000000001";
constexpr std::string_view run_id         = "01990000-0000-7000-8000-000000000010";
constexpr std::string_view owner_console  = "01990000-0000-7000-8000-000000000080";
constexpr std::string_view owner_entry    = "01990000-0000-7000-8000-000000000081";
constexpr std::string_view owner          = "principal:owner";
constexpr std::string_view intruder       = "principal:intruder";
// The service's fixed transfer chunk size (mirrors artifact_service.cpp).
constexpr std::size_t       chunk_size    = 256U * 1024U;

auto fixed_time() -> centurion::store::timestamp {
  return centurion::store::timestamp{std::chrono::milliseconds{1000}};
}

auto digest_bytes(std::string_view content) -> std::string {
  const auto hex    = centurion::crypto::sha256_hex(content);
  const auto nibble = [](char c) -> int { return c <= '9' ? c - '0' : c - 'a' + 10; };
  std::string raw(hex.size() / 2U, '\0');
  for (std::size_t index = 0; index < raw.size(); ++index)
    raw[index] = static_cast<char>((nibble(hex[index * 2U]) << 4) | nibble(hex[index * 2U + 1U]));
  return raw;
}

class fixture {
  std::filesystem::path _root;

public:
  centurion::store::database             database_;
  centurion::store::workflow_repository  workflows_;
  centurion::store::console_repository   consoles_;
  centurion::store::artifact_repository  artifacts_;
  centurion::service::artifact_service   service_;

  fixture()
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-artifact-{}", std::chrono::steady_clock::now().time_since_epoch().count())),
        database_(open_database()), workflows_(database_), consoles_(database_), artifacts_(database_),
        service_(artifacts_, consoles_, _root / "staging", _root / "published", [] { return fixed_time(); }) {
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
        .policy_snapshot_json_  = "{}",
        .budget_snapshot_json_  = "{}",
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
    sqlite3* raw = nullptr;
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
    const auto length = std::min<std::uint64_t>(chunk_size, content.size() - offset);
    auto uploaded = f.service_.upload_artifact(upload_request(upload_id, 1, offset, content.substr(offset, length)), owner);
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
  auto begun =
      f.service_.begin_artifact_upload(begin_request("01990000-0000-7000-8000-0000000000a4", content, digest_bytes("other")), owner);
  REQUIRE(begun.has_value());
  const auto upload_id = begun->upload().id();
  auto       uploaded  = f.service_.upload_artifact(upload_request(upload_id, 1, 0, content), owner);
  REQUIRE(uploaded.has_value());

  centurion::v1::CommitArtifactUploadRequest commit;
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

TEST_CASE("abort removes the temp object and is idempotent", "[daemon][artifact][abort]") {
  fixture    f;
  const auto content = std::string(chunk_size, 'm') + std::string(16, 'n');
  auto       begun   = f.service_.begin_artifact_upload(begin_request("01990000-0000-7000-8000-0000000000a6", content), owner);
  REQUIRE(begun.has_value());
  const auto upload_id = begun->upload().id();
  REQUIRE(f.service_.upload_artifact(upload_request(upload_id, 1, 0, content.substr(0, chunk_size)), owner).has_value());
  CHECK(f.staging_object_count() == 1U);

  centurion::v1::AbortArtifactUploadRequest abort;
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
    auto result = f.service_.download_artifact(
        request, [&](const centurion::v1::DownloadArtifactResponse& frame) { frames.push_back(frame); return true; },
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
  auto rejected =
      f.service_.download_artifact(bad, [](const centurion::v1::DownloadArtifactResponse&) { return true; }, std::stop_token{}, owner);
  REQUIRE_FALSE(rejected.has_value());
  CHECK(rejected.error().code() == error_code::invalid_argument);
}
