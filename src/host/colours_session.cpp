/// @file
/// @brief Owns the fixed Colours workflow and requests. Vendor launch details stay in the native capability.
module;

#include <sys/stat.h>

module centurion.host.colours_session;

import std;
import centurion.host.workflow_folders;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.host;
import centurion.capabilities.live_terminal_socket;
import centurion.capabilities.session_profile;
import centurion.capabilities.session_replay;
import centurion.host.session_run;

namespace centurion::host::colours_session {
namespace {

namespace json = engine::json;

constexpr int deadline_ms = 60'000;

struct profile_identity {
  std::string_view vendor_, mode_, name_;
};

constexpr auto profiles = std::array{
    profile_identity{"codex", "interactive", "codex-interactive"},
    profile_identity{"claude", "interactive", "claude-interactive"},
    profile_identity{"codex", "headless", "codex-exec"},
    profile_identity{"claude", "headless", "claude-print"},
};

constexpr auto tasks = std::array{"T-001", "T-002", "T-003"};

constexpr auto worker_manifest = R"json({
  "schema_version": 2,
  "name": "colours-session-worker",
  "version": 1,
  "entry": "main.lua",
  "lua_version": "5.5",
  "engine_version": "lua-5.5-v6",
  "input_contract": { "schema_version": 1, "additional_properties": false,
                      "required": { "task": "string", "requests": "string" } },
  "authorized_principals": ["centurion.session"],
  "purpose": "Makes one session call for a Colours task.",
  "requires": [],
  "output_contract": { "required": {} },
  "needs": [],
  "pools": {},
  "options": {},
  "steps": [],
  "gates": [],
  "children": ["colours-session-worker@1"],
  "effects": { "writes": [], "never": [] },
  "slots": []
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

auto task_input(profile selected, std::string_view item,
                capabilities::session_profile::fixture_revision revision =
                    capabilities::session_profile::fixture_revision::legacy) -> std::string {
  auto const& identity = profiles.at(static_cast<std::size_t>(selected));
  return json::writer{}
      .begin_object()
      .key("deadline_ms")
      .value(deadline_ms)
      .key("fixture")
      .value(capabilities::session_profile::fixture_id(revision))
      .key("mode")
      .value(identity.mode_)
      .key("profile")
      .value(identity.name_)
      .key("task")
      .value(item)
      .key("task_sha256")
      .value(engine::crypto::sha256_hex(capabilities::session_profile::approved_task(item, revision).value()))
      .key("vendor")
      .value(identity.vendor_)
      .end_object()
      .finish()
      .value();
}

auto limits_for(profile selected, capabilities::session_profile::fixture_revision revision =
                                      capabilities::session_profile::fixture_revision::legacy) -> std::string {
  auto const& identity = profiles.at(static_cast<std::size_t>(selected));
  return json::writer{}
      .begin_object()
      .key("deadline_ms")
      .value(deadline_ms)
      .key("fixture")
      .value(capabilities::session_profile::fixture_id(revision))
      .key("mode")
      .value(identity.mode_)
      .key("profile")
      .value(identity.name_)
      .key("vendor")
      .value(identity.vendor_)
      .end_object()
      .finish()
      .value();
}

struct task_case {
  std::string_view label_;
  std::string_view task_;
};
constexpr auto ordered_tasks  = std::array{task_case{"red", "T-001"}, task_case{"blue", "T-002"}};
constexpr auto parallel_tasks = std::array{task_case{"red", "T-001"}, task_case{"count", "T-003"}, task_case{"green", "T-004"}};

auto string_field(json::value object, std::string_view key) -> std::string_view {
  return object.at_key(key).and_then([](json::value member) { return member.get<std::string_view>(); }).value_or("");
}

auto grade_replay(std::filesystem::path const& database, engine::store::workflow_run const& root_run,
                  std::span<task_case const> expected_tasks, std::string_view failed_task, bool ordered)
    -> std::expected<void, std::string> {
  namespace st = engine::store;
  auto host    = engine::runtime::runtime::open(runtime_options(database, nullptr));
  if (!host) {
    return std::unexpected(std::string{host.error().message()});
  }
  auto runs = host->workflows().runs_page(std::nullopt, 100);
  if (!runs) {
    return std::unexpected(std::string{runs.error().message()});
  }
  auto receipts = std::map<std::string, st::capability_call, std::less<>>{};
  for (auto const& run : *runs) {
    if (run.root_run_id_ != root_run.id_) {
      continue;
    }
    auto calls = host->effects().calls(run.id_);
    if (!calls) {
      return std::unexpected(std::string{calls.error().message()});
    }
    for (auto& call : *calls) {
      auto receipt = json::document::parse(call.output_json_.value_or(""));
      if (!receipt || call.implementation_ != "replay" || call.state_ != st::call_state::finished || !call.finished_at_) {
        return std::unexpected("a session call has no settled replay receipt");
      }
      auto task     = string_field(receipt->root(), "task");
      auto expected = task == failed_task ? "failed" : "completed";
      if (!std::ranges::contains(expected_tasks, task, &task_case::task_) ||
          string_field(receipt->root(), "outcome") != expected || !receipts.emplace(std::string{task}, std::move(call)).second) {
        return std::unexpected("replay returned a duplicate or unexpected session receipt");
      }
    }
  }
  if (receipts.size() != expected_tasks.size()) {
    return std::unexpected("the workflow did not collect the full replay task set");
  }
  if (ordered && receipts.at("T-002").started_at_ < *receipts.at("T-001").finished_at_) {
    return std::unexpected("blue started before the red session finished");
  }
  if (!ordered) {
    auto events = host->workflows().events(root_run.id_);
    if (!events) {
      return std::unexpected(std::string{events.error().message()});
    }
    auto const joined = std::ranges::any_of(*events, [&](st::workflow_event const& event) {
      if (event.event_type_ != "children.resolved" || !event.command_key_) {
        return false;
      }
      auto group = host->workflows().child_group(root_run.id_, *event.command_key_);
      auto items = host->workflows().child_items(root_run.id_, *event.command_key_);
      return group && *group && (**group).concurrency_ == expected_tasks.size() && items &&
             items->size() == expected_tasks.size() && std::ranges::all_of(expected_tasks, [&](task_case const& task) {
               return std::ranges::any_of(*items, [&](st::child_item const& item) {
                 return item.item_key_ == task.label_ && item.child_run_id_ == receipts.find(task.task_)->second.run_id_;
               });
             });
    });
    if (!joined) {
      return std::unexpected("the parent did not join the three independent replay attempts");
    }
  }
  if (!failed_task.empty()) {
    if (root_run.status_ != st::run_status::failed) {
      return std::unexpected("the workflow did not fail for the negative replay receipt");
    }
    return {};
  }
  auto result = json::document::parse(root_run.result_json_.value_or(""));
  if (root_run.status_ != st::run_status::completed || !result) {
    return std::unexpected("the positive replay did not complete");
  }
  auto object = result->root().get_object();
  if (!object || object->size() != expected_tasks.size() || std::ranges::any_of(expected_tasks, [&](task_case const& task) {
        return string_field(result->root(), task.label_) != task.task_;
      })) {
    return std::unexpected("the positive workflow returned unexpected task results");
  }
  return {};
}

auto inputs(profile selected) -> std::array<std::string, 3> {
  auto result = std::array<std::string, tasks.size()>{};
  std::ranges::transform(tasks, result.begin(), [&](std::string_view item) { return task_input(selected, item); });
  return result;
}

} // namespace

auto run(std::filesystem::path const& directory, profile selected,
         std::shared_ptr<capability::declared_capability>       implementation,
         std::shared_ptr<capabilities::live_terminal::registry> terminals, bool first_task_only, bool three_way)
    -> std::expected<engine::store::workflow_run, std::string> {
  if (!directory.is_absolute() || ::mkdir(directory.c_str(), 0700) != 0) {
    return std::unexpected("Colours requires a new absolute run directory");
  }
  auto endpoint = std::optional<capabilities::live_terminal_socket::server>{};
  if (terminals) {
    auto started = capabilities::live_terminal_socket::server::start(directory / "terminals.sock", std::move(terminals),
                                                                     session_run::principal_name);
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
  auto const requests = inputs(selected);
  auto       limits   = limits_for(selected);
  auto       input    = std::format(R"({{"T-001":{},"T-002":{},"T-003":{}}})", requests[0], requests[1], requests[2]);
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

namespace {
struct qualified_replay {
  preflight_report               report_;
  session_run::preflight_request config_;
};

auto qualify(std::filesystem::path const& directory, session_run::submission& candidate, std::string_view worker_name,
             scenario variant, profile selected, capabilities::session_profile::fixture_revision revision)
    -> std::expected<qualified_replay, std::string> {
  auto source = std::optional<std::string>{};
  for (auto const& bundle : candidate.bundles_) {
    auto manifest = engine::runtime::parse_bundle_manifest(bundle.manifest_, workflow_folders::convert_command);
    if (!manifest) {
      return std::unexpected(std::string{manifest.error().message()});
    }
    if (manifest->name_ == worker_name) {
      source = engine::crypto::sha256_hex(bundle.entry_);
    }
  }
  if (!source) {
    return std::unexpected("the approved worker is absent from the bundle inventory");
  }

  auto const ordered        = variant == scenario::ordered;
  auto const selected_tasks = ordered ? std::span<task_case const>{ordered_tasks} : std::span<task_case const>{parallel_tasks};
  auto       input          = json::writer{};
  input.begin_object();
  auto config         = session_run::preflight_request{};
  config.limits_json_ = limits_for(selected, revision);
  config.concurrency_ = ordered ? 1U : 3U;
  for (auto const& task : selected_tasks) {
    auto request = task_input(selected, task.task_, revision);
    auto digest  = capabilities::session_replay::input_digest(request);
    auto object  = json::document::parse(request);
    if (!digest || !object) {
      return std::unexpected("could not encode an approved Colours task");
    }
    input.key(task.task_).value(object->root());
    config.slots_.push_back({.source_sha256_ = *source, .input_sha256_ = *digest});
    config.records_.push_back(
        {.input_sha256_ = *digest,
         .task_sha256_  = engine::crypto::sha256_hex(capabilities::session_profile::approved_task(task.task_, revision).value()),
         .fixture_      = std::string{capabilities::session_profile::fixture_id(revision)},
         .profile_      = std::string{profiles.at(static_cast<std::size_t>(selected)).name_}});
  }
  auto root_input = input.end_object().finish();
  if (!root_input) {
    return std::unexpected("could not encode the Colours fixture input");
  }
  candidate.input_json_ = std::move(*root_input);
  auto approved         = session_run::submission_digest(candidate);
  if (!approved) {
    return std::unexpected(approved.error());
  }
  config.approved_sha256_ = *approved;
  if (!directory.is_absolute() || ::mkdir(directory.c_str(), 0700) != 0) {
    return std::unexpected("Colours preflight requires a new absolute evidence directory");
  }

  auto const run_case = [&](std::filesystem::path const& database,
                            std::string_view             failed_task) -> std::expected<std::string, std::string> {
    config.database_ = database;
    auto result      = session_run::preflight(candidate, config);
    if (!result) {
      return std::unexpected(result.error());
    }
    if (auto verdict = grade_replay(database, *result, selected_tasks, failed_task, ordered); !verdict) {
      return std::unexpected(verdict.error());
    }
    return result->id_;
  };
  auto positive = run_case(directory / "positive.db", "");
  if (!positive) {
    return std::unexpected("positive preflight: " + positive.error());
  }
  config.records_[1].result_ = capabilities::session_replay::outcome::failed;
  auto negative              = run_case(directory / "negative.db", selected_tasks[1].task_);
  if (!negative) {
    return std::unexpected("negative preflight: " + negative.error());
  }
  return qualified_replay{.report_ = {std::move(*approved), std::move(*positive), std::move(*negative)},
                          .config_ = std::move(config)};
}

} // namespace

auto preflight(std::filesystem::path const& directory, session_run::submission candidate, std::string_view worker_name,
               scenario variant, profile selected) -> std::expected<preflight_report, std::string> {
  if (selected != profile::codex_interactive && selected != profile::codex_exec) {
    return std::unexpected("authored Colours requires a reviewed Codex profile");
  }
  return qualify(directory, candidate, worker_name, variant, selected, capabilities::session_profile::fixture_revision::workbench)
      .transform([](qualified_replay&& result) { return std::move(result.report_); });
}

auto run_after_preflight(std::filesystem::path const& directory, session_run::submission candidate, std::string_view worker_name,
                         scenario variant, profile selected, launch_factory const& launch,
                         std::shared_ptr<capabilities::live_terminal::registry> terminals,
                         capabilities::session_profile::fixture_revision        revision)
    -> std::expected<engine::store::workflow_run, std::string> {
  if (!launch) {
    return std::unexpected("an approved native Colours dispatcher is required");
  }
  auto gate = qualify(directory, candidate, worker_name, variant, selected, revision);
  if (!gate) {
    return std::unexpected(gate.error());
  }
  auto& [checked, config] = *gate;
  auto evidence           = json::writer{}
                                .begin_object()
                                .key("candidate_sha256")
                                .value(checked.candidate_sha256_)
                                .key("positive_run_id")
                                .value(checked.positive_run_id_)
                                .key("negative_run_id")
                                .value(checked.negative_run_id_)
                                .key("profile")
                                .value(profiles.at(static_cast<std::size_t>(selected)).name_)
                                .key("max_tasks")
                                .value(config.slots_.size())
                                .key("concurrency")
                                .value(config.concurrency_)
                                .key("session_deadline_ms")
                                .value(deadline_ms)
                                .key("workflow_deadline_ms")
                                .value(config.timeout_.count())
                                .end_object()
                                .finish();
  if (!evidence || !write(directory / "preflight.json", *evidence + "\n")) {
    return std::unexpected("could not retain the checked preflight and dispatch budget");
  }
  auto capability = launch(checked);
  if (!capability) {
    return std::unexpected(capability.error());
  }
  auto endpoint = std::optional<capabilities::live_terminal_socket::server>{};
  if (terminals) {
    auto listening = capabilities::live_terminal_socket::server::start(directory / "terminals.sock", std::move(terminals),
                                                                       session_run::principal_name);
    if (!listening) {
      return std::unexpected(listening.error());
    }
    endpoint.emplace(std::move(*listening));
  }
  return session_run::run_admitted(candidate, checked.candidate_sha256_,
                                   {
                                       .database_       = directory / "run.db",
                                       .source_         = {},
                                       .limits_json_    = std::move(config.limits_json_),
                                       .implementation_ = std::move(*capability),
                                       .timeout_        = config.timeout_,
                                       .concurrency_    = config.concurrency_,
                                       .query_socket_   = endpoint ? std::optional{directory / "run.sock"} : std::nullopt,
                                       .dispatch_slots_ = std::move(config.slots_),
                                   });
}

} // namespace centurion::host::colours_session
