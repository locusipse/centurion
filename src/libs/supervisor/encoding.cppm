/// @file
/// @brief Bounded capture of one output stream: scrubbing, truncation and UTF-8 encoding.
///
/// The order is fixed: secrets are replaced in the raw bytes, then the result is cut at a character boundary
/// so that the encoded text fits the ceiling, and the cut text is encoded. A secret that straddles a read or the
/// ceiling is therefore replaced whole, never shown in part.
export module centurion.supervisor:encoding;

import std;

namespace centurion::supervisor {

/// A value to remove from captured output. It appears in the output as `[redacted:NAME]`.
export struct secret {
  std::string name_;  ///< The variable's name. It is not secret and is written into the marker.
  std::string value_; ///< The raw bytes to remove. An empty value is never matched.
};

/// One captured stream, as the capability reports it.
export struct stream_text {
  std::string   text_;      ///< UTF-8, at most the stream's limit in bytes. C0 controls other than tab, LF and CR are `\u00XX`.
  bool          truncated_; ///< Whether output past the limit was dropped.
  bool          lossy_;     ///< Whether a byte that is not valid UTF-8 was replaced by U+FFFD within `text_`.
  std::uint64_t bytes_;     ///< The raw bytes the program wrote, including those dropped.
};

/// The encoded form of a raw byte string.
export struct encoded_text {
  std::string text_;      ///< The encoded text, never longer than the limit.
  bool        truncated_; ///< Whether input remained when the next unit would not fit.
  bool        lossy_;     ///< Whether a replacement character was written.
};

/// Encodes raw bytes as UTF-8 text of at most `limit` bytes.
/// @param raw The bytes, scrubbed already.
/// @param limit The most bytes the encoded text may have.
/// @return The text. A maximal run of invalid bytes becomes one U+FFFD, a C0 control other than tab, LF and CR (and DEL)
///         becomes `\u00XX`, and the text ends at the last whole character that fits.
export auto encode_text(std::string_view raw, std::size_t limit) -> encoded_text;

/// Collects one stream from successive reads. It keeps at most `limit` bytes of encoded text, the first of the stream
/// or with `keep_end` the last, and counts the rest.
export class stream_collector {
  std::size_t                                      _limit;
  std::size_t                                      _cap;     // scrubbed raw bytes kept: enough to fill `_limit` encoded bytes
  std::vector<std::pair<std::string, std::string>> _secrets; // value, marker; never empty values
  std::size_t                                      _hold{0}; // longest value less one: the tail held back between reads
  std::string                                      _pending; // raw bytes not yet scrubbed
  std::string                                      _kept;    // scrubbed raw bytes
  bool                                             _dropped{false};
  bool                                             _keep_end{false};
  bool                                             _cut{false}; // bytes went from the front of `_kept`
  std::uint64_t                                    _bytes{0};
  std::size_t                                      _reported{0}; // scrubbed bytes already given out by `fresh`

  auto scan(bool final) -> void;
  auto keep(std::string_view piece) -> void;
  auto trim() -> void;

public:
  /// Starts an empty collection.
  /// @param limit The most encoded bytes to keep; at least 1.
  /// @param secrets The values to remove. Empty values are ignored.
  /// @param keep_end Keep the last bytes instead of the first; `fresh` may not be called then.
  stream_collector(std::size_t limit, std::span<const secret> secrets, bool keep_end = false);

  /// Adds the next bytes the program wrote. Reading continues after the ceiling so the count stays exact.
  /// @param chunk The bytes of one read.
  auto feed(std::string_view chunk) -> void;

  /// The scrubbed raw bytes kept since the last call, in order, before encoding. Together the
  /// calls give every byte the result keeps; a tail that may start a secret is held back until the stream ends.
  /// @param final Whether the stream has ended: the held tail is scrubbed and given too.
  /// @return The new bytes; empty when there are none. The view lasts until the next call on the collector.
  auto fresh(bool final = false) -> std::string_view;

  /// Ends the stream and builds the result. The collector is spent afterwards.
  /// @return The scrubbed, cut and encoded text with its counts.
  auto finish() -> stream_text;
};

} // namespace centurion::supervisor
