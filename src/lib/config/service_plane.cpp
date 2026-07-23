module;

#include <sys/stat.h>
#include <unistd.h>

module centurion.config;

import etc.json;
import std;

namespace centurion::config {
namespace {

constexpr std::size_t max_configuration_bytes = 256U * 1024U;
constexpr std::size_t max_principals           = 256U;
constexpr std::size_t max_scopes               = 64U;
constexpr std::size_t max_identity_bytes       = 128U;
constexpr std::size_t max_bind_bytes           = 512U;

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

auto validate_keys(const etc::json::object& object, std::span<const std::string_view> allowed, std::string_view context)
    -> std::expected<void, error> {
  std::vector<std::string_view> observed;
  observed.reserve(object.size());
  for (const auto& member : object) {
    if (!std::ranges::contains(allowed, member.key_)) {
      return invalid(std::format("{}: unknown key \"{}\"", context, member.key_));
    }
    if (std::ranges::contains(observed, member.key_)) {
      return invalid(std::format("{}: duplicate key \"{}\"", context, member.key_));
    }
    observed.push_back(member.key_);
  }
  return {};
}

auto read_object(const etc::json::object& parent, std::string_view key, std::string_view context)
    -> std::expected<std::optional<etc::json::object>, error> {
  const auto value = member_at(parent, key);
  if (!value) {
    return std::optional<etc::json::object>{};
  }
  auto object = value->get_object();
  if (!object) {
    return invalid(std::format("{}: \"{}\" must be an object", context, key));
  }
  return std::optional<etc::json::object>{*object};
}

auto read_string(const etc::json::object& object, std::string_view key, std::string_view context)
    -> std::expected<std::optional<std::string>, error> {
  const auto value = member_at(object, key);
  if (!value) {
    return std::optional<std::string>{};
  }
  auto text = value->get<std::string>();
  if (!text) {
    return invalid(std::format("{}: \"{}\" must be a string", context, key));
  }
  return std::optional<std::string>{std::move(*text)};
}

auto read_bool(const etc::json::object& object, std::string_view key, std::string_view context)
    -> std::expected<std::optional<bool>, error> {
  const auto value = member_at(object, key);
  if (!value) {
    return std::optional<bool>{};
  }
  auto flag = value->get<bool>();
  if (!flag) {
    return invalid(std::format("{}: \"{}\" must be a boolean", context, key));
  }
  return std::optional<bool>{*flag};
}

auto read_positive_integer(const etc::json::object& object, std::string_view key, std::string_view context)
    -> std::expected<std::optional<std::uint64_t>, error> {
  const auto value = member_at(object, key);
  if (!value) {
    return std::optional<std::uint64_t>{};
  }

  std::uint64_t number{};
  if (value->type() == etc::json::value_type::signed_integer) {
    const auto parsed = value->get<std::int64_t>();
    if (!parsed || *parsed <= 0) {
      return invalid(std::format("{}: \"{}\" must be a positive integer", context, key));
    }
    number = static_cast<std::uint64_t>(*parsed);
  } else if (value->type() == etc::json::value_type::unsigned_integer) {
    const auto parsed = value->get<std::uint64_t>();
    if (!parsed || *parsed == 0U) {
      return invalid(std::format("{}: \"{}\" must be a positive integer", context, key));
    }
    number = *parsed;
  } else {
    return invalid(std::format("{}: \"{}\" must be a positive integer", context, key));
  }
  return std::optional<std::uint64_t>{number};
}

auto valid_identity(std::string_view value) -> bool {
  if (value.empty() || value.size() > max_identity_bytes) {
    return false;
  }
  return std::ranges::all_of(value, [](unsigned char character) {
    return std::isalnum(character) != 0 || character == '.' || character == '_' || character == '-' || character == ':' ||
           character == '/' || character == '@' || character == '*';
  });
}

auto read_scopes(const etc::json::object& object, std::string_view key, std::string_view context)
    -> std::expected<std::optional<std::vector<std::string>>, error> {
  const auto value = member_at(object, key);
  if (!value) {
    return std::optional<std::vector<std::string>>{};
  }
  auto array = value->get_array();
  if (!array) {
    return invalid(std::format("{}: \"{}\" must be an array of scope strings", context, key));
  }
  if (array->size() == 0U || array->size() > max_scopes) {
    return invalid(std::format("{}: \"{}\" must contain 1-{} scopes", context, key, max_scopes));
  }

  std::vector<std::string> scopes;
  scopes.reserve(array->size());
  for (const auto& element : *array) {
    auto scope = element.get<std::string>();
    if (!scope || !valid_identity(*scope)) {
      return invalid(std::format("{}: \"{}\" contains an invalid scope", context, key));
    }
    if (std::ranges::contains(scopes, *scope)) {
      return invalid(std::format("{}: \"{}\" repeats scope \"{}\"", context, key, *scope));
    }
    scopes.push_back(std::move(*scope));
  }
  return std::optional<std::vector<std::string>>{std::move(scopes)};
}

auto is_canonical_fingerprint(std::string_view value) -> bool {
  return value.size() == 64U && std::ranges::all_of(value, [](char character) {
           return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
         });
}

auto validate_bind(std::string_view bind) -> bool {
  if (bind.empty() || bind.size() > max_bind_bytes ||
      std::ranges::any_of(bind, [](unsigned char character) { return std::iscntrl(character) != 0 || std::isspace(character) != 0; })) {
    return false;
  }
  const auto colon = bind.rfind(':');
  if (colon == std::string_view::npos || colon == 0U || colon + 1U == bind.size()) {
    return false;
  }
  if (bind.front() == '[' && (colon < 2U || bind[colon - 1U] != ']')) {
    return false;
  }
  std::uint32_t port{};
  const auto [end, parse_error] = std::from_chars(bind.data() + colon + 1U, bind.data() + bind.size(), port);
  return parse_error == std::errc{} && end == bind.data() + bind.size() && port >= 1U && port <= 65535U;
}

auto validate_owner_only_directory(const std::filesystem::path& directory, std::string_view context)
    -> std::expected<void, error> {
  struct stat metadata {};
  if (::lstat(directory.c_str(), &metadata) != 0) {
    return invalid(std::format("{} {} cannot be inspected", context, directory.string()));
  }
  if (!S_ISDIR(metadata.st_mode) || metadata.st_uid != ::geteuid() || (metadata.st_mode & 0777) != 0700) {
    return invalid(std::format("{} {} must be a real owner-owned directory with mode 0700", context, directory.string()));
  }
  return {};
}

auto ensure_default_runtime_directory(const std::filesystem::path& directory) -> std::expected<void, error> {
  std::error_code file_error;
  std::filesystem::create_directories(directory, file_error);
  if (file_error) {
    return invalid(std::format("service_plane.local: cannot create runtime directory {}: {}", directory.string(),
                               file_error.message()));
  }
  std::filesystem::permissions(directory, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace,
                               file_error);
  if (file_error) {
    return invalid(std::format("service_plane.local: cannot protect runtime directory {}: {}", directory.string(),
                               file_error.message()));
  }
  return validate_owner_only_directory(directory, "service_plane.local runtime directory");
}

auto validate_socket(const std::filesystem::path& socket) -> std::expected<void, error> {
  if (!socket.is_absolute() || socket.filename().empty() || socket.native().size() > 100U) {
    return invalid("service_plane.local: socket must be an absolute Unix path no longer than 100 bytes");
  }
  if (const auto directory = validate_owner_only_directory(socket.parent_path(), "service_plane.local socket parent"); !directory) {
    return directory;
  }

  std::error_code file_error;
  const auto      status = std::filesystem::symlink_status(socket, file_error);
  if (file_error && file_error != std::errc::no_such_file_or_directory) {
    return invalid(std::format("service_plane.local: cannot inspect socket {}: {}", socket.string(), file_error.message()));
  }
  if (!file_error && status.type() != std::filesystem::file_type::not_found) {
    return invalid(std::format("service_plane.local: socket path {} already exists", socket.string()));
  }
  return {};
}

auto validate_reference(const std::filesystem::path& path, bool private_key, std::string_view label)
    -> std::expected<void, error> {
  if (!path.is_absolute() || path.empty()) {
    return invalid(std::format("service_plane.remote: {} must be an absolute path", label));
  }
  struct stat metadata {};
  if (::lstat(path.c_str(), &metadata) != 0) {
    return invalid(std::format("service_plane.remote: {} {} cannot be inspected", label, path.string()));
  }
  if (!S_ISREG(metadata.st_mode) || metadata.st_nlink != 1 || metadata.st_uid != ::geteuid()) {
    return invalid(std::format("service_plane.remote: {} {} must be a uniquely linked owner-owned regular file", label,
                               path.string()));
  }
  if ((metadata.st_mode & 0022) != 0 || (private_key && (metadata.st_mode & 0777) != 0600)) {
    return invalid(std::format("service_plane.remote: {} {} has unsafe permissions", label, path.string()));
  }
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return invalid(std::format("service_plane.remote: {} {} is unreadable", label, path.string()));
  }
  return {};
}

auto parse_principals(const etc::json::object& remote) -> std::expected<std::vector<certificate_principal>, error> {
  const auto value = member_at(remote, "principals");
  if (!value) {
    return std::vector<certificate_principal>{};
  }
  auto mappings = value->get_object();
  if (!mappings) {
    return invalid("service_plane.remote: \"principals\" must be an object keyed by exact SHA-256 fingerprints");
  }
  if (mappings->size() == 0U || mappings->size() > max_principals) {
    return invalid(std::format("service_plane.remote: \"principals\" must contain 1-{} mappings", max_principals));
  }

  std::vector<certificate_principal> result;
  result.reserve(mappings->size());
  for (const auto& mapping : *mappings) {
    if (!is_canonical_fingerprint(mapping.key_)) {
      return invalid(std::format("service_plane.remote: fingerprint \"{}\" must be exactly 64 lowercase hex characters",
                                 mapping.key_));
    }
    if (std::ranges::any_of(result, [&](const auto& existing) { return existing.fingerprint_ == mapping.key_; })) {
      return invalid(std::format("service_plane.remote: duplicate fingerprint \"{}\"", mapping.key_));
    }
    auto authority = mapping.value_.get_object();
    if (!authority) {
      return invalid(std::format("service_plane.remote: authority for \"{}\" must be an object", mapping.key_));
    }
    constexpr std::array authority_keys{std::string_view{"principal"}, std::string_view{"scopes"}};
    if (const auto keys = validate_keys(*authority, authority_keys, "service_plane.remote.principals"); !keys) {
      return std::unexpected(keys.error());
    }
    auto principal = read_string(*authority, "principal", "service_plane.remote.principals");
    auto scopes    = read_scopes(*authority, "scopes", "service_plane.remote.principals");
    if (!principal) {
      return std::unexpected(principal.error());
    }
    if (!scopes) {
      return std::unexpected(scopes.error());
    }
    if (!*principal || !valid_identity(**principal) || !*scopes) {
      return invalid(std::format("service_plane.remote: fingerprint \"{}\" requires a valid principal and nonempty scopes",
                                 mapping.key_));
    }
    result.push_back(certificate_principal{
        .fingerprint_ = std::string(mapping.key_), .principal_ = std::move(**principal), .scopes_ = std::move(**scopes)});
  }
  return result;
}

auto assign_size(const etc::json::object& object, std::string_view key, std::size_t& target)
    -> std::expected<void, error> {
  auto value = read_positive_integer(object, key, "service_plane.limits");
  if (!value) {
    return std::unexpected(value.error());
  }
  if (*value) {
    if (**value > std::numeric_limits<std::size_t>::max()) {
      return invalid(std::format("service_plane.limits: \"{}\" does not fit this platform", key));
    }
    target = static_cast<std::size_t>(**value);
  }
  return {};
}

auto assign_duration(const etc::json::object& object, std::string_view key, std::chrono::milliseconds& target)
    -> std::expected<void, error> {
  auto value = read_positive_integer(object, key, "service_plane.limits");
  if (!value) {
    return std::unexpected(value.error());
  }
  if (*value) {
    if (**value > static_cast<std::uint64_t>(std::chrono::milliseconds::max().count())) {
      return invalid(std::format("service_plane.limits: \"{}\" does not fit a millisecond duration", key));
    }
    target = std::chrono::milliseconds(**value);
  }
  return {};
}

auto parse_limits(const etc::json::object& root, service_plane_limits& limits) -> std::expected<void, error> {
  auto object = read_object(root, "limits", "service_plane");
  if (!object) {
    return std::unexpected(object.error());
  }
  if (!*object) {
    return {};
  }
  constexpr std::array keys{
      std::string_view{"unary_request_bytes"},   std::string_view{"unary_response_bytes"},
      std::string_view{"stream_message_bytes"}, std::string_view{"subscriber_items"},
      std::string_view{"subscriber_bytes"},     std::string_view{"keepalive_interval_ms"},
      std::string_view{"default_deadline_ms"},  std::string_view{"maximum_deadline_ms"},
      std::string_view{"artifact_chunk_bytes"}, std::string_view{"artifact_total_bytes"},
      std::string_view{"staging_uploads"},      std::string_view{"staging_ttl_ms"},
      std::string_view{"handshake_timeout_ms"}, std::string_view{"connections"},
      std::string_view{"concurrent_rpcs"},      std::string_view{"shutdown_drain_ms"},
  };
  if (const auto validated = validate_keys(**object, keys, "service_plane.limits"); !validated) {
    return validated;
  }

  if (auto result = assign_size(**object, "unary_request_bytes", limits.unary_request_bytes_); !result) {
    return result;
  }
  if (auto result = assign_size(**object, "unary_response_bytes", limits.unary_response_bytes_); !result) {
    return result;
  }
  if (auto result = assign_size(**object, "stream_message_bytes", limits.stream_message_bytes_); !result) {
    return result;
  }
  if (auto result = assign_size(**object, "subscriber_items", limits.subscriber_items_); !result) {
    return result;
  }
  if (auto result = assign_size(**object, "subscriber_bytes", limits.subscriber_bytes_); !result) {
    return result;
  }
  if (auto result = assign_duration(**object, "keepalive_interval_ms", limits.keepalive_interval_); !result) {
    return result;
  }
  if (auto result = assign_duration(**object, "default_deadline_ms", limits.default_deadline_); !result) {
    return result;
  }
  if (auto result = assign_duration(**object, "maximum_deadline_ms", limits.maximum_deadline_); !result) {
    return result;
  }
  if (auto result = assign_size(**object, "artifact_chunk_bytes", limits.artifact_chunk_bytes_); !result) {
    return result;
  }
  auto artifact_total = read_positive_integer(**object, "artifact_total_bytes", "service_plane.limits");
  if (!artifact_total) {
    return std::unexpected(artifact_total.error());
  }
  if (*artifact_total) {
    limits.artifact_total_bytes_ = **artifact_total;
  }
  if (auto result = assign_size(**object, "staging_uploads", limits.staging_uploads_); !result) {
    return result;
  }
  if (auto result = assign_duration(**object, "staging_ttl_ms", limits.staging_ttl_); !result) {
    return result;
  }
  if (auto result = assign_duration(**object, "handshake_timeout_ms", limits.handshake_timeout_); !result) {
    return result;
  }
  if (auto result = assign_size(**object, "connections", limits.connections_); !result) {
    return result;
  }
  if (auto result = assign_size(**object, "concurrent_rpcs", limits.concurrent_rpcs_); !result) {
    return result;
  }
  return assign_duration(**object, "shutdown_drain_ms", limits.shutdown_drain_);
}

auto validate_limits(const service_plane_limits& limits) -> std::expected<void, error> {
  constexpr std::size_t   max_message       = 16U * 1024U * 1024U;
  constexpr std::size_t   max_queue_items   = 4096U;
  constexpr std::size_t   max_queue_bytes   = 64U * 1024U * 1024U;
  constexpr std::uint64_t max_artifact      = 4ULL * 1024ULL * 1024ULL * 1024ULL;
  constexpr std::size_t   max_staging       = 1024U;
  constexpr std::size_t   max_connections   = 4096U;
  constexpr std::size_t   max_rpcs          = 16'384U;
  constexpr auto          max_keepalive     = std::chrono::minutes{10};
  constexpr auto          max_deadline      = std::chrono::hours{1};
  constexpr auto          max_staging_ttl   = std::chrono::hours{168};
  constexpr auto          max_handshake     = std::chrono::minutes{2};
  constexpr auto          max_shutdown      = std::chrono::minutes{5};

  if (limits.unary_request_bytes_ > max_message || limits.unary_response_bytes_ > max_message ||
      limits.stream_message_bytes_ > max_message || limits.subscriber_items_ > max_queue_items ||
      limits.subscriber_bytes_ > max_queue_bytes || limits.keepalive_interval_ > max_keepalive ||
      limits.default_deadline_ > max_deadline || limits.maximum_deadline_ > max_deadline ||
      limits.artifact_chunk_bytes_ > max_message || limits.artifact_total_bytes_ > max_artifact ||
      limits.staging_uploads_ > max_staging || limits.staging_ttl_ > max_staging_ttl ||
      limits.handshake_timeout_ > max_handshake || limits.connections_ > max_connections ||
      limits.concurrent_rpcs_ > max_rpcs || limits.shutdown_drain_ > max_shutdown) {
    return invalid("service_plane.limits: one or more values exceed the closed hard ceilings");
  }
  if (limits.default_deadline_ > limits.maximum_deadline_) {
    return invalid("service_plane.limits: default_deadline_ms must not exceed maximum_deadline_ms");
  }
  if (limits.subscriber_bytes_ < limits.stream_message_bytes_) {
    return invalid("service_plane.limits: subscriber_bytes must admit one maximum stream message");
  }
  if (limits.artifact_chunk_bytes_ > limits.stream_message_bytes_ ||
      limits.artifact_chunk_bytes_ > limits.unary_request_bytes_ ||
      limits.artifact_total_bytes_ < limits.artifact_chunk_bytes_) {
    return invalid("service_plane.limits: artifact chunk/total limits are inconsistent with message limits");
  }
  if (limits.handshake_timeout_ > limits.maximum_deadline_ || limits.shutdown_drain_ > limits.maximum_deadline_) {
    return invalid("service_plane.limits: handshake and shutdown deadlines must not exceed maximum_deadline_ms");
  }
  return {};
}

auto parse_local(const etc::json::object& root, unix_service_listener& local) -> std::expected<void, error> {
  auto object = read_object(root, "local", "service_plane");
  if (!object) {
    return std::unexpected(object.error());
  }
  if (!*object) {
    return {};
  }
  constexpr std::array keys{std::string_view{"enabled"}, std::string_view{"socket"}, std::string_view{"principal"},
                            std::string_view{"scopes"}};
  if (const auto validated = validate_keys(**object, keys, "service_plane.local"); !validated) {
    return validated;
  }
  auto enabled   = read_bool(**object, "enabled", "service_plane.local");
  auto socket    = read_string(**object, "socket", "service_plane.local");
  auto principal = read_string(**object, "principal", "service_plane.local");
  auto scopes    = read_scopes(**object, "scopes", "service_plane.local");
  if (!enabled) {
    return std::unexpected(enabled.error());
  }
  if (!socket) {
    return std::unexpected(socket.error());
  }
  if (!principal) {
    return std::unexpected(principal.error());
  }
  if (!scopes) {
    return std::unexpected(scopes.error());
  }
  if (*enabled) {
    local.enabled_ = **enabled;
  }
  if (*socket) {
    local.socket_ = std::move(**socket);
  }
  if (*principal) {
    if (!valid_identity(**principal)) {
      return invalid("service_plane.local: \"principal\" is invalid");
    }
    local.principal_ = std::move(**principal);
  }
  if (*scopes) {
    local.scopes_ = std::move(**scopes);
  }
  return {};
}

auto parse_remote(const etc::json::object& root, remote_service_listener& remote) -> std::expected<void, error> {
  auto object = read_object(root, "remote", "service_plane");
  if (!object) {
    return std::unexpected(object.error());
  }
  if (!*object) {
    return {};
  }
  constexpr std::array keys{
      std::string_view{"enabled"},     std::string_view{"bind"},        std::string_view{"trust_roots"},
      std::string_view{"certificate"}, std::string_view{"private_key"}, std::string_view{"principals"},
  };
  if (const auto validated = validate_keys(**object, keys, "service_plane.remote"); !validated) {
    return validated;
  }
  auto enabled     = read_bool(**object, "enabled", "service_plane.remote");
  auto bind        = read_string(**object, "bind", "service_plane.remote");
  auto trust_roots = read_string(**object, "trust_roots", "service_plane.remote");
  auto certificate = read_string(**object, "certificate", "service_plane.remote");
  auto private_key = read_string(**object, "private_key", "service_plane.remote");
  auto principals  = parse_principals(**object);
  if (!enabled) {
    return std::unexpected(enabled.error());
  }
  if (!bind) {
    return std::unexpected(bind.error());
  }
  if (!trust_roots) {
    return std::unexpected(trust_roots.error());
  }
  if (!certificate) {
    return std::unexpected(certificate.error());
  }
  if (!private_key) {
    return std::unexpected(private_key.error());
  }
  if (!principals) {
    return std::unexpected(principals.error());
  }

  remote.enabled_ = enabled->value_or(false);
  if (*bind) {
    remote.bind_ = std::move(**bind);
  }
  if (*trust_roots) {
    remote.trust_roots_ = std::move(**trust_roots);
  }
  if (*certificate) {
    remote.certificate_ = std::move(**certificate);
  }
  if (*private_key) {
    remote.private_key_ = std::move(**private_key);
  }
  remote.principals_ = std::move(*principals);

  const bool has_material = !remote.bind_.empty() || !remote.trust_roots_.empty() || !remote.certificate_.empty() ||
                            !remote.private_key_.empty() || !remote.principals_.empty();
  if (!remote.enabled_ && !has_material) {
    return {};
  }
  if (!validate_bind(remote.bind_) || remote.trust_roots_.empty() || remote.certificate_.empty() ||
      remote.private_key_.empty() || remote.principals_.empty()) {
    return invalid("service_plane.remote: enabled or staged remote policy must be complete");
  }
  if (const auto valid = validate_reference(remote.trust_roots_, false, "trust_roots"); !valid) {
    return valid;
  }
  if (const auto valid = validate_reference(remote.certificate_, false, "certificate"); !valid) {
    return valid;
  }
  return validate_reference(remote.private_key_, true, "private_key");
}

} // namespace

