/**
 * @file
 * @brief Implements chat readiness and frozen model-route selection.
 *
 * The gate combines provider transport evidence with qualified registry state, supports availability-only Auto
 * fallback, and returns exact routes used by console admission and model refresh.
 * @see chat_prerequisites.hpp
 * @see console_engine.hpp
 */
#include "chat_prerequisites.hpp"

#include <algorithm>
#include <exception>
#include <mutex>
#include <tuple>
#include <utility>

namespace centurion::service {
namespace {

constexpr auto prerequisites = std::array{
    chat_prerequisite::deterministic_lua_activities,
    chat_prerequisite::durable_model_routing,
    chat_prerequisite::agent_sessions,
    chat_prerequisite::prompt_compilation,
    chat_prerequisite::model_tool_loop,
    chat_prerequisite::builtin_chat_workflow,
    chat_prerequisite::console_response_activity,
};

constexpr auto index_of(chat_prerequisite capability) noexcept -> std::size_t {
  return static_cast<std::size_t>(capability);
}

auto bounded_detail(std::string detail) -> std::string {
  constexpr std::size_t maximum_detail_bytes = 256U;
  if (detail.size() > maximum_detail_bytes)
    detail.resize(maximum_detail_bytes);
  return detail;
}

} // namespace

auto chat_prerequisite_key(chat_prerequisite capability) noexcept -> std::string_view {
  switch (capability) {
  case chat_prerequisite::deterministic_lua_activities:
    return "deterministic_lua_activities";
  case chat_prerequisite::durable_model_routing:
    return "durable_model_routing";
  case chat_prerequisite::agent_sessions:
    return "agent_sessions";
  case chat_prerequisite::prompt_compilation:
    return "prompt_compilation";
  case chat_prerequisite::model_tool_loop:
    return "model_tool_loop";
  case chat_prerequisite::builtin_chat_workflow:
    return "builtin_chat_workflow";
  case chat_prerequisite::console_response_activity:
    return "console_response_activity";
  }
  std::unreachable();
}

auto chat_readiness_report::ready() const noexcept -> bool {
  return std::ranges::all_of(capabilities_, &chat_prerequisite_status::ready_);
}

auto chat_readiness_report::unavailable_summary() const -> std::string {
  std::string result;
  for (const auto& status : capabilities_) {
    if (status.ready_)
      continue;
    if (!result.empty())
      result += ',';
    result += chat_prerequisite_key(status.capability_);
  }
  return result;
}

auto chat_prerequisite_gate::register_probe(chat_prerequisite capability, probe readiness_probe)
    -> std::expected<void, std::string> {
  if (!readiness_probe) {
    return std::unexpected("chat prerequisite probe must be callable");
  }
  const auto index = index_of(capability);
  if (index >= _probes.size()) {
    return std::unexpected("unknown chat prerequisite");
  }
  std::unique_lock lock(_mutex);
  auto&            target = _probes[index];
  if (target) {
    return std::unexpected(std::string(chat_prerequisite_key(capability)) + " probe is already registered");
  }
  target = std::move(readiness_probe);
  return {};
}

auto chat_prerequisite_gate::inspect() const -> chat_readiness_report {
  std::array<probe, prerequisites.size()> probes;
  {
    std::shared_lock lock(_mutex);
    probes = _probes;
  }

  chat_readiness_report report;
  for (std::size_t index = 0; index < prerequisites.size(); ++index) {
    auto& status       = report.capabilities_[index];
    status.capability_ = prerequisites[index];
    if (!probes[index]) {
      status.detail_ = "probe not registered";
      continue;
    }
    try {
      auto result = probes[index]();
      if (result) {
        status.ready_  = true;
        status.detail_ = "ready";
      } else {
        status.detail_ = result.error().empty() ? "probe failed" : bounded_detail(std::move(result.error()));
      }
    } catch (const std::exception&) {
      status.detail_ = "probe threw an exception";
    } catch (...) {
      status.detail_ = "probe threw a non-standard exception";
    }
  }
  return report;
}

auto chat_prerequisite_gate::install_runtime_evidence(chat_runtime_evidence evidence) -> std::expected<void, std::string> {
  if (evidence.profile_ != "interactive.chat.default" || evidence.routes_.empty() || evidence.maximum_tool_calls_ != 8U) {
    return std::unexpected("chat runtime evidence must describe the bounded interactive profile");
  }
  if (std::ranges::any_of(evidence.routes_, [](const auto& route) {
        return route.qualified_generation_id_.empty() || route.qualified_route_ordinal_ == 0U ||
               route.registry_entry_id_.empty() || route.provider_.empty() || route.model_.empty() ||
               route.endpoint_adapter_.empty() || route.registry_entry_version_.empty() || route.registry_generation_.empty() ||
               route.discovery_snapshot_id_.empty() || route.qualification_version_.empty() ||
               route.qualification_hash_.size() != 64U || route.qualification_set_digest_.size() != 64U;
      })) {
    return std::unexpected("chat runtime route identities and provenance must be complete");
  }
  auto identities = evidence.routes_;
  std::ranges::sort(identities, {}, [](const auto& route) { return std::tie(route.provider_, route.model_); });
  if (std::ranges::adjacent_find(identities, {}, [](const auto& route) { return std::tie(route.provider_, route.model_); }) !=
      identities.end()) {
    return std::unexpected("chat runtime routes must have unique identities");
  }
  std::unique_lock lock(_mutex);
  _runtime_evidence = std::move(evidence);
  return {};
}

void chat_prerequisite_gate::clear_runtime_evidence() noexcept {
  std::unique_lock lock(_mutex);
  _runtime_evidence.reset();
}

auto chat_prerequisite_gate::runtime_evidence() const -> std::optional<chat_runtime_evidence> {
  std::shared_lock lock(_mutex);
  return _runtime_evidence;
}

} // namespace centurion::service
