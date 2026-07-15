#include <array>
#include <catch2/catch_test_macros.hpp>
#include <centurion/v1/console.pb.h>
#include <centurion/v1/health.pb.h>
#include <centurion/v1/run.pb.h>
#include <google/protobuf/descriptor.h>
#include <string_view>

namespace {

auto field_number(const google::protobuf::Descriptor* message, std::string_view name) -> int {
  const auto* field = message->FindFieldByName(name);
  REQUIRE(field != nullptr);
  return field->number();
}

} // namespace

TEST_CASE("ConsoleService has the accepted additive v1 surface", "[protocol][console][contract]") {
  const auto* service = google::protobuf::DescriptorPool::generated_pool()->FindServiceByName("centurion.v1.ConsoleService");
  REQUIRE(service != nullptr);
  REQUIRE(service->method_count() == 8);

  constexpr std::array methods{
      std::string_view{"CreateConsoleSession"},     std::string_view{"GetConsoleSession"},
      std::string_view{"ListConsoleSessions"},      std::string_view{"CloseConsoleSession"},
      std::string_view{"SubmitConsoleInput"},       std::string_view{"WatchConsole"},
      std::string_view{"GetConsoleCommandCatalog"}, std::string_view{"RefreshModels"},
  };
  for (const auto name : methods) {
    const auto* method = service->FindMethodByName(name);
    REQUIRE(method != nullptr);
    CHECK_FALSE(method->client_streaming());
    CHECK(method->server_streaming() == (name == "WatchConsole"));
  }
}

TEST_CASE("model refresh operation keeps additive golden field numbers", "[protocol][console][models][golden]") {
  CHECK(field_number(centurion::v1::RefreshModelsRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::ModelRefreshResult::descriptor(), "snapshot_id") == 1);
  CHECK(field_number(centurion::v1::ModelRefreshResult::descriptor(), "completed_at") == 6);
  CHECK(field_number(centurion::v1::ModelRefreshResult::descriptor(), "admission_ready") == 8);
  CHECK(field_number(centurion::v1::ModelRefreshResult::descriptor(), "error_detail") == 11);
  CHECK(field_number(centurion::v1::ModelRefreshResult::descriptor(), "generation_id") == 12);
}

TEST_CASE("console mutation, cursor, and lineage fields keep their golden numbers", "[protocol][console][golden]") {
  CHECK(field_number(centurion::v1::CreateConsoleSessionRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::CloseConsoleSessionRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::SubmitConsoleInputRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::SubmitConsoleInputRequest::descriptor(), "console_session_id") == 2);
  CHECK(field_number(centurion::v1::SubmitConsoleInputRequest::descriptor(), "input") == 3);
  CHECK(field_number(centurion::v1::WatchConsoleRequest::descriptor(), "console_session_id") == 1);
  CHECK(field_number(centurion::v1::WatchConsoleRequest::descriptor(), "after_sequence") == 2);
  CHECK(field_number(centurion::v1::ConsoleEntry::descriptor(), "sequence") == 3);
  CHECK(field_number(centurion::v1::ConsoleEntry::descriptor(), "turn") == 7);
  CHECK(field_number(centurion::v1::ConsoleEntry::descriptor(), "run_links") == 8);
  CHECK(field_number(centurion::v1::ConsoleCommand::descriptor(), "key") == 1);
  CHECK(field_number(centurion::v1::ConsoleCommand::descriptor(), "available") == 6);
  CHECK(field_number(centurion::v1::ConsoleCommand::descriptor(), "arguments") == 8);
  CHECK(field_number(centurion::v1::ConsoleCommandCatalog::descriptor(), "version") == 1);
}

TEST_CASE("existing RunService wire surface remains unchanged", "[protocol][run][compatibility]") {
  const auto* service = google::protobuf::DescriptorPool::generated_pool()->FindServiceByName("centurion.v1.RunService");
  REQUIRE(service != nullptr);
  REQUIRE(service->method_count() == 4);
  CHECK(service->method(0)->name() == "StartRun");
  CHECK(service->method(1)->name() == "GetRun");
  CHECK(service->method(2)->name() == "ListRuns");
  CHECK(service->method(3)->name() == "WatchRun");
  CHECK_FALSE(service->method(0)->server_streaming());
  CHECK(service->method(3)->server_streaming());

  CHECK(field_number(centurion::v1::Run::descriptor(), "id") == 1);
  CHECK(field_number(centurion::v1::Run::descriptor(), "last_event_sequence") == 10);
  CHECK(field_number(centurion::v1::StartRunRequest::descriptor(), "request_id") == 1);
  CHECK(field_number(centurion::v1::WatchRunRequest::descriptor(), "after_sequence") == 2);
}

TEST_CASE("health negotiation has an additive capability-version map", "[protocol][console][capability]") {
  const auto* capabilities = centurion::v1::CheckResponse::descriptor()->FindFieldByName("capabilities");
  REQUIRE(capabilities != nullptr);
  CHECK(capabilities->number() == 4);
  CHECK(capabilities->is_map());
}
