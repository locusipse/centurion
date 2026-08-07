/**
 * @file
 * @brief Implements deterministic reduction of console events into TUI state.
 *
 * Snapshot, run, interaction, model, workspace, and local UI events update bounded projections that the renderer can
 * consume without performing transport operations.
 * @see centurion.cli.tui_state
 * @see centurion.cli.console_controller
 */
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
  // Every other field is a wholesale overwrite, but the workspace controls are negotiated per controller rather than
  // carried by the console projection the daemon streams. `run_tui` publishes snapshots from more than one controller,
  // and a controller that never read the daemon's health projection carries an unnegotiated, all-false view.
  // Overwriting from such a snapshot would clear an advertisement a negotiating controller had established — on the
  // follower's first publish and again on every console entry — leaving the completions dead in steady state.
  // Retaining the prior value stays fail-closed: `negotiated_` is only ever set by a controller that actually read the
  // health projection, so a grant can never originate here.
  //
  // This merge is currently inert: nothing in the TUI negotiates, so `negotiated_` is never set and no advertisement
  // exists to retain (the TUI offers both `/workspace` usages unconditionally — see `tui_controls.cpp`). It is kept
  // because it is a correctness fix against the wholesale overwrite in its own right, and because it is the
  // precondition for the M2 TUI-completions work, whose asynchronous negotiation publishes exactly the negotiated
  // snapshot this branch protects. Its regression test drives the reducer directly and still pins it.
  const auto retained_workspace_controls = result.daemon_.console_.workspace_controls_;
  result.daemon_.console_                = event.state_;
  if (!event.state_.workspace_controls_.negotiated_) {
    result.daemon_.console_.workspace_controls_ = retained_workspace_controls;
  }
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

constexpr auto maximum_model_catalog_rows = maximum_tui_model_catalog_page_size * maximum_tui_model_catalog_pages;
constexpr auto maximum_model_error_bytes  = std::size_t{1024U};

auto bounded_error(std::string_view message) -> std::string {
  return std::string(message.substr(0, maximum_model_error_bytes));
}

auto exact_identity(const tui_model_catalog_row& left, const tui_model_catalog_row& right) -> bool {
  return left.provider_ == right.provider_ && left.model_ == right.model_;
}

auto valid_row(const tui_model_catalog_row& row) -> bool {
  return !row.provider_.empty() && !row.model_.empty() && !row.state_.empty() && !row.reason_.empty();
}

auto valid_rows(std::span<const tui_model_catalog_row> rows) -> bool {
  if (rows.size() > maximum_model_catalog_rows || !std::ranges::all_of(rows, valid_row)) {
    return false;
  }
  for (std::size_t index = 0; index < rows.size(); ++index) {
    if (std::ranges::any_of(rows.subspan(index + 1U), [&](const auto& row) { return exact_identity(rows[index], row); })) {
      return false;
    }
  }
  return true;
}

auto valid_selection(const tui_model_selection& selection) -> bool {
  if (selection.revision_ == 0U) {
    return false;
  }
  if (selection.mode_ == "auto") {
    return !selection.provider_ && !selection.model_;
  }
  return selection.mode_ == "pinned" && selection.provider_ && !selection.provider_->empty() && selection.model_ &&
         !selection.model_->empty();
}

auto valid_projection(const tui_model_catalog_projection& projection) -> bool {
  return !projection.snapshot_key_.empty() && !projection.availability_evidence_.empty() && valid_rows(projection.rows_);
}

auto clear_staging(tui_model_picker_state& picker) -> void {
  picker.staged_rows_.clear();
  picker.staged_snapshot_key_.clear();
  picker.staged_catalog_sequence_ = 0U;
  picker.staged_availability_evidence_.clear();
  picker.staged_next_page_token_.clear();
  picker.staged_page_count_ = 0U;
}

auto fail_model_operation(tui_model_picker_state& picker, std::string_view message) -> void {
  picker.status_                = tui_model_picker_status::error;
  picker.error_                 = bounded_error(message);
  picker.active_operation_id_   = 0U;
  picker.active_operation_kind_ = tui_model_operation_kind::none;
  clear_staging(picker);
}

