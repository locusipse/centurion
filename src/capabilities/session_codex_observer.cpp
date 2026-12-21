/// @file
/// @brief Identifies the pinned composer's frame and rejects known decision surfaces.
module centurion.capabilities.session_codex_observer;

import std;

namespace centurion::capabilities::session_codex_observer {
namespace {

constexpr auto composer = "› Ask Codex to do anything";
constexpr auto rule     = std::string_view{"─"};

constexpr auto overlays = std::array{
    "Choose how you want to use Codex.",
    "Sign in with ChatGPT",
    "Do you trust the contents of this directory?",
    "Do you trust this folder",
    "Do you trust the contents of this folder?",
    "Do you want to run this command?",
    "Would you like to run the following command?",
    "Yes, and don't ask again",
    "No, and tell Codex what to do differently",
    "Press enter to continue",
};

auto trim_end(std::string_view row) -> std::string_view {
  auto const end = row.find_last_not_of(" \t\r");
  return end == row.npos ? std::string_view{} : row.substr(0, end + 1);
}

auto rule_row(std::string_view row) -> bool {
  if (row.size() < 10 * rule.size() || row.size() % rule.size() != 0) {
    return false;
  }
  while (row.starts_with(rule)) {
    row.remove_prefix(rule.size());
  }
  return row.empty();
}

auto fixture_footer(std::string_view row, bool allow_title) -> bool {
  constexpr auto prefix  = std::string_view{"  "};
  constexpr auto fixture = std::string_view{" · /fixture"};
  auto const     at      = row.find(fixture);
  if (!row.starts_with(prefix) || at == row.npos || at <= prefix.size() || at - prefix.size() > 64) {
    return false;
  }
  auto const title = row.substr(at + fixture.size());
  if (!title.empty() && (!allow_title || !title.starts_with(" · ") || title.size() > 160)) {
    return false;
  }
  auto const model = row.substr(prefix.size(), at - prefix.size());
  return std::ranges::all_of(model, [](char ch) {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' ||
           ch == ' ';
  });
}

auto shortcut_footer(std::string_view row) -> bool {
  constexpr auto shortcuts = std::string_view{"  ← for agents · ? for shortcuts"};
  if (!row.starts_with(shortcuts)) {
    return false;
  }
  row.remove_prefix(shortcuts.size());
  auto const note = row.find_first_not_of(' ');
  if (note == row.npos) {
    return true;
  }
  row.remove_prefix(note);
  constexpr auto warning = std::string_view{"⚠ "};
  if (!row.starts_with(warning)) {
    return false;
  }
  row.remove_prefix(warning.size());
  auto const end = row.find_first_not_of("0123456789");
  return end != 0 && end != row.npos &&
         (row.substr(end) == " warning · f2 to view" || row.substr(end) == " warnings · f2 to view");
}

} // namespace

auto classify(std::string_view text, std::optional<std::size_t> column, std::optional<std::size_t> row, bool allow_title)
    -> screen_state {
  if (text.size() > 16 * 1024) {
    return screen_state::unverified;
  }
  if (std::ranges::any_of(overlays, [text](std::string_view overlay) { return text.contains(overlay); })) {
    return screen_state::blocked;
  }
  if (!row || column != 2) {
    return screen_state::unverified;
  }
  auto lines = std::vector<std::string_view>{};
  for (auto const line : text | std::views::split('\n')) {
    lines.push_back(trim_end(std::string_view{line.begin(), line.end()}));
  }
  while (!lines.empty() && lines.back().empty()) {
    lines.pop_back();
  }
  if (lines.size() < 5 || *row != lines.size() - 4) {
    return screen_state::unverified;
  }
  auto const top = lines[*row - 1];
  if (lines[*row] == composer && top == lines[*row + 1] && rule_row(top) && fixture_footer(lines[*row + 2], allow_title) &&
      shortcut_footer(lines.back())) {
    return screen_state::composer;
  }
  return screen_state::unverified;
}

auto project(std::string_view text, std::string_view prompt) -> std::optional<std::string> {
  if (text.size() > 16 * 1024) {
    return std::nullopt;
  }
  auto       safe       = std::string{};
  auto       visible    = false;
  auto const prompt_row = std::string("› ") + std::string(prompt);
  for (auto const view : text | std::views::split('\n')) {
    auto const row = trim_end(std::string_view{view.begin(), view.end()});
    if (row == "  >_ OpenAI Codex (v0.174.0)" || row == "     /fixture" || row == composer || row == prompt_row ||
        row == "  ? for shortcuts" || rule_row(row)) {
      safe.append(row);
      visible = true;
    } else if (fixture_footer(row, true)) {
      safe.append("  /fixture");
      visible = true;
    } else if (shortcut_footer(row)) {
      safe.append("  ← for agents · ? for shortcuts");
      visible = true;
    }
    safe.push_back('\n');
  }
  return visible ? std::optional{std::move(safe)} : std::nullopt;
}

auto readiness::observe(screen_state screen, bool authenticated, std::chrono::steady_clock::time_point now) -> bool {
  _blocked = _blocked || screen == screen_state::blocked;
  if (_blocked || !authenticated || screen != screen_state::composer) {
    _since.reset();
    return false;
  }
  if (!_since || now < _last || now - _last > std::chrono::milliseconds{250}) {
    _since = now;
  }
  _last = now;
  return now - *_since >= std::chrono::milliseconds{750};
}

auto readiness::blocked() const noexcept -> bool {
  return _blocked;
}

} // namespace centurion::capabilities::session_codex_observer
