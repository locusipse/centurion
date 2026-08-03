/**
 * @file
 * @brief Implements shared configuration paths, precedence, and loopback credentials.
 *
 * The module resolves built-in, file, environment, and invocation settings and safely creates or reads the
 * owner-only token used by the daemon and host CLI.
 * @see centurion.config
 * @see centurion.crypto
 */
module;

#include <fcntl.h>
#include <unistd.h>

module centurion.config;

import centurion.crypto;
import etc.json;
import std;

namespace centurion::config {
namespace {

/** @brief Number of hex characters `crypto::random_hex_token()` produces and `ensure_bearer_token` requires on read. */
constexpr std::size_t token_length = 64;

/**
 * @brief Check that @p token is exactly `token_length` lowercase hex characters.
 * @param token Candidate token text (already trimmed of trailing newlines).
 * @return True when the format matches what `crypto::random_hex_token()` produces.
 */
auto is_valid_token_format(std::string_view token) -> bool {
  if (token.size() != token_length) {
    return false;
  }
  return std::ranges::all_of(
      token, [](char character) { return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f'); });
}

/**
 * @brief Parse a port value, requiring the full string to be a valid TCP port (1-65535).
 * @param text Candidate port text.
 * @return Parsed port, or `std::nullopt` when `text` is not a valid TCP port.
 */
auto parse_port(std::string_view text) -> std::optional<std::uint16_t> {
  std::uint32_t value{};
  const auto*   begin     = text.data();
  const auto*   end       = text.data() + text.size();
  const auto [ptr, error] = std::from_chars(begin, end, value);
  if (error != std::errc{} || ptr != end || value < 1U || value > 65535U) {
    return std::nullopt;
  }
  return static_cast<std::uint16_t>(value);
}

} // namespace

auto resolve_paths(std::optional<std::filesystem::path> directory_override) -> std::expected<paths, error> {
  std::filesystem::path home;
  if (directory_override) {
    home = *directory_override;
  } else {
    const char* home_env = std::getenv("HOME");
    if (home_env == nullptr || std::string_view(home_env).empty()) {
      home_env = std::getenv("USERPROFILE");
    }
    if (home_env == nullptr || std::string_view(home_env).empty()) {
      return std::unexpected(error(error_code::unresolved_home, "no home directory ($HOME or $USERPROFILE) is configured"));
    }
    home = std::filesystem::path(home_env) / ".centurion";
  }

  return paths{
      .home_          = home,
      .config_        = home / "config",
      .token_         = home / "token",
      .service_plane_ = home / "service-plane.json",
      .runtime_       = home / "runtime",
      .client_        = home / "client.json",
  };
}

auto ensure_directory(const paths& layout) -> std::expected<void, error> {
  std::error_code file_error;
  std::filesystem::create_directories(layout.home_, file_error);
  if (file_error) {
    return std::unexpected(
        error(error_code::io, std::format("failed to create {}: {}", layout.home_.string(), file_error.message())));
  }

  std::filesystem::permissions(layout.home_, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace,
                               file_error);
  if (file_error) {
    return std::unexpected(error(error_code::io, std::format("failed to set owner-only permissions on {}: {}",
                                                             layout.home_.string(), file_error.message())));
  }

  return {};
}

auto load_file_settings(const paths& layout) -> std::expected<file_settings, error> {
  std::error_code file_error;
  const bool      config_exists = std::filesystem::exists(layout.config_, file_error);
  if (file_error) {
    return std::unexpected(
        error(error_code::io, std::format("failed to stat {}: {}", layout.config_.string(), file_error.message())));
  }
  if (!config_exists) {
    return file_settings{};
  }

  std::ifstream stream(layout.config_, std::ios::binary);
  if (!stream) {
    return std::unexpected(error(error_code::invalid_configuration,
                                 std::format("failed to parse {}: cannot open file", layout.config_.string())));
  }
  const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());

  const auto doc_result = etc::json::document::parse(text);
  if (!doc_result) {
    return std::unexpected(error(error_code::invalid_configuration,
                                 std::format("failed to parse {}: {}", layout.config_.string(),
                                             doc_result.error().message())));
  }
  const auto& doc = *doc_result;

  if (!doc.root().get_object()) {
    return std::unexpected(
        error(error_code::invalid_configuration, std::format("{}: root must be a JSON object", layout.config_.string())));
  }

  file_settings settings;
  const auto    port_result = doc.at_pointer("/port");
  if (port_result) {
    const auto int_result = port_result->get<std::int64_t>();
    if (!int_result) {
      return std::unexpected(
          error(error_code::invalid_configuration, std::format("{}: \"port\" must be a JSON integer", layout.config_.string())));
    }
    const auto port_value = *int_result;
    if (port_value < 1 || port_value > 65535) {
      return std::unexpected(
          error(error_code::invalid_configuration,
                std::format("{}: \"port\" {} is outside the valid TCP port range 1-65535", layout.config_.string(), port_value)));
    }
    settings.port_ = static_cast<std::uint16_t>(port_value);
  } else if (port_result.error().code() != etc::json::error_code::not_found) {
    return std::unexpected(
        error(error_code::invalid_configuration, std::format("{}: \"port\" is invalid", layout.config_.string())));
  }

  return settings;
}

auto resolve_endpoint_port(const paths& layout, std::optional<std::string> environment_value_override)
    -> std::expected<std::uint16_t, error> {
  const auto settings = load_file_settings(layout);
  if (!settings) {
    return std::unexpected(settings.error());
  }

  std::uint16_t resolved = settings->port_.value_or(default_endpoint_port);

  std::optional<std::string> environment_value = environment_value_override;
  if (!environment_value) {
    if (const char* value = std::getenv(endpoint_port_environment_variable); value != nullptr) {
      environment_value = std::string(value);
    }
  }

  if (environment_value && !environment_value->empty()) {
    const auto parsed = parse_port(*environment_value);
    if (!parsed) {
      return std::unexpected(
          error(error_code::invalid_configuration,
                std::format("{}={} is not a valid TCP port (1-65535)", endpoint_port_environment_variable, *environment_value)));
    }
    resolved = *parsed;
  }

  return resolved;
}

auto ensure_bearer_token(const paths& layout) -> std::expected<std::string, error> {
  std::error_code file_error;
  const bool      token_exists = std::filesystem::exists(layout.token_, file_error);
  if (file_error) {
    return std::unexpected(
        error(error_code::io, std::format("failed to stat {}: {}", layout.token_.string(), file_error.message())));
  }

  if (token_exists) {
    // Repair-on-read: a group/other-readable bearer token file is credential
    // exposure (an existing token may have been copied, restored from a
    // looser-permission backup, or hand-edited by an operator). Rather than
    // fail the daemon/CLI outright on every drifted permission bit — which
    // would turn a cosmetic `chmod` mistake into an operational outage — this
    // silently tightens the file back to owner-only on every read, mirroring
    // `ensure_directory`'s unconditional permission enforcement above.
    std::error_code permission_error;
    const auto      status = std::filesystem::status(layout.token_, permission_error);
    if (permission_error) {
      return std::unexpected(error(
          error_code::io, std::format("failed to stat token file {}: {}", layout.token_.string(), permission_error.message())));
    }
    const auto permissions = status.permissions();
    if ((permissions & (std::filesystem::perms::group_all | std::filesystem::perms::others_all)) !=
        std::filesystem::perms::none) {
      std::filesystem::permissions(layout.token_, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                                   std::filesystem::perm_options::replace, permission_error);
      if (permission_error) {
        return std::unexpected(error(error_code::io, std::format("failed to repair permissions on token file {}: {}",
                                                                 layout.token_.string(), permission_error.message())));
      }
    }

    std::ifstream stream(layout.token_, std::ios::binary);
    if (!stream) {
      return std::unexpected(error(error_code::io, std::format("failed to open token file {}", layout.token_.string())));
    }
    std::string token((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    while (!token.empty() && (token.back() == '\n' || token.back() == '\r')) {
      token.pop_back();
    }
    if (token.empty()) {
      return std::unexpected(
          error(error_code::invalid_configuration, std::format("token file {} is empty", layout.token_.string())));
    }
    if (!is_valid_token_format(token)) {
      return std::unexpected(error(error_code::invalid_configuration,
                                   std::format("token file {} does not contain a {}-character lowercase hex token",
                                               layout.token_.string(), token_length)));
    }
    return token;
  }

  // Daemon startup and the first CLI can race when a new configuration root is
  // empty. Publish a fully written private inode with link(2), rather than
  // truncating the shared name: every contender then reads the same token.
  const auto token      = crypto::random_hex_token();
  const auto temporary  = layout.token_.string() + "." + crypto::random_hex_token();
  const int  descriptor = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (descriptor < 0) {
    return std::unexpected(error(error_code::io, std::format("failed to create token staging file {}", temporary)));
  }
  const auto close_staging = [&] { ::close(descriptor); };
  const auto written       = ::write(descriptor, token.data(), token.size());
  if (written != static_cast<ssize_t>(token.size()) || ::fsync(descriptor) != 0) {
    close_staging();
    std::filesystem::remove(temporary, file_error);
    return std::unexpected(error(error_code::io, std::format("failed to write token staging file {}", temporary)));
  }
  close_staging();

  std::error_code link_error;
  std::filesystem::create_hard_link(temporary, layout.token_, link_error);
  std::filesystem::remove(temporary, file_error);
  if (!link_error) {
    return token;
  }
  if (std::filesystem::exists(layout.token_)) {
    return ensure_bearer_token(layout);
  }
  return std::unexpected(
      error(error_code::io, std::format("failed to publish token file {}: {}", layout.token_.string(), link_error.message())));
}

} // namespace centurion::config
