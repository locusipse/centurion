/**
 * @file
 * @brief Implements the provider child's closed environment and credential reading.
 * @see centurion.provider
 */
module;

#include <sys/stat.h>
#include <unistd.h>

module centurion.provider;

import centurion.config;
import centurion.exec;
import std;

namespace centurion::provider {
namespace {

/// Locale variables are the one thing D5 lets the child inherit from the
/// daemon: a CLI that prints or parses text should agree with the host on
/// its encoding, and none of these can carry a secret.
constexpr std::array locale_variables{std::string_view{"LANG"}, std::string_view{"LC_ALL"}, std::string_view{"LC_CTYPE"}};

auto read_credential_file(const std::filesystem::path& file) -> std::expected<secret, std::string> {
  struct stat metadata{};
  if (::lstat(file.c_str(), &metadata) != 0) {
    return std::unexpected(std::format("credential file {} cannot be inspected", file.string()));
  }
  // Re-checked at launch: the file may have been replaced or loosened since
  // the configuration was loaded, and it is read NOW.
  if (!S_ISREG(metadata.st_mode) || metadata.st_nlink != 1 || metadata.st_uid != ::geteuid() || (metadata.st_mode & 0077) != 0) {
    return std::unexpected(
        std::format("credential file {} is no longer a private regular file owned by this user", file.string()));
  }
  std::ifstream input(file, std::ios::binary);
  if (!input) {
    return std::unexpected(std::format("credential file {} is unreadable", file.string()));
  }
  std::string value((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  // A file written by an editor or `echo` ends in a newline that is not part
  // of the token.
  while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) {
    value.pop_back();
  }
  if (value.empty()) {
    return std::unexpected(std::format("credential file {} is empty", file.string()));
  }
  return secret(std::move(value));
}

} // namespace

auto redact(std::string_view text, const secret& credential) -> std::string {
  constexpr std::string_view replacement = "[redacted]";
  const auto                 value       = credential.reveal();
  if (value.empty()) {
    return std::string(text);
  }
  const auto  masked = value.size() >= 12U;
  const auto  prefix = value.substr(0, 8);
  const auto  suffix = value.substr(value.size() - 4);
  std::string out;
  std::size_t at = 0;
  while (at < text.size()) {
    if (text.substr(at).starts_with(value)) {
      out += replacement;
      at += value.size();
      continue;
    }
    if (masked && text.substr(at).starts_with(prefix)) {
      // The prefix, then a run of '*' and the suffix when they follow.
      auto end   = at + prefix.size();
      auto stars = end;
      while (stars < text.size() && text[stars] == '*') {
        ++stars;
      }
      if (stars > end && text.substr(stars).starts_with(suffix)) {
        end = stars + suffix.size();
      }
      out += replacement;
      at = end;
      continue;
    }
    out += text[at];
    ++at;
  }
  return out;
}

output_redactor::output_redactor(secret credential) : _credential(std::move(credential)) {
}

auto output_redactor::feed(std::string_view chunk, bool final) -> std::string {
  _pending += chunk;
  const auto  value = _credential.reveal();
  std::size_t hold  = 0;
  if (!final && !value.empty()) {
    // A proper prefix of the value at the very end may be completed by the
    // next chunk.
    for (auto length = std::min(value.size() - 1U, _pending.size()); length > 0U; --length) {
      if (_pending.ends_with(value.substr(0, length))) {
        hold = length;
        break;
      }
    }
    // The masked form: its prefix, then only stars, or stars and part of
    // the last 4, up to the end, is not finished yet.
    if (value.size() >= 12U) {
      const auto prefix = value.substr(0, 8);
      const auto suffix = value.substr(value.size() - 4);
      if (const auto at = _pending.rfind(prefix); at != std::string::npos) {
        const auto rest  = std::string_view(_pending).substr(at + prefix.size());
        const auto stars = rest.find_first_not_of('*');
        const auto tail  = stars == std::string_view::npos ? std::string_view{} : rest.substr(stars);
        if (stars == std::string_view::npos || (stars > 0U && tail.size() < suffix.size() && suffix.starts_with(tail))) {
          hold = std::max(hold, _pending.size() - at);
        }
      }
    }
    // A run of stars with no end would otherwise be held forever.
    constexpr std::size_t maximum_hold = 64U * 1024U;
    if (hold > maximum_hold) {
      hold = 0;
    }
  }
  const auto cut = _pending.size() - hold;
  auto       out = redact(std::string_view(_pending).substr(0, cut), _credential);
  _pending.erase(0, cut);
  return out;
}

auto credential_variable(std::string_view vendor) noexcept -> std::string_view {
  if (vendor == "claude") {
    return "ANTHROPIC_API_KEY";
  }
  if (vendor == "codex") {
    return "CODEX_API_KEY";
  }
  return "FIXTURE_VENDOR_TOKEN";
}

auto state_variable(std::string_view vendor) noexcept -> std::string_view {
  if (vendor == "claude") {
    return "CLAUDE_CONFIG_DIR";
  }
  if (vendor == "codex") {
    return "CODEX_HOME";
  }
  return "FIXTURE_VENDOR_HOME";
}

auto read_credential(const config::provider_credential& credential) -> std::expected<std::optional<secret>, std::string> {
  switch (credential.source_) {
  case config::credential_source::none:
    return std::optional<secret>{};
  case config::credential_source::environment: {
    const char* const value = std::getenv(credential.variable_.c_str());
    if (value == nullptr || *value == '\0') {
      return std::unexpected(std::format("credential variable {} is not set", credential.variable_));
    }
    return std::optional<secret>{secret(value)};
  }
  case config::credential_source::file: {
    auto read = read_credential_file(credential.file_);
    if (!read) {
      return std::unexpected(read.error());
    }
    return std::optional<secret>{std::move(*read)};
  }
  }
  return std::unexpected(std::string{"unknown credential source"});
}

auto provider_environment(const config::provider_settings& settings, const std::optional<secret>& credential)
    -> std::vector<exec::environment_entry> {
  std::vector<exec::environment_entry> environment;

  std::string path;
  for (const auto& directory : settings.path_) {
    if (!path.empty()) {
      path += ':';
    }
    path += directory.string();
  }
  environment.push_back({.name_ = "PATH", .value_ = std::move(path)});
  environment.push_back({.name_ = std::string(state_variable(settings.vendor_)), .value_ = settings.state_dir_.string()});
  if (credential) {
    environment.push_back(
        {.name_ = std::string(credential_variable(settings.vendor_)), .value_ = std::string(credential->reveal())});
  }
  for (const auto name : locale_variables) {
    if (const char* const value = std::getenv(std::string(name).c_str()); value != nullptr) {
      environment.push_back({.name_ = std::string(name), .value_ = value});
    }
  }
  std::ranges::sort(environment, {}, &exec::environment_entry::name_);
  return environment;
}

auto attempt_scratch_for(const std::filesystem::path& attempt_root) -> exec::attempt_scratch {
  return exec::attempt_scratch{.home_ = attempt_root / "home", .temp_ = attempt_root / "tmp"};
}

} // namespace centurion::provider
