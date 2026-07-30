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
  std::erase_if(_workers, [](const auto& active) { return active.second.completed_->load(std::memory_order_acquire); });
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
  auto thread    = std::jthread([this, run_id, after_sequence, completed](std::stop_token stop) {
    const completion_notifier completion{completed};
    console_controller        controller(_config_directory);
    if (auto connected = controller.connect(); !connected) {
      _error_sink(run_id, connected.error());
      return;
    }
    {
      const std::scoped_lock selection_lock(_selection_mutex);
      if (stop.stop_requested()) {
        return;
      }
      if (auto selected = controller.select_session(_session_id); !selected) {
        _error_sink(run_id, selected.error());
        return;
      }
    }
    if (stop.stop_requested()) {
      return;
    }
    std::optional<console_run_status_view> terminal_status;
    const auto status_sink = [this, &terminal_status](const console_run_status_view& status) {
      if (status.terminal_) {
        terminal_status = status;
        return;
      }
      deliver(status);
    };
    auto       followed    = after_sequence ? controller.follow_linked_run(run_id, *after_sequence, _policy, stop, status_sink)
                                            : controller.follow_linked_run(run_id, _policy, stop, status_sink);
    if (followed && terminal_status) {
      completed->store(true, std::memory_order_release);
      deliver(*terminal_status);
    } else if (!followed && !stop.stop_requested())
      _error_sink(run_id, followed.error());
  });
  _workers.emplace(std::move(run_id), worker{.completed_ = std::move(completed), .thread_ = std::move(thread)});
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
