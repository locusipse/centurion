/**
 * @file
 * @brief Encodes captured command output into text that can safely become `result_json`.
 *
 * A command's output is BYTES. `result_json` is JSON, and the column carries a
 * `json_valid` CHECK. Between the two sits a conversion that must never fail,
 * because by the time it runs the command has already executed: refusing its
 * output would discard the only record of work that really happened, and would
 * turn "the tool printed a stray byte" into "the activity failed".
 *
 * So this encoder is total. Every byte sequence has an encoding, and what could
 * not be represented is stated rather than hidden:
 *
 *  - Invalid UTF-8 is replaced with U+FFFD and the stream is MARKED lossy, so a
 *    reader can tell a faithful transcript from a repaired one instead of
 *    trusting text that silently changed.
 *  - C0 control characters are escaped rather than passed through, so a
 *    transcript cannot smuggle terminal control sequences into whatever renders
 *    it later.
 *  - A byte ceiling never splits a character: truncation backs off to a
 *    character boundary, so a limit cannot manufacture the very invalid
 *    sequence this encoder would then have to repair.
 *
 * @see centurion.exec
 */
export module centurion.exec:encoding;

import std;

namespace centurion::exec {

/** @brief Whether a stream survived encoding intact. */
export enum class stream_encoding : std::uint8_t {
  utf8,       /**< Valid UTF-8 throughout; the text is exactly what the command wrote. */
  lossy_utf8, /**< At least one invalid sequence was replaced with U+FFFD. */
};

/** @brief One encoded output stream, and how faithfully it represents the bytes. */
export struct encoded_stream {
  /** @brief JSON-safe text: valid UTF-8, with C0 controls escaped. */
  std::string text_;
  /** @brief Whether anything had to be substituted to get there. */
  stream_encoding encoding_{stream_encoding::utf8};
  /** @brief Whether a byte ceiling cut this stream short. */
  bool truncated_{};
  /** @brief How many invalid byte sequences were replaced. */
  std::size_t replacements_{};
};

/**
 * @brief Encode one captured stream for `result_json`.
 * @param raw The bytes the command wrote, already subject to any byte ceiling.
 * @param truncated Whether the ceiling cut the stream short.
 * @return The encoded stream. This never fails.
 *
 * Tab, newline and carriage return survive as themselves: they are structure
 * in a transcript, and JSON escapes them on serialization anyway. Every other
 * C0 control, and U+007F, is rendered as an escape so it cannot reach a
 * terminal as a control sequence.
 */
export [[nodiscard]] auto encode_stream(std::string_view raw, bool truncated = false) -> encoded_stream;

/**
 * @brief Find the largest prefix of `raw` no longer than `limit` that ends on a
 *        character boundary.
 * @param raw Bytes to bound.
 * @param limit Maximum length in bytes.
 * @return The prefix length to keep.
 *
 * A ceiling that lands mid-character would split a multi-byte sequence and
 * produce invalid UTF-8 that nothing in the command's output actually
 * contained. Backing off is what keeps a limit from manufacturing corruption.
 *
 * A prefix ending in an incomplete sequence is trimmed even when that
 * sequence began before `limit`: an incomplete tail is only meaningful with
 * the bytes that were dropped. Invalid bytes that are not a truncated
 * sequence are left in place for `encode_stream` to mark.
 */
export [[nodiscard]] auto boundary_before(std::string_view raw, std::size_t limit) -> std::size_t;

} // namespace centurion::exec