auto apply_model_operation_started(tui_state& result, const tui_model_operation_started_event& event) -> void {
  auto& picker = result.daemon_.model_picker_;
  if (event.operation_id_ == 0U || event.operation_id_ <= picker.latest_operation_id_ ||
      event.kind_ == tui_model_operation_kind::none) {
    return;
  }
  picker.latest_operation_id_   = event.operation_id_;
  picker.active_operation_id_   = event.operation_id_;
  picker.active_operation_kind_ = event.kind_;
  picker.error_.reset();
  picker.status_ = event.kind_ == tui_model_operation_kind::load_catalog      ? tui_model_picker_status::loading
                   : event.kind_ == tui_model_operation_kind::refresh_catalog ? tui_model_picker_status::refreshing
                                                                              : tui_model_picker_status::selecting;
  clear_staging(picker);
}

auto apply_model_catalog_page(tui_state& result, const tui_model_catalog_page_event& event) -> void {
  auto& picker = result.daemon_.model_picker_;
  if (event.operation_id_ != picker.active_operation_id_ ||
      (picker.active_operation_kind_ != tui_model_operation_kind::load_catalog &&
       picker.active_operation_kind_ != tui_model_operation_kind::refresh_catalog)) {
    return;
  }
  if (picker.staged_page_count_ >= maximum_tui_model_catalog_pages || event.rows_.size() > maximum_tui_model_catalog_page_size ||
      event.page_token_ != picker.staged_next_page_token_ ||
      (!event.next_page_token_.empty() && event.next_page_token_ == event.page_token_) || event.snapshot_key_.empty() ||
      event.availability_evidence_.empty()) {
    fail_model_operation(picker, "daemon returned an invalid or unbounded model catalog page");
    return;
  }
  if (picker.staged_page_count_ == 0U) {
    picker.staged_snapshot_key_          = event.snapshot_key_;
    picker.staged_catalog_sequence_      = event.catalog_sequence_;
    picker.staged_availability_evidence_ = event.availability_evidence_;
  } else if (event.snapshot_key_ != picker.staged_snapshot_key_ || event.catalog_sequence_ != picker.staged_catalog_sequence_ ||
             event.availability_evidence_ != picker.staged_availability_evidence_) {
    fail_model_operation(picker, "daemon mixed model catalog snapshot boundaries across pages");
    return;
  }
  if (!valid_rows(event.rows_)) {
    fail_model_operation(picker, "daemon returned an invalid model catalog row");
    return;
  }
  for (const auto& row : event.rows_) {
    if (std::ranges::any_of(picker.staged_rows_, [&](const auto& staged) { return exact_identity(row, staged); })) {
      fail_model_operation(picker, "daemon repeated an exact model identity across catalog pages");
      return;
    }
  }
  if (picker.staged_rows_.size() + event.rows_.size() > maximum_model_catalog_rows) {
    fail_model_operation(picker, "daemon model catalog exceeded the client row bound");
    return;
  }
  picker.staged_rows_.insert(picker.staged_rows_.end(), event.rows_.begin(), event.rows_.end());
  picker.staged_next_page_token_ = event.next_page_token_;
  ++picker.staged_page_count_;
  if (!event.next_page_token_.empty()) {
    return;
  }
  picker.visible_catalog_         = {.rows_                  = std::move(picker.staged_rows_),
                                     .snapshot_key_          = std::move(picker.staged_snapshot_key_),
                                     .catalog_sequence_      = picker.staged_catalog_sequence_,
                                     .availability_evidence_ = std::move(picker.staged_availability_evidence_)};
  picker.catalog_reload_required_ = picker.announced_catalog_sequence_ > picker.visible_catalog_.catalog_sequence_;
  picker.status_                  = tui_model_picker_status::ready;
  picker.error_.reset();
  picker.active_operation_id_   = 0U;
  picker.active_operation_kind_ = tui_model_operation_kind::none;
  clear_staging(picker);
}

