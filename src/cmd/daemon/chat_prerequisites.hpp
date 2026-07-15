#pragma once

#include <array>
#include <expected>
#include <functional>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

namespace centurion::service {

/** @brief Independently provable capabilities required by daemon-owned conversational turns. */
enum class chat_prerequisite {
  deterministic_lua_activities,
  durable_model_routing,
  agent_sessions,
  prompt_compilation,
  model_tool_loop,
  builtin_chat_workflow,
  console_response_activity,
};

/** @brief Result of executing one registered conversational capability probe. */
struct chat_prerequisite_status {
  chat_prerequisite capability_; /**< Required capability this status describes. */
  bool              ready_{};    /**< True only when the installed probe succeeded. */
  std::string       detail_;     /**< Bounded operator-facing readiness diagnostic. */
};

/** @brief Complete point-in-time conversational prerequisite report. */
struct chat_readiness_report {
  std::array<chat_prerequisite_status, 7> capabilities_; /**< Status of every required capability in stable order. */

  /**
   * @brief Return true only when every required probe succeeds.
   * @return True only for an all-ready report.
   */
  [[nodiscard]] auto ready() const noexcept -> bool;

  /**
   * @brief Return a bounded stable list of unavailable capability keys.
   * @return Comma-separated unavailable capability keys in stable order.
   */
  [[nodiscard]] auto unavailable_summary() const -> std::string;
};

/** @brief One capability-qualified route frozen into each admitted chat run. */
struct chat_model_route {
  std::string provider_;                 /**< Stable provider identity. */
  std::string model_;                    /**< Concrete model identity. */
  std::string endpoint_adapter_;         /**< Compiled endpoint adapter identity and version. */
  std::string registry_entry_version_;   /**< Trusted registry entry version. */
  std::string registry_generation_;      /**< Trusted registry generation. */
  std::string discovery_snapshot_id_;    /**< Exact discovery snapshot evidence. */
  std::string qualification_version_;    /**< Deterministic qualification algorithm version. */
  std::string qualification_hash_;       /**< Canonical route qualification digest. */
  std::string qualification_set_digest_; /**< Canonical complete ordered-route-set digest. */
};

/** @brief Executable routing and tool-capability evidence for the built-in profile. */
struct chat_runtime_evidence {
  std::string                   profile_;              /**< Logical profile proven by the qualification probe. */
  std::vector<chat_model_route> routes_;               /**< Deterministically ordered qualified routes. */
  std::size_t                   maximum_tool_calls_{}; /**< Authorized tool-call ceiling; version 1 is zero-tool. */
};

/**
 * @brief Return the stable health/error key for one conversational prerequisite.
 * @param capability Required capability to name.
 * @return Stable capability key.
 */
[[nodiscard]] auto chat_prerequisite_key(chat_prerequisite capability) noexcept -> std::string_view;

/**
 * @brief Executable, fail-closed registry of daemon-owned conversational readiness probes.
 *
 * Registration alone never means ready: every report executes every installed
 * probe. Missing, failing, and throwing probes are unavailable. The daemon
 * installs probes only after constructing the concrete runtime component they
 * inspect; tests may install explicit doubles through the same seam.
 */
class chat_prerequisite_gate {
public:
  using probe = std::function<std::expected<void, std::string>()>;

  /**
   * @brief Register one immutable probe; duplicate registration is rejected.
   * @param capability Required capability proven by the probe.
   * @param readiness_probe Executable point-in-time readiness check.
   * @return Success, or a stable registration diagnostic.
   */
  auto register_probe(chat_prerequisite capability, probe readiness_probe) -> std::expected<void, std::string>;

  /**
   * @brief Execute all required probes and return their structured status.
   * @return Complete point-in-time readiness report.
   */
  [[nodiscard]] auto inspect() const -> chat_readiness_report;

  /**
   * @brief Install immutable capability-qualified routing evidence.
   * @param evidence Profile, route order, and authorized tool ceiling.
   * @return Success or a conflict/validation diagnostic.
   */
  auto install_runtime_evidence(chat_runtime_evidence evidence) -> std::expected<void, std::string>;

  /** @brief Atomically remove routing evidence so new chat admission fails closed. */
  void clear_runtime_evidence() noexcept;

  /**
   * @brief Snapshot the evidence frozen into newly admitted chat runs.
   * @return Installed evidence, or empty while chat routing is unavailable.
   */
  [[nodiscard]] auto runtime_evidence() const -> std::optional<chat_runtime_evidence>;

private:
  mutable std::shared_mutex            _mutex;
  std::array<probe, 7>                 _probes;
  std::optional<chat_runtime_evidence> _runtime_evidence;
};

} // namespace centurion::service
