/**
 * @file
 * @brief Defines lifecycle management for console-linked run watchers.
 *
 * The controller and terminal front ends use this module to start, reap, and stop bounded background observations
 * without coupling their state reducers to transport threads.
 * @see centurion.cli.console_controller
 * @see ingress.hpp
 */
module;

#include "ingress.hpp"

export module centurion.cli.linked_run_observers;

import centurion.cli.console_controller;
import std;

namespace centurion::cli {

/** @brief Run-id-keyed owner for bounded linked-run observers shared by REPL and TUI adapters. */
export class linked_run_observers {
  static constexpr std::size_t maximum_observers = 16;

  struct worker {
    std::shared_ptr<std::atomic_bool> completed_;
    std::shared_ptr<std::atomic_bool> succeeded_;
    bool                              automatic_{};
    std::jthread                      thread_;
  };

  std::optional<std::filesystem::path>                        _config_directory;
  std::string                                                 _session_id;
  std::function<void(const console_run_status_view&)>         _status_sink;
  std::function<void(std::string_view, const ingress_error&)> _error_sink;
  console_reconnect_policy                                    _policy;
  std::mutex                                                  _mutex;
  // Each observer establishes its daemon-authorized console context through a
  // targeted PrepareRunFollow. Keep those short authorization reads
  // one-at-a-time so observer startup cannot burst the bounded daemon read
  // executor alongside the UI's long-lived console follow.
  std::mutex                                                         _selection_mutex;
  std::mutex                                                         _delivery_mutex;
  std::unordered_map<std::string, worker>                            _workers;
  std::unordered_set<std::string>                                    _auto_observed;
  std::unordered_map<std::string, std::unordered_set<std::uint64_t>> _delivered_sequences;
  std::size_t                                                        _observed_directives{};
  bool                                                               _stopping{};

  auto reap_completed() -> void;
  auto deliver(const console_run_status_view& status) -> void;
  auto start(std::string run_id, std::optional<std::uint64_t> after_sequence) -> void;
  auto observe_automatic(std::string_view run_id) -> void;
  auto observe_explicit(std::string_view run_id, std::uint64_t after_sequence) -> void;

public:
  /**
   * @brief Construct an observer owner for one selected durable console.
   * @param config_directory Optional endpoint/auth discovery override.
   * @param session_id Selected durable console session.
   * @param status_sink Sink for distinct run-event projections.
   * @param error_sink Sink for observer startup or reconnect failures.
   * @param policy Bounded reconnect policy used by every owned observer.
   */
  linked_run_observers(std::optional<std::filesystem::path> config_directory, std::string session_id,
                       std::function<void(const console_run_status_view&)>         status_sink,
                       std::function<void(std::string_view, const ingress_error&)> error_sink,
                       console_reconnect_policy                                    policy = {});

  /** @brief Observer owners cannot be copied. @param other Owner that would otherwise be copied. */
  linked_run_observers(const linked_run_observers& other) = delete;

  /**
   * @brief Observer owners cannot be copy-assigned.
   * @param other Owner that would otherwise be copied.
   * @return This owner; the operation is deleted.
   */
  auto operator=(const linked_run_observers& other) -> linked_run_observers& = delete;

  /** @brief Stop and join every active observer before releasing owned state. */
  ~linked_run_observers();

  /**
   * @brief Observe newly reduced entry links and replace auto-follow with any explicit directive.
   * @param entry Newly reduced durable console entry.
   */
  auto observe(const console_entry_view& entry) -> void;

  /**
   * @brief Observe a cumulative controller snapshot without replaying consumed directives.
   * @param state Current durable controller projection.
   */
  auto observe(const console_view_state& state) -> void;

  /** @brief Request cancellation and join every active observer. */
  auto stop() -> void;
};

} // namespace centurion::cli
