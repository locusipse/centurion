/**
 * @file
 * @brief Defines terminal color themes and theme selection.
 *
 * Controls and rendering share these immutable palette values while the theme implementation owns catalog lookup and
 * user configuration resolution.
 * @see centurion.cli.tui_controls
 * @see centurion.cli.tui_view
 */
export module centurion.cli.tui_theme;

import std;

namespace centurion::cli {

/** @brief One terminal-independent 24-bit color. */
export struct tui_rgb {
  std::uint8_t red_{};   /**< Red channel. */
  std::uint8_t green_{}; /**< Green channel. */
  std::uint8_t blue_{};  /**< Blue channel. */
};

/** @brief Semantic color roles consumed by every TUI renderer surface. */
export struct tui_theme {
  std::string_view id_;         /**< Stable persistence identifier. */
  std::string_view name_;       /**< Human-readable picker label. */
  std::string_view family_;     /**< Upstream theme family or Centurion. */
  bool             light_{};    /**< Whether the palette uses a light base. */
  tui_rgb          background_; /**< Main canvas. */
  tui_rgb          header_;     /**< Header and status-line canvas. */
  tui_rgb          surface_;    /**< Raised row and user-message canvas. */
  tui_rgb          elevated_;   /**< Picker and selected-item canvas. */
  tui_rgb          text_;       /**< Primary copy. */
  tui_rgb          muted_;      /**< Secondary copy. */
  tui_rgb          subtle_;     /**< Placeholder and subdued copy. */
  tui_rgb          border_;     /**< Borders and separators. */
  tui_rgb          primary_;    /**< Brand and assistant accent. */
  tui_rgb          secondary_;  /**< Tabs and selections. */
  tui_rgb          success_;    /**< Connected and successful status. */
  tui_rgb          warning_;    /**< Actionable and pending status. */
  tui_rgb          error_;      /**< Failure and disconnected status. */
};

/** @brief Return the complete, stable picker catalog. @return All 15 shipped themes in display order. */
export auto tui_theme_catalog() noexcept -> std::span<const tui_theme>;

/**
 * @brief Resolve a theme identifier with the built-in Darked fallback.
 * @param id Stable theme identifier.
 * @return Matching theme, or Darkened when the identifier is unknown.
 */
export auto resolve_tui_theme(std::string_view id) noexcept -> const tui_theme&;

/**
 * @brief Load the persisted TUI theme from `<config-directory>/tui.json`.
 * @param config_directory Resolved Centurion configuration directory.
 * @return A known theme identifier; absent, malformed, unreadable, and unknown settings fall back to `darkened`.
 */
export auto load_tui_theme_id(const std::filesystem::path& config_directory) -> std::string;

/**
 * @brief Atomically persist a known TUI theme in `<config-directory>/tui.json`.
 * @param config_directory Resolved Centurion configuration directory.
 * @param id Known theme identifier.
 * @return Success, or a local filesystem diagnostic.
 */
export auto save_tui_theme_id(const std::filesystem::path& config_directory, std::string_view id)
    -> std::expected<void, std::string>;

} // namespace centurion::cli
