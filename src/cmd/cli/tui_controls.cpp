module centurion.cli.tui_controls;

import centurion.cli.console_controller;
import centurion.cli.local_controls;
import centurion.cli.tui_theme;
import std;

namespace centurion::cli {
namespace {

constexpr std::size_t compact_columns = 80;
constexpr std::size_t compact_rows    = 18;

struct decoded_character {
  char32_t    value_{};
  std::size_t bytes_{1};
  bool        valid_{};
};

auto decode_character(std::string_view text, std::size_t offset) -> decoded_character {
  const auto first = static_cast<unsigned char>(text[offset]);
  if (first < 0x80U) {
    return {.value_ = first, .bytes_ = 1, .valid_ = true};
  }
  std::size_t length{};
  char32_t    value{};
  char32_t    minimum{};
  if ((first & 0xe0U) == 0xc0U) {
    length  = 2;
    value   = first & 0x1fU;
    minimum = 0x80U;
  } else if ((first & 0xf0U) == 0xe0U) {
    length  = 3;
    value   = first & 0x0fU;
    minimum = 0x800U;
  } else if ((first & 0xf8U) == 0xf0U) {
    length  = 4;
    value   = first & 0x07U;
    minimum = 0x10000U;
  } else {
    return {};
  }
  if (offset + length > text.size()) {
    return {};
  }
  for (std::size_t index = 1; index < length; ++index) {
    const auto byte = static_cast<unsigned char>(text[offset + index]);
    if ((byte & 0xc0U) != 0x80U) {
      return {};
    }
    value = (value << 6U) | (byte & 0x3fU);
  }
  const auto surrogate = value >= 0xd800U && value <= 0xdfffU;
  if (value < minimum || value > 0x10ffffU || surrogate) {
    return {};
  }
  return {.value_ = value, .bytes_ = length, .valid_ = true};
}

auto extends_grapheme(char32_t value) -> bool {
  return value == 0x200d || (value >= 0x0300 && value <= 0x036f) || (value >= 0x0483 && value <= 0x0489) ||
         (value >= 0x0591 && value <= 0x05bd) || (value >= 0x05bf && value <= 0x05c7) || (value >= 0x0610 && value <= 0x061a) ||
         (value >= 0x064b && value <= 0x065f) || value == 0x0670 || (value >= 0x06d6 && value <= 0x06ed) || value == 0x0711 ||
         (value >= 0x0730 && value <= 0x074a) || (value >= 0x07a6 && value <= 0x07b0) || (value >= 0x07eb && value <= 0x07f3) ||
         (value >= 0x0816 && value <= 0x082d) || (value >= 0x0859 && value <= 0x085b) || (value >= 0x08d3 && value <= 0x0903) ||
         (value >= 0x093a && value <= 0x094f) || (value >= 0x0951 && value <= 0x0957) || (value >= 0x0962 && value <= 0x0963) ||
         (value >= 0x1ab0 && value <= 0x1aff) || (value >= 0x1dc0 && value <= 0x1dff) || (value >= 0x20d0 && value <= 0x20ff) ||
         (value >= 0xfe00 && value <= 0xfe0f) || (value >= 0xfe20 && value <= 0xfe2f) || (value >= 0x1f3fb && value <= 0x1f3ff) ||
         (value >= 0xe0100 && value <= 0xe01ef);
}

auto next_grapheme(std::string_view text, std::size_t begin) -> std::size_t {
  begin = std::min(begin, text.size());
  if (begin == text.size()) {
    return begin;
  }
  const auto first     = decode_character(text, begin);
  auto       end       = begin + first.bytes_;
  auto       join_next = first.valid_ && first.value_ == 0x200d;
  while (end < text.size()) {
    const auto next = decode_character(text, end);
    if (!join_next && (!next.valid_ || !extends_grapheme(next.value_))) {
      break;
    }
    join_next = next.valid_ && next.value_ == 0x200d;
    end += next.bytes_;
  }
  return end;
}

auto previous_grapheme(std::string_view text, std::size_t cursor) -> std::size_t {
  cursor = std::min(cursor, text.size());
  std::size_t previous{};
  for (std::size_t offset = 0; offset < cursor;) {
    previous        = offset;
    const auto next = next_grapheme(text, offset);
    offset          = std::min(next, cursor);
  }
  return previous;
}

auto clear_completions(tui_presentation_state& state) -> void {
  state.completions_.clear();
  state.completion_index_ = 0;
}

auto focus_delta(tui_focus focus, int delta) -> tui_focus {
  constexpr auto count = static_cast<int>(tui_focus::interactions) + 1;
  auto           index = static_cast<int>(focus);
  index                = (index + delta + count) % count;
  return static_cast<tui_focus>(index);
}

auto selected_run(const tui_state& state) -> std::optional<std::string_view> {
  if (state.presentation_.selected_run_id_) {
    return *state.presentation_.selected_run_id_;
  }
  if (!state.daemon_.console_.linked_runs_.empty()) {
    return state.daemon_.console_.linked_runs_.front().run_id_;
  }
  return std::nullopt;
}

auto select_run(tui_state& state, int delta) -> void {
  const auto& runs = state.daemon_.console_.linked_runs_;
  if (runs.empty()) {
    state.presentation_.selected_run_id_.reset();
    return;
  }
  auto found = state.presentation_.selected_run_id_
                   ? std::ranges::find(runs, *state.presentation_.selected_run_id_, &console_run_view::run_id_)
                   : runs.end();
  auto index = found == runs.end() ? std::size_t{} : static_cast<std::size_t>(std::distance(runs.begin(), found));
  if (delta < 0) {
    index = index == 0 ? runs.size() - 1 : index - 1;
  } else {
    index = (index + 1) % runs.size();
  }
  state.presentation_.selected_run_id_ = runs[index].run_id_;
}

auto select_session(tui_state& state, int delta) -> void {
  const auto size = state.daemon_.console_.sessions_.size();
  if (size == 0) {
    state.presentation_.selected_session_index_ = 0;
    return;
  }
  auto& index = state.presentation_.selected_session_index_;
  index       = std::min(index, size - 1);
  if (delta < 0) {
    index = index == 0 ? size - 1 : index - 1;
  } else {
    index = (index + 1) % size;
  }
}

auto interaction_ids(const tui_state& state) -> std::vector<std::string_view> {
  std::vector<std::string_view> result;
  for (const auto& entry : state.daemon_.console_.transcript_) {
    for (const auto& identifier : entry.pending_interaction_ids_) {
      if (std::ranges::find(result, identifier) == result.end()) {
        result.push_back(identifier);
      }
    }
  }
  return result;
}

auto select_interaction(tui_state& state, int delta) -> void {
  const auto identifiers = interaction_ids(state);
  if (identifiers.empty()) {
    state.presentation_.selected_interaction_id_.reset();
    return;
  }
  const auto found = state.presentation_.selected_interaction_id_
                         ? std::ranges::find(identifiers, *state.presentation_.selected_interaction_id_)
                         : identifiers.end();
  auto index = found == identifiers.end() ? std::size_t{} : static_cast<std::size_t>(std::distance(identifiers.begin(), found));
  if (found == identifiers.end()) {
    index = 0;
  } else if (delta < 0) {
    index = index == 0 ? identifiers.size() - 1 : index - 1;
  } else if (delta > 0) {
    index = (index + 1) % identifiers.size();
  }
  state.presentation_.selected_interaction_id_ = identifiers[index];
}

auto catalog_prefix(const console_view_state& console, std::string_view key) -> std::expected<std::string, std::string> {
  const auto found = std::ranges::find(console.commands_, key, &console_command_view::key_);
  if (found == console.commands_.end()) {
    return std::unexpected(std::format("daemon command '{}' is not advertised", key));
  }
  if (!found->available_) {
    return std::unexpected(found->required_capability_
                               ? std::format("daemon command '{}' requires {}", key, *found->required_capability_)
                               : std::format("daemon command '{}' is unavailable", key));
  }
  return std::format("/{}", std::views::join_with(found->path_, ' ') | std::ranges::to<std::string>());
}

auto run_intent(tui_state& state, std::string_view key) -> tui_controller_intent {
  const auto run = selected_run(state);
  if (!run) {
    state.presentation_.transient_error_ = "select a linked run first";
    return {};
  }
  const auto prefix = catalog_prefix(state.daemon_.console_, key);
  if (!prefix) {
    state.presentation_.transient_error_ = prefix.error();
    return {};
  }
  state.presentation_.transient_error_.reset();
  return {.kind_ = tui_intent_kind::submit_input, .value_ = std::format("{} {}", *prefix, *run)};
}

auto catalog_intent(tui_state& state, std::string_view key) -> tui_controller_intent {
  const auto prefix = catalog_prefix(state.daemon_.console_, key);
  if (!prefix) {
    state.presentation_.transient_error_ = prefix.error();
    return {};
  }
  state.presentation_.transient_error_.reset();
  return {.kind_ = tui_intent_kind::submit_input, .value_ = *prefix};
}

auto run_follow_intent(tui_state& state) -> tui_controller_intent {
  auto intent = run_intent(state, "run.follow");
  if (intent.kind_ != tui_intent_kind::none) {
    intent.value_ += " 0";
  }
  return intent;
}

auto apply_completion(tui_presentation_state& state) -> void {
  if (state.completions_.empty()) {
    return;
  }
  const auto& selected = state.completions_[std::min(state.completion_index_, state.completions_.size() - 1)];
  if (selected.starts_with('/')) {
    const auto placeholder = selected.find_first_of("<[");
    state.input_           = selected.substr(0, placeholder);
    while (!state.input_.empty() && state.input_.back() == ' ') {
      state.input_.pop_back();
    }
    if (placeholder != std::string::npos) {
      state.input_.push_back(' ');
    }
  } else {
    const auto separator = state.input_.find_last_of(" \t");
    state.input_.replace(separator == std::string::npos ? 0 : separator + 1,
                         separator == std::string::npos ? state.input_.size() : state.input_.size() - separator - 1, selected);
  }
  state.input_cursor_ = state.input_.size();
  clear_completions(state);
}

auto open_theme_picker(tui_presentation_state& state) -> void {
  const auto themes               = tui_theme_catalog();
  const auto found                = std::ranges::find(themes, state.theme_id_, &tui_theme::id_);
  state.theme_picker_index_       = found == themes.end() ? 0 : static_cast<std::size_t>(std::distance(themes.begin(), found));
  state.theme_picker_original_id_ = state.theme_id_;
  state.theme_picker_open_        = true;
}

auto move_theme_picker(tui_presentation_state& state, int delta) -> void {
  const auto themes = tui_theme_catalog();
  if (themes.empty()) {
    return;
  }
  if (delta < 0) {
    state.theme_picker_index_ = state.theme_picker_index_ == 0 ? themes.size() - 1 : state.theme_picker_index_ - 1;
  } else {
    state.theme_picker_index_ = (state.theme_picker_index_ + 1) % themes.size();
  }
  state.theme_id_ = themes[state.theme_picker_index_].id_;
}

auto reduce_theme_picker(tui_input_result& result, tui_focus& focus, const tui_input_event& event) -> bool {
  auto& view = result.state_.presentation_;
  if (!view.theme_picker_open_) {
    if (event.key_ == tui_key::theme_picker) {
      open_theme_picker(view);
      focus = tui_focus::input;
      return true;
    }
    return false;
  }
  if (event.key_ == tui_key::up || (event.key_ == tui_key::character && event.text_ == "k")) {
    move_theme_picker(view, -1);
  } else if (event.key_ == tui_key::down || (event.key_ == tui_key::character && event.text_ == "j")) {
    move_theme_picker(view, 1);
  } else if (event.key_ == tui_key::enter) {
    view.theme_picker_open_ = false;
    view.theme_picker_original_id_.clear();
    result.intent_ = {.kind_ = tui_intent_kind::persist_theme, .value_ = view.theme_id_};
  } else if (event.key_ == tui_key::previous_tab || event.key_ == tui_key::escape || event.key_ == tui_key::theme_picker) {
    view.theme_id_ = view.theme_picker_original_id_.empty() ? "darkened" : view.theme_picker_original_id_;
    view.theme_picker_original_id_.clear();
    view.theme_picker_open_ = false;
  }
  focus = tui_focus::input;
  return true;
}

} // namespace

auto tui_uses_compact_layout(const tui_state& state) noexcept -> bool {
  return state.presentation_.viewport_columns_ < compact_columns || state.presentation_.viewport_rows_ < compact_rows;
}

auto normalize_tui_terminal_input(std::string_view input) -> std::optional<tui_input_event> {
  if (input == "\x1d") {
    return tui_input_event(tui_key::next_tab);
  }
  if (input == "\x1b") {
    return tui_input_event(tui_key::previous_tab);
  }
  if (input == "\x1b[Z") {
    return tui_input_event(tui_key::complete_previous);
  }
  if (input == "\x09") {
    return tui_input_event(tui_key::complete);
  }
  if (input == "\x14") {
    return tui_input_event(tui_key::theme_picker);
  }
  if (input == "\x06") {
    return tui_input_event(tui_key::next_focus);
  }
  if (input == "\x02") {
    return tui_input_event(tui_key::previous_focus);
  }
  if (input == "\x0c") {
    return tui_input_event(tui_key::run_list);
  }
  if (input == "\x0f") {
    return tui_input_event(tui_key::run_show);
  }
  if (input == "\x07") {
    return tui_input_event(tui_key::run_follow);
  }
  if (input == "\x15") {
    return tui_input_event(tui_key::interaction_list);
  }
  return std::nullopt;
}

auto reduce_tui_input(const tui_state& state, tui_focus& focus, const tui_input_event& event) -> tui_input_result {
  auto  result = tui_input_result{.state_ = state, .intent_ = {}};
  auto& view   = result.state_.presentation_;
  if (reduce_theme_picker(result, focus, event)) {
    return result;
  }
  switch (event.key_) {
  case tui_key::character: {
    const auto cursor = std::min(view.input_cursor_, view.input_.size());
    view.input_.insert(cursor, event.text_);
    view.input_cursor_ = cursor + event.text_.size();
    clear_completions(view);
    break;
  }
  case tui_key::left:
    view.input_cursor_ = previous_grapheme(view.input_, view.input_cursor_);
    break;
  case tui_key::right:
    view.input_cursor_ = next_grapheme(view.input_, view.input_cursor_);
    break;
  case tui_key::backspace: {
    const auto previous = previous_grapheme(view.input_, view.input_cursor_);
    view.input_.erase(previous, view.input_cursor_ - previous);
    view.input_cursor_ = previous;
    clear_completions(view);
    break;
  }
  case tui_key::delete_forward:
    view.input_.erase(view.input_cursor_, next_grapheme(view.input_, view.input_cursor_) - view.input_cursor_);
    clear_completions(view);
    break;
  case tui_key::home:
    view.input_cursor_ = 0;
    break;
  case tui_key::end:
    view.input_cursor_ = view.input_.size();
    break;
  case tui_key::up:
    if (!view.completions_.empty()) {
      view.completion_index_ = view.completion_index_ == 0 ? view.completions_.size() - 1 : view.completion_index_ - 1;
    } else if (focus == tui_focus::sessions) {
      select_session(result.state_, -1);
    } else if (focus == tui_focus::runs) {
      select_run(result.state_, -1);
    } else if (focus == tui_focus::interactions) {
      select_interaction(result.state_, -1);
    } else if (focus == tui_focus::transcript) {
      ++view.transcript_scroll_;
      view.follow_transcript_ = false;
    }
    break;
  case tui_key::down:
    if (!view.completions_.empty()) {
      view.completion_index_ = (view.completion_index_ + 1) % view.completions_.size();
    } else if (focus == tui_focus::sessions) {
      select_session(result.state_, 1);
    } else if (focus == tui_focus::runs) {
      select_run(result.state_, 1);
    } else if (focus == tui_focus::interactions) {
      select_interaction(result.state_, 1);
    } else if (focus == tui_focus::transcript && view.transcript_scroll_ != 0) {
      --view.transcript_scroll_;
      view.follow_transcript_ = view.transcript_scroll_ == 0;
    }
    break;
  case tui_key::page_up:
    view.transcript_scroll_ += std::max<std::size_t>(1, view.viewport_rows_ / 2);
    view.follow_transcript_ = false;
    break;
  case tui_key::page_down:
    view.transcript_scroll_ = view.transcript_scroll_ > view.viewport_rows_ / 2
                                  ? view.transcript_scroll_ - std::max<std::size_t>(1, view.viewport_rows_ / 2)
                                  : 0;
    view.follow_transcript_ = view.transcript_scroll_ == 0;
    break;
  case tui_key::next_focus:
    focus = focus_delta(focus, 1);
    clear_completions(view);
    break;
  case tui_key::previous_focus:
    focus = focus_delta(focus, -1);
    clear_completions(view);
    break;
  case tui_key::next_tab:
  case tui_key::previous_tab:
    view.active_tab_ = view.active_tab_ == tui_tab::chat ? tui_tab::runs : tui_tab::chat;
    focus            = view.active_tab_ == tui_tab::chat ? tui_focus::input : tui_focus::runs;
    clear_completions(view);
    break;
  case tui_key::chat_tab:
    view.active_tab_ = tui_tab::chat;
    focus            = tui_focus::input;
    clear_completions(view);
    break;
  case tui_key::runs_tab:
    view.active_tab_ = tui_tab::runs;
    focus            = tui_focus::runs;
    clear_completions(view);
    break;
  case tui_key::complete:
    if (view.completions_.empty()) {
      view.completions_ = console_completions(result.state_.daemon_.console_.commands_, view.input_);
      auto workspace    = workspace_control_completions(view.input_);
      view.completions_.insert(view.completions_.end(), std::make_move_iterator(workspace.begin()),
                               std::make_move_iterator(workspace.end()));
      std::ranges::sort(view.completions_);
      auto local = local_control_completions(view.input_);
      view.completions_.insert(view.completions_.end(), std::make_move_iterator(local.begin()),
                               std::make_move_iterator(local.end()));
      std::ranges::sort(view.completions_);
      auto duplicates = std::ranges::unique(view.completions_);
      view.completions_.erase(duplicates.begin(), duplicates.end());
      view.completion_index_ = 0;
    } else {
      view.completion_index_ = (view.completion_index_ + 1) % view.completions_.size();
    }
    break;
  case tui_key::complete_previous:
    if (view.completions_.empty()) {
      view.completions_ = console_completions(result.state_.daemon_.console_.commands_, view.input_);
      auto workspace    = workspace_control_completions(view.input_);
      view.completions_.insert(view.completions_.end(), std::make_move_iterator(workspace.begin()),
                               std::make_move_iterator(workspace.end()));
      std::ranges::sort(view.completions_);
      auto local = local_control_completions(view.input_);
      view.completions_.insert(view.completions_.end(), std::make_move_iterator(local.begin()),
                               std::make_move_iterator(local.end()));
      std::ranges::sort(view.completions_);
      auto duplicates = std::ranges::unique(view.completions_);
      view.completions_.erase(duplicates.begin(), duplicates.end());
      view.completion_index_ = view.completions_.empty() ? 0 : view.completions_.size() - 1;
    } else {
      view.completion_index_ = view.completion_index_ == 0 ? view.completions_.size() - 1 : view.completion_index_ - 1;
    }
    break;
  case tui_key::theme_picker:
    std::unreachable();
  case tui_key::enter:
    if (!view.completions_.empty()) {
      apply_completion(view);
    } else if (focus == tui_focus::sessions && !result.state_.daemon_.console_.sessions_.empty()) {
      const auto index = std::min(view.selected_session_index_, result.state_.daemon_.console_.sessions_.size() - 1);
      result.intent_ = {.kind_ = tui_intent_kind::select_session, .value_ = result.state_.daemon_.console_.sessions_[index].id_};
    } else if (focus == tui_focus::interactions) {
      const auto prefix = catalog_prefix(result.state_.daemon_.console_, "interaction.answer");
      if (!prefix) {
        view.transient_error_ = prefix.error();
      } else if (!view.selected_interaction_id_) {
        select_interaction(result.state_, 0);
        if (!view.selected_interaction_id_) {
          view.transient_error_ = "select a pending interaction first";
          break;
        }
        view.input_        = std::format("{} {} ", *prefix, *view.selected_interaction_id_);
        view.input_cursor_ = view.input_.size();
        view.transient_error_.reset();
        focus = tui_focus::input;
      } else {
        view.input_        = std::format("{} {} ", *prefix, *view.selected_interaction_id_);
        view.input_cursor_ = view.input_.size();
        view.transient_error_.reset();
        focus = tui_focus::input;
      }
    } else if (focus == tui_focus::runs) {
      result.intent_ = run_intent(result.state_, "run.show");
    } else if (focus == tui_focus::input && !view.input_.empty()) {
      result.intent_ = {.kind_ =
                            is_local_detach_input(view.input_) ? tui_intent_kind::local_detach : tui_intent_kind::submit_input,
                        .value_ = view.input_};
      view.input_.clear();
      view.input_cursor_ = 0;
    }
    break;
  case tui_key::escape:
    clear_completions(view);
    view.transient_error_.reset();
    focus = tui_focus::input;
    break;
  case tui_key::run_list:
    result.intent_ = catalog_intent(result.state_, "run.list");
    break;
  case tui_key::run_show:
    result.intent_ = run_intent(result.state_, "run.show");
    break;
  case tui_key::run_follow:
    result.intent_ = run_follow_intent(result.state_);
    break;
  case tui_key::run_pause:
    result.intent_ = run_intent(result.state_, "run.pause");
    break;
  case tui_key::run_resume:
    result.intent_ = run_intent(result.state_, "run.resume");
    break;
  case tui_key::run_cancel:
    result.intent_ = run_intent(result.state_, "run.cancel");
    break;
  case tui_key::interaction_list:
    result.intent_ = catalog_intent(result.state_, "interaction.list");
    break;
  case tui_key::answer_interaction: {
    const auto prefix = catalog_prefix(result.state_.daemon_.console_, "interaction.answer");
    if (!prefix || event.text_.empty()) {
      view.transient_error_ = prefix ? "select a pending interaction first" : prefix.error();
      break;
    }
    view.selected_interaction_id_ = event.text_;
    view.input_                   = std::format("{} {} ", *prefix, event.text_);
    view.input_cursor_            = view.input_.size();
    view.transient_error_.reset();
    focus = tui_focus::input;
    break;
  }
  case tui_key::resize:
    view.viewport_columns_ = std::max<std::size_t>(1, event.columns_);
    view.viewport_rows_    = std::max<std::size_t>(1, event.rows_);
    break;
  }
  return result;
}

} // namespace centurion::cli
