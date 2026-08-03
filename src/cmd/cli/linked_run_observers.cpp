/**
 * @file
 * @brief Implements concurrent observers for runs linked to a console.
 *
 * Each observer follows one durable run through the ingress seam, applies bounded reconnect policy, and delivers
 * monotonic status updates back to the console controller or terminal UI.
 * @see centurion.cli.linked_run_observers
 * @see centurion.cli.console_controller
 */
module;

#include "ingress.hpp"

module centurion.cli.linked_run_observers;

import std;

namespace centurion::cli {
namespace {

struct completion_notifier {
  std::shared_ptr<std::atomic_bool> completed_;

  ~completion_notifier() {
    completed_->store(true, std::memory_order_release);
  }
};

auto wait_to_retry(const console_reconnect_policy& policy, std::size_t attempt, std::stop_token stop) -> bool {
  auto remaining = console_reconnect_delay(policy, attempt);
  while (remaining > std::chrono::milliseconds::zero() && !stop.stop_requested()) {
    const auto slice = std::min(remaining, std::chrono::milliseconds(20));
    std::this_thread::sleep_for(slice);
    remaining -= slice;
  }
  return !stop.stop_requested();
}

} // namespace

linked_run_observers::linked_run_observers(std::optional<std::filesystem::path> config_directory, std::string session_id,
                                           std::function<void(const console_run_status_view&)>         status_sink,
                                           std::function<void(std::string_view, const ingress_error&)> error_sink,
                                           console_reconnect_policy                                    policy)
    : _config_directory(std::move(config_directory)), _session_id(std::move(session_id)), _status_sink(std::move(status_sink)),
      _error_sink(std::move(error_sink)), _policy(policy) {
}

linked_run_observers::~linked_run_observers() {
  stop();
}

auto linked_run_observers::reap_completed() -> void {
  std::erase_if(_workers, [this](const auto& active) {
    if (!active.second.completed_->load(std::memory_order_acquire))
      return false;
    if (active.second.automatic_ && !active.second.succeeded_->load(std::memory_order_acquire))
      _auto_observed.erase(active.first);
    return true;
  });
}

auto linked_run_observers::deliver(const console_run_status_view& status) -> void {
  {
    const std::scoped_lock lock(_delivery_mutex);
    if (!_delivered_sequences[status.run_id_].insert(status.sequence_).second)
      return;
  }
  _status_sink(status);
}

auto linked_run_observers::start(std::string run_id, std::optional<std::uint64_t> after_sequence) -> void {
  auto completed = std::make_shared<std::atomic_bool>(false);
  auto succeeded = std::make_shared<std::atomic_bool>(false);
  auto thread    = std::jthread([this, run_id, after_sequence, completed, succeeded](std::stop_token stop) {
    const completion_notifier    completion{completed};
    std::optional<ingress_error> last_failure;
    for (std::size_t attempt = 0; attempt <= _policy.maximum_attempts_; ++attempt) {
      if (stop.stop_requested())
        return;
      if (attempt > 0 && !wait_to_retry(_policy, attempt - 1U, stop))
        return;

      last_failure.reset();
      console_controller controller(_config_directory);
      if (auto connected = controller.connect(); !connected) {
        last_failure = std::move(connected.error());
      } else {
        const std::scoped_lock selection_lock(_selection_mutex);
        if (stop.stop_requested())
          return;
        if (auto selected = controller.select_linked_run(_session_id, run_id); !selected)
          last_failure = std::move(selected.error());
      }
      if (last_failure) {
        if (last_failure->code_ != ingress_error_code::internal)
          break;
        continue;
      }

      std::optional<console_run_status_view> terminal_status;
      const auto                             status_sink = [this, &terminal_status](const console_run_status_view& status) {
        if (status.terminal_) {
          terminal_status = status;
          return;
        }
        deliver(status);
      };
      auto followed = after_sequence ? controller.follow_linked_run(run_id, *after_sequence, _policy, stop, status_sink)
                                     : controller.follow_linked_run(run_id, _policy, stop, status_sink);
      if (followed) {
        succeeded->store(true, std::memory_order_release);
        if (terminal_status) {
          completed->store(true, std::memory_order_release);
          deliver(*terminal_status);
        }
        return;
      }
      last_failure = std::move(followed.error());
      // Once targeted authorization succeeds, follow_linked_run owns
      // stop-aware reconnects. Re-entering unary startup after an established
      // stream fails can strand local shutdown behind a fresh unary timeout.
      break;
    }
    if (!stop.stop_requested() && last_failure)
      _error_sink(run_id, *last_failure);
  });
  _workers.emplace(std::move(run_id), worker{.completed_ = std::move(completed),
                                             .succeeded_ = std::move(succeeded),
                                             .automatic_ = !after_sequence,
                                             .thread_    = std::move(thread)});
}

auto linked_run_observers::observe_automatic(std::string_view run_id) -> void {
  const auto owned_run_id = std::string(run_id);
  if (_auto_observed.contains(owned_run_id))
    return;
  if (_workers.contains(owned_run_id)) {
    _auto_observed.emplace(owned_run_id);
    return;
  }
  if (_workers.size() >= maximum_observers) {
    _error_sink(run_id, ingress_error{.code_    = ingress_error_code::internal,
                                      .message_ = "active linked-run observer limit reached; use /run follow <run-id> "
                                                  "<after-sequence>"});
    return;
  }
  _auto_observed.emplace(owned_run_id);
  start(owned_run_id, std::nullopt);
}

auto linked_run_observers::observe_explicit(std::string_view run_id, std::uint64_t after_sequence) -> void {
  const auto owned_run_id = std::string(run_id);
  if (const auto active = _workers.find(owned_run_id); active != _workers.end()) {
    active->second.thread_.request_stop();
    _workers.erase(active);
  }
  if (_workers.size() >= maximum_observers) {
    _error_sink(run_id,
                ingress_error{.code_ = ingress_error_code::internal, .message_ = "active linked-run observer limit reached"});
    return;
  }
  start(owned_run_id, after_sequence);
}

auto linked_run_observers::observe(const console_entry_view& entry) -> void {
  const std::scoped_lock lock(_mutex);
  if (_stopping)
    return;
  reap_completed();
  for (const auto& linked : entry.run_links_)
    observe_automatic(linked.run_id_);
  if (entry.follow_directive_)
    observe_explicit(entry.follow_directive_->run_id_, entry.follow_directive_->after_sequence_);
}

auto linked_run_observers::observe(const console_view_state& state) -> void {
  const std::scoped_lock lock(_mutex);
  if (_stopping)
    return;
  reap_completed();
  for (const auto& linked : state.linked_runs_)
    observe_automatic(linked.run_id_);
  std::unordered_map<std::string, std::size_t> latest_directive;
  for (auto index = _observed_directives; index < state.follow_directives_.size(); ++index)
    latest_directive[state.follow_directives_[index].run_id_] = index;
  for (auto index = _observed_directives; index < state.follow_directives_.size(); ++index) {
    const auto& directive = state.follow_directives_[index];
    if (latest_directive.at(directive.run_id_) == index)
      observe_explicit(directive.run_id_, directive.after_sequence_);
  }
  _observed_directives = state.follow_directives_.size();
}

auto linked_run_observers::stop() -> void {
  const std::scoped_lock lock(_mutex);
  if (_stopping)
    return;
  _stopping = true;
  for (auto& [run_id, active] : _workers) {
    static_cast<void>(run_id);
    active.thread_.request_stop();
  }
  _workers.clear();
}

} // namespace centurion::cli
