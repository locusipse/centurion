/// @file
/// @brief Recordings of model turns (ADR-0124): the key a turn is matched by, the recordings file, and the turns of an
/// effect log as a recordings file.
///
/// A recording is one `turn.call`: its input and the result it returned, as the effect log holds them. The key is the
/// SHA-256 of the input as canonical JSON (keys sorted, minified) without `max_budget_usd` and `deadline_ms`, which bound
/// a call and do not shape the reply. The file is JSON lines, one recording each, sorted by key and unique, so a refresh
/// gives a stable diff. This module holds the pure parts; the replay capability that answers from a file is
/// `centurion.host.replay`, and `centurion recording export` is a command over `export_turns`.
export module centurion.host.recording;

import std;

namespace centurion::host::recording {

/// The `schema` of every line of a recordings file.
export inline constexpr std::string_view schema = "centurion.recording.v1";
/// Bytes of a recordings file, at most.
export inline constexpr std::size_t max_file_bytes = std::size_t{128} * 1024U * 1024U;
/// Recordings in one file, at most.
export inline constexpr std::size_t max_recordings = 65'536;

/// One recorded turn.
export struct entry {
  std::string input_sha256_; ///< The key: `input_digest` of `input_`, 64 lowercase hexadecimal digits.
  std::string input_;        ///< The turn's input as the effect log holds it, minified.
  std::string result_;       ///< The turn's result as the effect log holds it, minified.
};

/// The recordings of one eval: entries sorted by key, each key once.
export struct file {
  std::vector<entry> entries_; ///< Sorted by `input_sha256_`, unique.

  /// Finds the recording of a turn.
  /// @param digest The turn's key.
  /// @return The entry, or null when the file holds none.
  [[nodiscard]] auto find(std::string_view digest) const -> entry const*;
};

/// Hashes a turn's input as canonical JSON (keys sorted at every level, minified), leaving out the top-level
/// `max_budget_usd` and `deadline_ms`.
/// @param input_json The turn's input, a JSON object.
/// @return The lowercase SHA-256, or a fixed reason when the input is not a JSON object.
export [[nodiscard]] auto input_digest(std::string_view input_json) -> std::expected<std::string, std::string>;

/// Builds a file from entries: checks each (its key is the digest of its input, its input and result are JSON objects),
/// sorts them by key and refuses a key that appears twice.
/// @param entries The entries, in any order.
/// @return The file, or a reason that names the entry.
export [[nodiscard]] auto make(std::vector<entry> entries) -> std::expected<file, std::string>;

/// Reads a recordings file's text: one `centurion.recording.v1` object per line, blank lines ignored. A line may come in any
/// order; the file is sorted when it is read.
/// @param text The file's text.
/// @return The file, or a reason that names the line.
export [[nodiscard]] auto parse(std::string_view text) -> std::expected<file, std::string>;

/// Writes a file as text: one line per entry, sorted by key, each ending in a newline. An empty file is empty text.
/// @param recordings The file.
/// @return The text.
export [[nodiscard]] auto render(file const& recordings) -> std::string;

/// Reads and parses a recordings file.
/// @param path The file.
/// @return The file, or a reason that names the path and, for a bad line, the line.
export [[nodiscard]] auto load(std::filesystem::path const& path) -> std::expected<file, std::string>;

/// Writes a recordings file: to a sibling file first, then renamed over @p path, so a reader never sees half a file. The
/// directory must exist.
/// @param path The file.
/// @param recordings What it holds.
/// @return Success, or the reason it could not be written.
export [[nodiscard]] auto save(std::filesystem::path const& path, file const& recordings) -> std::expected<void, std::string>;

/// One `turn.call` of an effect log, as `centurion recording export` reads it.
export struct logged_turn {
  std::string                run_id_;      ///< The run that made the call.
  std::string                activity_id_; ///< The activity that made it.
  std::string                capture_;     ///< `full`, `metadata`, `ceiling` or `pruned`.
  std::optional<std::string> input_;       ///< The recorded input, when it was kept.
  std::optional<std::string> output_;      ///< The recorded result, when it was kept.
};

/// The recordings of an effect log's finished turns.
export struct exported {
  file        recordings_;      ///< Sorted and unique.
  std::size_t turns_{};         ///< The finished turns read.
  std::size_t repeated_{};      ///< Turns whose key an earlier turn had; the first is kept.
  std::size_t contradicting_{}; ///< Repeats whose result differed from the first's.
};

/// Turns the finished `turn.call` rows of a run tree into recordings. A row recorded without its payloads (`capture` other
/// than `full`, or an input or output missing) is refused by name, never left out. When several turns share a key the first
/// in @p turns is kept.
/// @param turns The tree's finished turns, in the order they were made.
/// @return The recordings, or a reason naming the first turn that cannot be exported and how many cannot.
export [[nodiscard]] auto export_turns(std::span<logged_turn const> turns) -> std::expected<exported, std::string>;

} // namespace centurion::host::recording
