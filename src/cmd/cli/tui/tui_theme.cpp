/**
 * @file
 * @brief Implements the built-in TUI theme catalog and configuration lookup.
 *
 * Theme identifiers resolve to stable palettes used only by terminal rendering; configuration failures fall back
 * deterministically without affecting console or daemon state.
 * @see centurion.cli.tui_theme
 * @see centurion.cli.tui_view
 */
module centurion.cli.tui_theme;

import std;

namespace centurion::cli {
namespace {

constexpr auto rgb(std::uint32_t value) -> tui_rgb {
  return {.red_   = static_cast<std::uint8_t>((value >> 16U) & 0xffU),
          .green_ = static_cast<std::uint8_t>((value >> 8U) & 0xffU),
          .blue_  = static_cast<std::uint8_t>(value & 0xffU)};
}

// Palettes are mapped from the upstream repositories at these revisions:
// catppuccin/nvim 05e8787, rebelot/kanagawa.nvim bb85e4b,
// rose-pine/neovim ff48305, and folke/tokyonight.nvim cdc07ac.
constexpr std::array themes{
    tui_theme{"darkened", "Darkened", "Centurion", false, rgb(0x16181c), rgb(0x16181c), rgb(0x222428), rgb(0x23262c),
              rgb(0xffffff), rgb(0x7e828b), rgb(0x646870), rgb(0x4c5058), rgb(0x4be1be), rgb(0x76adff), rgb(0x4be1be),
              rgb(0xf1c25c), rgb(0xeb7070)},

    tui_theme{"catppuccin-latte", "Catppuccin Latte", "Catppuccin", true, rgb(0xeff1f5), rgb(0xe6e9ef), rgb(0xe6e9ef),
              rgb(0xdce0e8), rgb(0x4c4f69), rgb(0x6c6f85), rgb(0x8c8fa1), rgb(0xacb0be), rgb(0x8839ef), rgb(0x1e66f5),
              rgb(0x40a02b), rgb(0xdf8e1d), rgb(0xd20f39)},
    tui_theme{"catppuccin-frappe", "Catppuccin Frappé", "Catppuccin", false, rgb(0x303446), rgb(0x292c3c), rgb(0x414559),
              rgb(0x51576d), rgb(0xc6d0f5), rgb(0xa5adce), rgb(0x838ba7), rgb(0x626880), rgb(0xca9ee6), rgb(0x8caaee),
              rgb(0xa6d189), rgb(0xe5c890), rgb(0xe78284)},
    tui_theme{"catppuccin-macchiato", "Catppuccin Macchiato", "Catppuccin", false, rgb(0x24273a), rgb(0x1e2030), rgb(0x363a4f),
              rgb(0x494d64), rgb(0xcad3f5), rgb(0xa5adcb), rgb(0x8087a2), rgb(0x5b6078), rgb(0xc6a0f6), rgb(0x8aadf4),
              rgb(0xa6da95), rgb(0xeed49f), rgb(0xed8796)},
    tui_theme{"catppuccin-mocha", "Catppuccin Mocha", "Catppuccin", false, rgb(0x1e1e2e), rgb(0x181825), rgb(0x313244),
              rgb(0x45475a), rgb(0xcdd6f4), rgb(0xa6adc8), rgb(0x7f849c), rgb(0x585b70), rgb(0xcba6f7), rgb(0x89b4fa),
              rgb(0xa6e3a1), rgb(0xf9e2af), rgb(0xf38ba8)},

    tui_theme{"kanagawa-wave", "Kanagawa Wave", "Kanagawa", false, rgb(0x1f1f28), rgb(0x181820), rgb(0x2a2a37), rgb(0x363646),
              rgb(0xdcd7ba), rgb(0xc8c093), rgb(0x727169), rgb(0x54546d), rgb(0x98bb6c), rgb(0x7e9cd8), rgb(0x98bb6c),
              rgb(0xff9e3b), rgb(0xe82424)},
    tui_theme{"kanagawa-dragon", "Kanagawa Dragon", "Kanagawa", false, rgb(0x181616), rgb(0x12120f), rgb(0x282727), rgb(0x393836),
              rgb(0xc5c9c5), rgb(0xa6a69c), rgb(0x737c73), rgb(0x625e5a), rgb(0x8a9a7b), rgb(0x8ba4b0), rgb(0x87a987),
              rgb(0xc4b28a), rgb(0xc4746e)},
    tui_theme{"kanagawa-lotus", "Kanagawa Lotus", "Kanagawa", true, rgb(0xf2ecbc), rgb(0xdcd5ac), rgb(0xe7dba0), rgb(0xe4d794),
              rgb(0x545464), rgb(0x43436c), rgb(0x716e61), rgb(0xa09cac), rgb(0x6f894e), rgb(0x4d699b), rgb(0x6f894e),
              rgb(0xe98a00), rgb(0xe82424)},

    tui_theme{"rose-pine-main", "Rosé Pine", "Rosé Pine", false, rgb(0x191724), rgb(0x16141f), rgb(0x1f1d2e), rgb(0x26233a),
              rgb(0xe0def4), rgb(0x908caa), rgb(0x6e6a86), rgb(0x524f67), rgb(0xc4a7e7), rgb(0x9ccfd8), rgb(0x95b1ac),
              rgb(0xf6c177), rgb(0xeb6f92)},
    tui_theme{"rose-pine-moon", "Rosé Pine Moon", "Rosé Pine", false, rgb(0x232136), rgb(0x1f1d30), rgb(0x2a273f), rgb(0x393552),
              rgb(0xe0def4), rgb(0x908caa), rgb(0x6e6a86), rgb(0x56526e), rgb(0xc4a7e7), rgb(0x9ccfd8), rgb(0x95b1ac),
              rgb(0xf6c177), rgb(0xeb6f92)},
    tui_theme{"rose-pine-dawn", "Rosé Pine Dawn", "Rosé Pine", true, rgb(0xfaf4ed), rgb(0xf8f0e7), rgb(0xfffaf3), rgb(0xf2e9e1),
              rgb(0x464261), rgb(0x797593), rgb(0x9893a5), rgb(0xcecacd), rgb(0x907aa9), rgb(0x286983), rgb(0x6d8f89),
              rgb(0xea9d34), rgb(0xb4637a)},

    tui_theme{"tokyonight-night", "Tokyo Night", "Tokyo Night", false, rgb(0x1a1b26), rgb(0x16161e), rgb(0x24283b), rgb(0x292e42),
              rgb(0xc0caf5), rgb(0xa9b1d6), rgb(0x565f89), rgb(0x3b4261), rgb(0xbb9af7), rgb(0x7aa2f7), rgb(0x9ece6a),
              rgb(0xe0af68), rgb(0xf7768e)},
    tui_theme{"tokyonight-storm", "Tokyo Night Storm", "Tokyo Night", false, rgb(0x24283b), rgb(0x1f2335), rgb(0x292e42),
              rgb(0x3b4261), rgb(0xc0caf5), rgb(0xa9b1d6), rgb(0x565f89), rgb(0x545c7e), rgb(0xbb9af7), rgb(0x7aa2f7),
              rgb(0x9ece6a), rgb(0xe0af68), rgb(0xf7768e)},
    tui_theme{"tokyonight-day", "Tokyo Night Day", "Tokyo Night", true, rgb(0xe1e2e7), rgb(0xd5d6db), rgb(0xd8dae2),
              rgb(0xb7c1e3), rgb(0x3760bf), rgb(0x6172b0), rgb(0x8990b3), rgb(0xa8aecb), rgb(0x9854f1), rgb(0x2e7de9),
              rgb(0x587539), rgb(0xa27629), rgb(0xf52a65)},
    tui_theme{"tokyonight-moon", "Tokyo Night Moon", "Tokyo Night", false, rgb(0x222436), rgb(0x1e2030), rgb(0x2f334d),
              rgb(0x3b4261), rgb(0xc8d3f5), rgb(0x828bb8), rgb(0x636da6), rgb(0x545c7e), rgb(0xc099ff), rgb(0x82aaff),
              rgb(0xc3e88d), rgb(0xffc777), rgb(0xff757f)},
};

auto known_theme(std::string_view id) -> bool {
  return std::ranges::find(themes, id, &tui_theme::id_) != themes.end();
}

auto parse_theme_id(std::string_view json) -> std::optional<std::string> {
  constexpr std::string_view key          = "\"theme\"";
  const auto                 key_position = json.find(key);
  if (key_position == std::string_view::npos) {
    return std::nullopt;
  }
  const auto colon = json.find(':', key_position + key.size());
  if (colon == std::string_view::npos) {
    return std::nullopt;
  }
  auto quote = colon + 1;
  while (quote < json.size() && (json[quote] == ' ' || json[quote] == '\t' || json[quote] == '\r' || json[quote] == '\n')) {
    ++quote;
  }
  if (quote == json.size() || json[quote] != '"') {
    return std::nullopt;
  }
  const auto end = json.find('"', quote + 1);
  if (end == std::string_view::npos) {
    return std::nullopt;
  }
  return std::string(json.substr(quote + 1, end - quote - 1));
}

} // namespace

auto tui_theme_catalog() noexcept -> std::span<const tui_theme> {
  return themes;
}

auto resolve_tui_theme(std::string_view id) noexcept -> const tui_theme& {
  const auto found = std::ranges::find(themes, id, &tui_theme::id_);
  return found == themes.end() ? themes.front() : *found;
}

auto load_tui_theme_id(const std::filesystem::path& config_directory) -> std::string {
  std::ifstream input(config_directory / "tui.json", std::ios::binary);
  if (!input) {
    return std::string(themes.front().id_);
  }
  const std::string contents(std::istreambuf_iterator<char>(input), {});
  const auto        id = parse_theme_id(contents);
  return id && known_theme(*id) ? *id : std::string(themes.front().id_);
}

auto save_tui_theme_id(const std::filesystem::path& config_directory, std::string_view id) -> std::expected<void, std::string> {
  if (!known_theme(id)) {
    return std::unexpected(std::format("unknown TUI theme '{}'", id));
  }
  std::error_code error;
  std::filesystem::create_directories(config_directory, error);
  if (error) {
    return std::unexpected(std::format("could not create theme settings directory: {}", error.message()));
  }
  std::filesystem::permissions(config_directory, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace,
                               error);
  if (error) {
    return std::unexpected(std::format("could not secure theme settings directory: {}", error.message()));
  }
  const auto destination = config_directory / "tui.json";
  const auto temporary   = config_directory / "tui.json.tmp";
  {
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output || !(output << std::format("{{\n  \"theme\": \"{}\"\n}}\n", id))) {
      return std::unexpected("could not write temporary theme settings");
    }
  }
  std::filesystem::permissions(temporary, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::replace, error);
  if (error) {
    std::filesystem::remove(temporary);
    return std::unexpected(std::format("could not secure theme settings: {}", error.message()));
  }
  std::filesystem::rename(temporary, destination, error);
  if (error) {
    std::filesystem::remove(destination, error);
    error.clear();
    std::filesystem::rename(temporary, destination, error);
  }
  if (error) {
    std::filesystem::remove(temporary);
    return std::unexpected(std::format("could not install theme settings: {}", error.message()));
  }
  return {};
}

} // namespace centurion::cli
