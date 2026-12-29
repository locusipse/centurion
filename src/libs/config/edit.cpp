/// @file
/// @brief Changes a `config.toml` in place.
module centurion.config;

import std;

namespace centurion::config {

auto edit(std::filesystem::path const&, decide_changes const&, report_wait const&)
    -> std::expected<edit_result, std::string> {
  return std::unexpected("not written yet");
}

} // namespace centurion::config
