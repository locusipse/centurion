module centurion.cli.tui_state;

import std;

namespace centurion::cli {
namespace {

auto linked_run(const console_view_state& console, std::string_view run_id) -> bool {
  return std::ranges::any_of(console.linked_runs_, [run_id](const auto& run) { return run.run_id_ == run_id; });
}

auto pending_interaction(const console_view_state& console, std::string_view interaction_id) -> bool {
  return std::ranges::any_of(console.transcript_, [interaction_id](const auto& entry) {
    return std::ranges::find(entry.pending_interaction_ids_, interaction_id) != entry.pending_interaction_ids_.end();
  });
}

auto apply_snapshot(tui_state& result, const tui_console_snapshot_event& event) -> void {
  result.daemon_.console_ = event.state_;
  if (result.daemon_.console_.sessions_.empty()) {
    result.presentation_.selected_session_index_ = 0;
  } else {
    result.presentation_.selected_session_index_ =
        std::min(result.presentation_.selected_session_index_, result.daemon_.console_.sessions_.size() - 1);
  }
  std::erase_if(result.daemon_.run_statuses_, [&event](const auto& status) { return !linked_run(event.state_, status.run_id_); });
  if (result.presentation_.selected_run_id_ && !linked_run(event.state_, *result.presentation_.selected_run_id_)) {
    result.presentation_.selected_run_id_.reset();
  }
  if (result.presentation_.selected_interaction_id_ &&
      !pending_interaction(event.state_, *result.presentation_.selected_interaction_id_)) {
    result.presentation_.selected_interaction_id_.reset();
  }
}

auto apply_run_status(tui_state& result, const tui_run_status_event& event) -> void {
  if (!linked_run(result.daemon_.console_, event.status_.run_id_)) {
    return;
  }
  auto existing = std::ranges::find(result.daemon_.run_statuses_, event.status_.run_id_, &console_run_status_view::run_id_);
  if (existing == result.daemon_.run_statuses_.end()) {
    result.daemon_.run_statuses_.push_back(event.status_);
    return;
  }
  if (event.status_.sequence_ > existing->sequence_) {
    *existing = event.status_;
  }
}

} // namespace

auto reduce_tui_state(const tui_state& state, const tui_controller_event& event) -> tui_state {
  auto result = state;
  std::visit(
      [&result](const auto& value) {
        using event_type = std::remove_cvref_t<decltype(value)>;
        if constexpr (std::same_as<event_type, tui_console_snapshot_event>) {
          apply_snapshot(result, value);
        } else if constexpr (std::same_as<event_type, tui_run_status_event>) {
          apply_run_status(result, value);
        } else if constexpr (std::same_as<event_type, tui_controller_error_event>) {
          result.presentation_.transient_error_ = value.message_;
        }
      },
      event);
  return result;
}

} // namespace centurion::cli
