/**
 * @file
 * @brief Implements the vendor version probe (tech spec D15).
 * @see centurion.provider
 */
module centurion.provider;

import centurion.config;
import centurion.exec;
import std;

namespace centurion::provider {

auto extract_version(std::string_view text) -> std::optional<std::string> {
  // The first run of digits and dots that holds at least one dot and starts
  // and ends with a digit.
  for (std::size_t start = 0; start < text.size(); ++start) {
    if (std::isdigit(static_cast<unsigned char>(text[start])) == 0) {
      continue;
    }
    // Not the tail of a longer token ("abc2.0", "1.2.3"'s inner digits), but
    // a leading "v" as in "v2.1.0" is allowed.
    const auto before = start > 0 ? text[start - 1] : ' ';
    const bool v_prefix =
        (before == 'v' || before == 'V') && (start < 2 || std::isalnum(static_cast<unsigned char>(text[start - 2])) == 0);
    if (!v_prefix && (std::isalnum(static_cast<unsigned char>(before)) != 0 || before == '.')) {
      continue;
    }
    std::size_t end = start;
    while (end < text.size() && (std::isdigit(static_cast<unsigned char>(text[end])) != 0 || text[end] == '.')) {
      ++end;
    }
    auto candidate = text.substr(start, end - start);
    while (!candidate.empty() && candidate.back() == '.') {
      candidate.remove_suffix(1);
    }
    if (candidate.contains('.')) {
      return std::string(candidate);
    }
    start = end;
  }
  return std::nullopt;
}

auto probe_vendor(const config::provider_settings& settings) -> vendor_readiness {
  vendor_readiness readiness;
  const auto       command = settings.command_.string();

  // No credential: provider_environment adds one only when handed one, and a
  // version probe is handed none.
  auto process = exec::run(exec::command_request{.executable_        = settings.command_,
                                                 .arguments_         = {"--version"},
                                                 .working_directory_ = std::filesystem::temp_directory_path(),
                                                 .environment_       = provider_environment(settings, std::nullopt),
                                                 .deadline_          = std::chrono::seconds{15},
                                                 .termination_grace_ = std::chrono::seconds{1},
                                                 .output_limit_      = 4096U,
                                                 .limits_            = exec::default_limits(exec::workload_kind::command),
                                                 .transcript_        = std::nullopt,
                                                 .scratch_           = std::nullopt});
  if (!process) {
    readiness.diagnostic_ = std::format("{} could not be started: {}", command, exec::redacted_message(process.error()));
    return readiness;
  }
  if (process->disposition_ != exec::disposition::exited || process->exit_status_ != 0) {
    readiness.diagnostic_ = std::format("{} --version did not exit cleanly", command);
    return readiness;
  }
  readiness.version_ = extract_version(process->standard_output_);
  if (!readiness.version_) {
    readiness.diagnostic_ = std::format("{} --version reported no version", command);
    return readiness;
  }
  const auto low  = config::compare_versions(*readiness.version_, settings.version_range_.at_least_);
  const auto high = config::compare_versions(*readiness.version_, settings.version_range_.below_);
  if (!low || !high || *low < 0 || *high >= 0) {
    readiness.diagnostic_ = std::format("{} reports version {}, outside [{}, {})", command, *readiness.version_,
                                        settings.version_range_.at_least_, settings.version_range_.below_);
    return readiness;
  }
  readiness.available_ = true;
  return readiness;
}

} // namespace centurion::provider