auto load_service_plane_snapshot(const std::filesystem::path& config_file,
                                 const std::filesystem::path& runtime_directory)
    -> std::expected<service_plane_snapshot, error> {
  service_plane_snapshot snapshot;
  snapshot.local_.socket_ = runtime_directory / "centuriond-v1.sock";
  if (const auto runtime = ensure_default_runtime_directory(runtime_directory); !runtime) {
    return std::unexpected(runtime.error());
  }

  std::error_code file_error;
  const bool      exists = std::filesystem::exists(config_file, file_error);
  if (file_error) {
    return invalid(std::format("cannot inspect {}: {}", config_file.string(), file_error.message()));
  }
  if (!exists) {
    if (const auto socket = validate_socket(snapshot.local_.socket_); !socket) {
      return std::unexpected(socket.error());
    }
    return snapshot;
  }

  const auto status = std::filesystem::symlink_status(config_file, file_error);
  if (file_error || !std::filesystem::is_regular_file(status)) {
    return invalid(std::format("{} must be a real regular file", config_file.string()));
  }
  const auto size = std::filesystem::file_size(config_file, file_error);
  if (file_error || size > max_configuration_bytes) {
    return invalid(std::format("{} exceeds the {} byte configuration ceiling", config_file.string(),
                               max_configuration_bytes));
  }
  std::ifstream input(config_file, std::ios::binary);
  if (!input) {
    return invalid(std::format("{} is unreadable", config_file.string()));
  }
  const std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  auto              document = etc::json::document::parse(text);
  if (!document) {
    return invalid(std::format("{}: {}", config_file.string(), document.error().message()));
  }
  auto root = document->root().get_object();
  if (!root) {
    return invalid(std::format("{}: root must be an object", config_file.string()));
  }
  constexpr std::array keys{std::string_view{"schema"}, std::string_view{"local"}, std::string_view{"remote"},
                            std::string_view{"limits"}};
  if (const auto validated = validate_keys(*root, keys, "service_plane"); !validated) {
    return std::unexpected(validated.error());
  }
  auto schema = read_positive_integer(*root, "schema", "service_plane");
  if (!schema) {
    return std::unexpected(schema.error());
  }
  if (!*schema || **schema != 1U) {
    return invalid("service_plane: \"schema\" must be exactly 1");
  }

  if (auto parsed = parse_local(*root, snapshot.local_); !parsed) {
    return std::unexpected(parsed.error());
  }
  if (auto parsed = parse_remote(*root, snapshot.remote_); !parsed) {
    return std::unexpected(parsed.error());
  }
  if (auto parsed = parse_limits(*root, snapshot.limits_); !parsed) {
    return std::unexpected(parsed.error());
  }
  if (auto validated = validate_limits(snapshot.limits_); !validated) {
    return std::unexpected(validated.error());
  }
  if (snapshot.local_.enabled_) {
    if (!valid_identity(snapshot.local_.principal_) || snapshot.local_.scopes_.empty()) {
      return invalid("service_plane.local: enabled listener requires an explicit principal and scopes");
    }
    if (const auto socket = validate_socket(snapshot.local_.socket_); !socket) {
      return std::unexpected(socket.error());
    }
  }
  return snapshot;
}