auto apply_model_selection(tui_state& result, const tui_model_selection_committed_event& event) -> void {
  auto& picker = result.daemon_.model_picker_;
  if (event.operation_id_ != picker.active_operation_id_ ||
      picker.active_operation_kind_ != tui_model_operation_kind::select_model) {
    return;
  }
  const auto expected_revision = picker.selection_ ? picker.selection_->revision_ + 1U : 1U;
  if (!valid_selection(event.selection_) || event.selection_.revision_ != expected_revision) {
    fail_model_operation(picker, "daemon returned an invalid model selection revision");
    return;
  }
  picker.selection_ = event.selection_;
  picker.status_    = tui_model_picker_status::ready;
  picker.error_.reset();
  picker.active_operation_id_                    = 0U;
  picker.active_operation_kind_                  = tui_model_operation_kind::none;
  result.presentation_.model_picker_open_        = false;
  result.presentation_.model_picker_detail_open_ = false;
}

auto apply_model_revision(tui_state& result, const tui_model_catalog_revision_event& event) -> void {
  auto& picker = result.daemon_.model_picker_;
  if (event.sequence_ == 0U || event.sequence_ <= picker.announced_catalog_sequence_) {
    return;
  }
  picker.announced_catalog_sequence_ = event.sequence_;
  picker.catalog_reload_required_    = event.sequence_ > picker.visible_catalog_.catalog_sequence_;
}

auto apply_model_rehydrated(tui_state& result, const tui_model_rehydrated_event& event) -> void {
  auto& picker = result.daemon_.model_picker_;
  if (!valid_projection(event.catalog_) || !valid_selection(event.selection_)) {
    fail_model_operation(picker, "daemon returned invalid model picker rehydration state");
    return;
  }
  picker.visible_catalog_            = event.catalog_;
  picker.selection_                  = event.selection_;
  picker.announced_catalog_sequence_ = std::max(picker.announced_catalog_sequence_, event.catalog_.catalog_sequence_);
  picker.catalog_reload_required_    = picker.announced_catalog_sequence_ > event.catalog_.catalog_sequence_;
  picker.status_                     = tui_model_picker_status::ready;
  picker.error_.reset();
  picker.active_operation_id_   = 0U;
  picker.active_operation_kind_ = tui_model_operation_kind::none;
  clear_staging(picker);
}

auto apply_model_error(tui_state& result, const tui_model_operation_error_event& event) -> void {
  auto& picker = result.daemon_.model_picker_;
  if (event.operation_id_ == picker.active_operation_id_) {
    fail_model_operation(picker, event.message_.empty() ? "model operation failed" : event.message_);
  }
}

auto apply_model_cancelled(tui_state& result, const tui_model_operation_cancelled_event& event) -> void {
  auto& picker = result.daemon_.model_picker_;
  if (event.operation_id_ != picker.active_operation_id_) {
    return;
  }
  picker.status_ = picker.visible_catalog_.snapshot_key_.empty() ? tui_model_picker_status::idle : tui_model_picker_status::ready;
  picker.error_.reset();
  picker.active_operation_id_   = 0U;
  picker.active_operation_kind_ = tui_model_operation_kind::none;
  clear_staging(picker);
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
        } else if constexpr (std::same_as<event_type, tui_model_operation_started_event>) {
          apply_model_operation_started(result, value);
        } else if constexpr (std::same_as<event_type, tui_model_catalog_page_event>) {
          apply_model_catalog_page(result, value);
        } else if constexpr (std::same_as<event_type, tui_model_selection_committed_event>) {
          apply_model_selection(result, value);
        } else if constexpr (std::same_as<event_type, tui_model_catalog_revision_event>) {
          apply_model_revision(result, value);
        } else if constexpr (std::same_as<event_type, tui_model_rehydrated_event>) {
          apply_model_rehydrated(result, value);
        } else if constexpr (std::same_as<event_type, tui_model_operation_error_event>) {
          apply_model_error(result, value);
        } else if constexpr (std::same_as<event_type, tui_model_operation_cancelled_event>) {
          apply_model_cancelled(result, value);
        }
      },
      event);
  return result;
}

} // namespace centurion::cli
