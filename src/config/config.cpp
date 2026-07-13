module;

#include <simdjson.h>

module centurion.config;

import std;

namespace centurion::config {
namespace {

/**
 * @brief Generate a fresh cryptographically-sourced bearer token.
 * @return 64 lowercase hex characters (256 bits of entropy from `std::random_device`).
 */
auto generate_token() -> std::string {
  std::random_device device;
  std::string        token;
  token.reserve(64U);
  for (int word_index = 0; word_index < 4; ++word_index) {
    const auto high = static_cast<std::uint64_t>(device());
    const auto low  = static_cast<std::uint64_t>(device());
    const auto word = (high << 32) | low;
    token += std::format("{:016x}", word);
  }
  return token;
}

/** @brief Number of hex characters `generate_token()` produces and `ensure_bearer_token` requires on read. */
constexpr std::size_t token_length = 64;

/**
 * @brief Check that @p token is exactly `token_length` lowercase hex characters.
 * @param token Candidate token text (already trimmed of trailing newlines).
 * @return True when the format matches what `generate_token()` produces.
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

error::error(error_code code, std::string message) : _code(code), _message(std::move(message)) {
}

auto error::code() const noexcept -> error_code {
  return _code;
}

auto error::message() const noexcept -> std::string_view {
  return _message;
}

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
      .home_   = home,
      .config_ = home / "config",
      .token_  = home / "token",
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

  simdjson::dom::parser  parser;
  simdjson::dom::element document;
  if (const auto parse_error = parser.load(layout.config_.string()).get(document); parse_error) {
    return std::unexpected(error(error_code::invalid_configuration, std::format("failed to parse {}: {}", layout.config_.string(),
                                                                                simdjson::error_message(parse_error))));
  }

  simdjson::dom::object object;
  if (document.get(object)) {
    return std::unexpected(
        error(error_code::invalid_configuration, std::format("{}: root must be a JSON object", layout.config_.string())));
  }

  file_settings settings;
  const auto    port_field = object["port"];
  if (const auto field_error = port_field.error(); field_error != simdjson::NO_SUCH_FIELD) {
    if (field_error) {
      return std::unexpected(
          error(error_code::invalid_configuration, std::format("{}: \"port\" is invalid", layout.config_.string())));
    }
    std::int64_t port_value{};
    if (port_field.get_int64().get(port_value)) {
      return std::unexpected(
          error(error_code::invalid_configuration, std::format("{}: \"port\" must be a JSON integer", layout.config_.string())));
    }
    if (port_value < 1 || port_value > 65535) {
      return std::unexpected(
          error(error_code::invalid_configuration,
                std::format("{}: \"port\" {} is outside the valid TCP port range 1-65535", layout.config_.string(), port_value)));
    }
    settings.port_ = static_cast<std::uint16_t>(port_value);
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

  auto          token = generate_token();
  std::ofstream stream(layout.token_, std::ios::binary | std::ios::trunc);
  if (!stream) {
    return std::unexpected(error(error_code::io, std::format("failed to create token file {}", layout.token_.string())));
  }
  stream << token;
  stream.flush();
  if (!stream) {
    return std::unexpected(error(error_code::io, std::format("failed to write token file {}", layout.token_.string())));
  }
  stream.close();

  std::filesystem::permissions(layout.token_, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::replace, file_error);
  if (file_error) {
    return std::unexpected(error(error_code::io, std::format("failed to set owner-only permissions on {}: {}",
                                                             layout.token_.string(), file_error.message())));
  }

  return token;
}

} // namespace centurion::config