auto find_certificate_principal(const service_plane_snapshot& snapshot, std::string_view fingerprint) noexcept
    -> const certificate_principal* {
  const auto found =
      std::ranges::find(snapshot.remote_.principals_, fingerprint, &certificate_principal::fingerprint_);
  return found == snapshot.remote_.principals_.end() ? nullptr : std::addressof(*found);
}

auto project_service_plane_launcher(const service_plane_snapshot& snapshot, const std::filesystem::path& config_file)
    -> service_plane_launcher_projection {
  service_plane_launcher_projection projection{
      .files_ = {{.source_ = config_file, .target_ = config_file, .read_only_ = true}},
      .environment_ = {{.name_ = "CENTURION_SERVICE_PLANE_CONFIG", .value_ = config_file.string()}},
  };
  if (snapshot.remote_.enabled_) {
    for (const auto& path :
         {std::cref(snapshot.remote_.trust_roots_), std::cref(snapshot.remote_.certificate_),
          std::cref(snapshot.remote_.private_key_)}) {
      if (std::ranges::none_of(projection.files_, [&](const auto& file) { return file.source_ == path.get(); })) {
        projection.files_.push_back(
            launcher_file_mount{.source_ = path.get(), .target_ = path.get(), .read_only_ = true});
      }
    }
  }
  return projection;
}

} // namespace centurion::config
