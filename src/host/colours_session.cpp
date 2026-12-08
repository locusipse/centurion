/// @file
/// @brief Owns the fixed Colours workflow and requests. Vendor launch details stay in the native capability.
module;

#include <sys/stat.h>

module centurion.host.colours_session;

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.host.live_terminal_socket;
import centurion.host.session_profile;
import centurion.host.session_run;

namespace centurion::host::colours_session {
namespace {

namespace json = engine::json;

constexpr auto fixture     = "colours-v1";
constexpr int  deadline_ms = 60'000;

struct profile_identity {
  std::string_view vendor, mode, name;
};

constexpr auto profiles = std::array{
    profile_identity{"codex", "interactive", "codex-interactive"},
    profile_identity{"claude", "interactive", "claude-interactive"},
    profile_identity{"codex", "headless", "codex-exec"},
    profile_identity{"claude", "headless", "claude-print"},
};

constexpr auto tasks = std::array{"T-001", "T-002", "T-003"};

constexpr auto worker_manifest = R"json({
  "schema_version": 1,
  "name": "colours-session-worker",
  "version": 1,
  "entry": "main.lua",
  "lua_version": "5.5",
  "engine_version": "lua-5.5-v6",
  "input_contract": { "schema_version": 1, "additional_properties": false,
                      "required": { "task": "string", "requests": "string" } },
  "authorized_principals": ["centurion.session"]
})json";

constexpr auto worker = R"lua(
local input = json.decode(workflow.input())
local function child_input(task)
  return json.encode({task = task, requests = input.requests})
end
if input.task == "notes" then
  local red = workflow.child("T-001", "colours-session-worker", child_input("T-001"))
  local blue = workflow.child("T-002", "colours-session-worker", child_input("T-002"))
  return workflow.complete(json.encode({ red = json.decode(red), blue = json.decode(blue) }))
end
local request = json.decode(input.requests)[input.task]
if not request then error("unknown Colours task") end
local reply = json.decode(workflow.activity("session", "centurion.session_run@1", json.encode(request)))
if reply.outcome ~= "completed" or reply.vendor ~= request.vendor or reply.mode ~= request.mode
    or reply.fixture ~= request.fixture or reply.task ~= request.task or reply.profile ~= request.profile then
  error("Colours task failed or returned mismatched evidence")
end
return workflow.complete(json.encode(reply))
)lua";

constexpr auto root = R"lua(
local requests = workflow.input()
local function child_input(task)
  return json.encode({task = task, requests = requests})
end
local group = workflow.children("independent", {
  workflow = "colours-session-worker",
  items = {
    { key = "notes", input = child_input("notes") },
    { key = "T-003", input = child_input("T-003") },
  },
  concurrency = 2,
  on_failure = "fail_fast",
})
if group.succeeded ~= 2 then error("the Colours workflow did not finish") end
local _, notes = workflow.child_result("independent", "notes")
local _, count = workflow.child_result("independent", "T-003")
local result = json.decode(notes)
result.count = json.decode(count)
return workflow.complete(json.encode(result))
)lua";

constexpr auto parallel_root = R"lua(
local requests = workflow.input()
local function child_input(task)
  return json.encode({task = task, requests = requests})
end
local group = workflow.children("parallel-colours", {
  workflow = "colours-session-worker",
  items = {
    { key = "red", input = child_input("T-001") },
    { key = "count", input = child_input("T-003") },
    { key = "green", input = child_input("T-004") },
  },
  concurrency = 3,
  on_failure = "fail_fast",
})
if group.succeeded ~= 3 then error("one of the parallel Colours tasks failed") end
local result = {}
for _, key in ipairs({"red", "count", "green"}) do
  local _, value = workflow.child_result("parallel-colours", key)
  result[key] = json.decode(value)
end
return workflow.complete(json.encode(result))
)lua";

auto write(std::filesystem::path const& file, std::string_view content) -> bool {
  auto out = std::ofstream(file, std::ios::binary);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  out.close();
  return out.good();
}

auto task_input(profile selected, std::string_view item) -> std::string {
  auto const& identity = profiles.at(static_cast<std::size_t>(selected));
  return json::writer{}
      .begin_object()
      .key("deadline_ms")
      .value(deadline_ms)
      .key("fixture")
      .value(fixture)
      .key("mode")
      .value(identity.mode)
      .key("profile")
      .value(identity.name)
      .key("task")
      .value(item)
      .key("task_sha256")
      .value(engine::crypto::sha256_hex(session_profile::approved_task(item).value()))
      .key("vendor")
      .value(identity.vendor)
      .end_object()
      .finish()
      .value();
}

auto inputs(profile selected) -> std::array<std::string, 3> {
  auto result = std::array<std::string, tasks.size()>{};
  std::ranges::transform(tasks, result.begin(), [&](std::string_view item) { return task_input(selected, item); });
  return result;
}

} // namespace

auto run(std::filesystem::path const& directory, profile selected, std::shared_ptr<engine::capability::capability> implementation,
         std::shared_ptr<live_terminal::registry> terminals, bool first_task_only, bool three_way)
    -> std::expected<engine::store::workflow_run, std::string> {
  if (!directory.is_absolute() || ::mkdir(directory.c_str(), 0700) != 0) {
    return std::unexpected("Colours requires a new absolute run directory");
  }
  auto endpoint = std::optional<live_terminal_socket::server>{};
  if (terminals) {
    auto started =
        live_terminal_socket::server::start(directory / "terminals.sock", std::move(terminals), session_run::principal_name);
    if (!started) {
      return std::unexpected(std::move(started.error()));
    }
    endpoint.emplace(std::move(*started));
  }
  auto const bundles          = directory / "bundles";
  auto const worker_directory = bundles / "worker";
  auto       error            = std::error_code{};
  if (!std::filesystem::create_directories(worker_directory, error) ||
      !write(worker_directory / "bundle.json", worker_manifest) || !write(worker_directory / "main.lua", worker)) {
    return std::unexpected("could not install the frozen Colours worker");
  }
  auto const  requests = inputs(selected);
  auto const& identity = profiles.at(static_cast<std::size_t>(selected));
  auto        limits   = json::writer{}
                             .begin_object()
                             .key("deadline_ms")
                             .value(deadline_ms)
                             .key("fixture")
                             .value(fixture)
                             .key("mode")
                             .value(identity.mode)
                             .key("profile")
                             .value(identity.name)
                             .key("vendor")
                             .value(identity.vendor)
                             .end_object()
                             .finish()
                             .value();
  auto        input    = std::format(R"({{"T-001":{},"T-002":{},"T-003":{}}})", requests[0], requests[1], requests[2]);
  if (three_way) {
    input = std::format(R"({{"T-001":{},"T-003":{},"T-004":{}}})", requests[0], requests[2], task_input(selected, "T-004"));
  } else if (first_task_only) {
    input = json::writer{}.begin_object().key("task").value("T-001").key("requests").value(input).end_object().finish().value();
  }
  return session_run::run({.database_       = directory / "run.db",
                           .source_         = three_way         ? parallel_root
                                              : first_task_only ? worker
                                                                : root,
                           .input_json_     = std::move(input),
                           .limits_json_    = std::move(limits),
                           .implementation_ = std::move(implementation),
                           .timeout_        = std::chrono::minutes{3},
                           .bundles_        = bundles,
                           .concurrency_    = three_way ? 3U : 2U,
                           .query_socket_   = endpoint ? std::optional{directory / "run.sock"} : std::nullopt});
}

} // namespace centurion::host::colours_session
