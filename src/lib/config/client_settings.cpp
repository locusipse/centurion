/**
 * @file
 * @brief Parses and validates the CLI's closed endpoint-profile configuration.
 *
 * This implementation turns `client.json` into loopback, Unix, or mutual-TLS settings while validating canonical
 * targets and credential files before the CLI transport adapters consume them.
 * @see centurion.config
 */
module centurion.config;

import etc.json;
import std;

namespace centurion::config {
namespace {

auto invalid(std::string message) -> std::unexpected<error> {
  return std::unexpected(error(error_code::invalid_configuration, std::move(message)));
}

auto member_at(const etc::json::object& object, std::string_view key) -> std::optional<etc::json::value> {
  for (const auto& member : object) {
    if (member.key_ == key) {
      return member.value_;
    }
  }
  return std::nullopt;
}

auto read_string(const etc::json::object& object, std::string_view key) -> std::expected<std::optional<std::string>, error> {
  const auto value = member_at(object, key);
  if (!value) {
    return std::optional<std::string>{};
  }
  auto text = value->get<std::string>();
  if (!text) {
    return invalid(std::format("client.json: \"{}\" must be a string", key));
  }
  return std::optional<std::string>{std::move(*text)};
}

auto readable_regular_file(const std::filesystem::path& path) -> bool {
  std::error_code file_error;
  const auto      status = std::filesystem::status(path, file_error);
  if (file_error || !std::filesystem::is_regular_file(status)) {
    return false;
  }
  const std::ifstream stream(path, std::ios::binary);
  return stream.good();
}

auto valid_unix_target(std::string_view target) -> bool {
  if (!target.starts_with("unix:/") || target.starts_with("unix://")) {
    return false;
  }
  const std::filesystem::path path(target.substr(std::string_view("unix:").size()));
  return path.is_absolute() && path.has_filename() && path.lexically_normal() == path;
}

} // namespace

auto load_client_settings(const paths& layout) -> std::expected<client_settings, error> {
  std::error_code file_error;
  const bool      exists = std::filesystem::exists(layout.client_, file_error);
  if (file_error) {
    return std::unexpected(
        error(error_code::io, std::format("failed to stat {}: {}", layout.client_.string(), file_error.message())));
  }
  if (!exists) {
    return client_settings{};
  }

  std::ifstream stream(layout.client_, std::ios::binary);
  if (!stream) {
    return invalid(std::format("{}: cannot open file", layout.client_.string()));
  }
  const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
  if (text.size() > 64U * 1024U) {
    return invalid("client.json exceeds the 64 KiB configuration ceiling");
  }
  const auto document = etc::json::document::parse(text);
  if (!document) {
    return invalid(std::format("failed to parse {}: {}", layout.client_.string(), document.error().message()));
  }
  const auto object = document->root().get_object();
  if (!object) {
    return invalid("client.json: root must be a JSON object");
  }
  constexpr std::array<std::string_view, 7> allowed{"schema_version", "transport",   "target",     "trust_roots",
                                                    "certificate",    "private_key", "deadline_ms"};
  std::vector<std::string_view>             observed;
  for (const auto& member : *object) {
    if (!std::ranges::contains(allowed, member.key_)) {
      return invalid(std::format("client.json: unknown key \"{}\"", member.key_));
    }
    if (std::ranges::contains(observed, member.key_)) {
      return invalid(std::format("client.json: duplicate key \"{}\"", member.key_));
    }
    observed.push_back(member.key_);
  }

  client_settings settings;
  if (const auto value = member_at(*object, "schema_version")) {
    const auto version = value->get<std::uint64_t>();
    if (!version || *version != 1U) {
      return invalid("client.json: \"schema_version\" must be 1");
    }
  }
  const auto transport   = read_string(*object, "transport");
  const auto target      = read_string(*object, "target");
  const auto roots       = read_string(*object, "trust_roots");
  const auto certificate = read_string(*object, "certificate");
  const auto key         = read_string(*object, "private_key");
  if (!transport || !target || !roots || !certificate || !key) {
    return std::unexpected((!transport     ? transport.error()
                            : !target      ? target.error()
                            : !roots       ? roots.error()
                            : !certificate ? certificate.error()
                                           : key.error()));
  }
  if (transport->value_or("loopback") == "loopback") {
    settings.transport_ = client_transport::loopback;
  } else if (**transport == "unix") {
    settings.transport_ = client_transport::unix_socket;
    settings.target_    = target->value_or(std::format("unix:{}", (layout.runtime_ / "centuriond-v1.sock").string()));
    if (!valid_unix_target(*settings.target_)) {
      return invalid("client.json: unix target must be canonical unix:/absolute/socket-path without a network authority");
    }
  } else if (**transport == "tls") {
    settings.transport_ = client_transport::tls;
    if (!*target || (*target)->empty() || !*roots || !*certificate || !*key) {
      return invalid("client.json: tls transport requires target, trust_roots, certificate, and private_key");
    }
    settings.target_      = **target;
    settings.trust_roots_ = **roots;
    settings.certificate_ = **certificate;
    settings.private_key_ = **key;
    for (const auto& [label, path] :
         std::array{std::pair{"trust_roots", settings.trust_roots_}, std::pair{"certificate", settings.certificate_},
                    std::pair{"private_key", settings.private_key_}}) {
      if (!path.is_absolute() || !readable_regular_file(path)) {
        return invalid(std::format("client.json: {} must name an absolute readable regular file", label));
      }
    }
  } else {
    return invalid("client.json: \"transport\" must be loopback, unix, or tls");
  }
  if (settings.transport_ != client_transport::tls && (*roots || *certificate || *key)) {
    return invalid("client.json: TLS credential references require transport \"tls\"");
  }
  if (settings.transport_ == client_transport::loopback && *target) {
    return invalid("client.json: target requires transport \"unix\" or \"tls\"");
  }
  if (const auto value = member_at(*object, "deadline_ms")) {
    const auto deadline = value->get<std::uint64_t>();
    if (!deadline || *deadline == 0U || *deadline > 300'000U) {
      return invalid("client.json: \"deadline_ms\" must be an integer in 1..300000");
    }
    settings.deadline_ = std::chrono::milliseconds(*deadline);
  }
  return settings;
}

} // namespace centurion::config
