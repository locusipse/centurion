/**
 * @file
 * @brief Implements loading, validation and digesting of provider configuration.
 * @see centurion.config:providers
 */
module;

#include <sys/stat.h>
#include <unistd.h>

module centurion.config;

import :fields;
import centurion.crypto;
import etc.json;
import std;

namespace centurion::config {
namespace {

using fields::invalid;
using fields::member_at;
using fields::read_bool;
using fields::read_object;
using fields::read_string;
using fields::validate_keys;

constexpr std::size_t max_document_bytes = 64U * 1024U;

/// The vendors a provider adapter exists for. A name outside this set would
/// configure a launch nothing can build argv for, so it is refused at load.
constexpr std::array known_vendors{std::string_view{"claude"}, std::string_view{"codex"}, std::string_view{"fixture"}};

constexpr std::array root_keys{std::string_view{"schema_version"}, std::string_view{"providers"}};

constexpr std::array vendor_keys{std::string_view{"command"},          std::string_view{"credential"},
                                 std::string_view{"state_dir"},        std::string_view{"path"},
                                 std::string_view{"version_range"},    std::string_view{"default_model"},
                                 std::string_view{"default_deadline"}, std::string_view{"usage_trusted"}};

constexpr std::array version_range_keys{std::string_view{"at_least"}, std::string_view{"below"}};

auto has_nul(std::string_view text) -> bool {
  return text.contains('\0');
}

auto required_string(const etc::json::object& object, std::string_view key, std::string_view context)
    -> std::expected<std::string, error> {
  auto value = read_string(object, key, context);
  if (!value) {
    return std::unexpected(value.error());
  }
  if (!*value) {
    return invalid(std::format("{}: \"{}\" is required", context, key));
  }
  if ((*value)->empty() || has_nul(**value)) {
    return invalid(std::format("{}: \"{}\" must be a non-empty string without NUL", context, key));
  }
  return std::move(**value);
}

auto absolute_path(const etc::json::object& object, std::string_view key, std::string_view context)
    -> std::expected<std::filesystem::path, error> {
  auto text = required_string(object, key, context);
  if (!text) {
    return std::unexpected(text.error());
  }
  std::filesystem::path path(*text);
  if (!path.is_absolute()) {
    return invalid(std::format("{}: \"{}\" must be an absolute path", context, key));
  }
  return path;
}

/// A `file:` credential must be something only this user can read: owned by
/// the daemon's user, a single-link regular file (no symlink or hard-link
/// indirection), with no group or other permission bits at all.
auto validate_credential_file(const std::filesystem::path& file, std::string_view context) -> std::expected<void, error> {
  struct stat metadata{};
  if (::lstat(file.c_str(), &metadata) != 0) {
    return invalid(std::format("{}: credential file {} cannot be inspected", context, file.string()));
  }
  if (!S_ISREG(metadata.st_mode) || metadata.st_nlink != 1 || metadata.st_uid != ::geteuid()) {
    return invalid(
        std::format("{}: credential file {} must be a uniquely linked regular file owned by this user", context, file.string()));
  }
  if ((metadata.st_mode & 0077) != 0) {
    return invalid(std::format("{}: credential file {} must not be readable or writable by group or others (mode {:o})", context,
                               file.string(), metadata.st_mode & 0777));
  }
  return {};
}

auto parse_credential(std::string_view text, std::string_view context) -> std::expected<provider_credential, error> {
  if (text == "none") {
    return provider_credential{};
  }
  if (text.starts_with("env:")) {
    const auto name = text.substr(4);
    // Tech spec D10: non-empty, no `=`, no NUL. A name with `=` would split
    // the child's environment entry into a different variable than intended.
    if (name.empty() || name.contains('=') || has_nul(name)) {
      return invalid(
          std::format("{}: credential variable name \"{}\" must be non-empty and contain no '=' or NUL", context, name));
    }
    return provider_credential{.source_ = credential_source::environment, .variable_ = std::string(name), .file_ = {}};
  }
  if (text.starts_with("file:")) {
    const std::filesystem::path file(text.substr(5));
    if (!file.is_absolute()) {
      return invalid(std::format("{}: credential file must be an absolute path", context));
    }
    if (const auto safe = validate_credential_file(file, context); !safe) {
      return std::unexpected(safe.error());
    }
    return provider_credential{.source_ = credential_source::file, .variable_ = {}, .file_ = file};
  }
  // The diagnostic names the source kind, never the rest of the text: an
  // operator who pasted a secret here by mistake must not see it echoed.
  const auto kind = text.substr(0, text.find(':'));
  return invalid(std::format("{}: credential source \"{}\" is not one of none, env:, file:", context,
                             kind.size() == text.size() ? std::string_view{"<unprefixed>"} : kind));
}

auto parse_path_list(const etc::json::object& object, std::string_view context)
    -> std::expected<std::vector<std::filesystem::path>, error> {
  const auto value = member_at(object, "path");
  if (!value) {
    return invalid(std::format("{}: \"path\" is required", context));
  }
  auto array = value->get_array();
  if (!array || array->size() == 0U) {
    return invalid(std::format("{}: \"path\" must be a non-empty array of absolute directories", context));
  }
  std::vector<std::filesystem::path> directories;
  for (const auto& element : *array) {
    auto text = element.get<std::string>();
    // `:` separates PATH entries, so an entry containing one would silently
    // become two directories in the child.
    if (!text || text->empty() || has_nul(*text) || text->contains(':') || !std::filesystem::path(*text).is_absolute()) {
      return invalid(std::format("{}: every \"path\" entry must be an absolute directory without ':' or NUL", context));
    }
    directories.emplace_back(std::move(*text));
  }
  return directories;
}

auto parse_version_range(const etc::json::object& object, std::string_view context)
    -> std::expected<provider_version_range, error> {
  auto range = read_object(object, "version_range", context);
  if (!range) {
    return std::unexpected(range.error());
  }
  if (!*range) {
    return invalid(std::format("{}: \"version_range\" is required", context));
  }
  const auto range_context = std::format("{}.version_range", context);
  if (const auto keys = validate_keys(**range, version_range_keys, range_context); !keys) {
    return std::unexpected(keys.error());
  }
  auto at_least = required_string(**range, "at_least", range_context);
  if (!at_least) {
    return std::unexpected(at_least.error());
  }
  auto below = required_string(**range, "below", range_context);
  if (!below) {
    return std::unexpected(below.error());
  }
  const auto order = compare_versions(*at_least, *below);
  if (!order) {
    return invalid(std::format("{}: bounds must be dotted numeric versions such as \"2.1.0\"", range_context));
  }
  if (*order >= 0) {
    return invalid(std::format("{}: \"at_least\" must be below \"below\"", range_context));
  }
  return provider_version_range{.at_least_ = std::move(*at_least), .below_ = std::move(*below)};
}

/// The runtime-policy duration grammar: a positive integer with a required
/// `ms` or `s` suffix. One spelling for durations across Centurion's config.
auto parse_deadline(std::string_view text, std::string_view context) -> std::expected<std::chrono::milliseconds, error> {
  const bool milliseconds = text.ends_with("ms");
  if (!milliseconds && !text.ends_with("s")) {
    return invalid(std::format("{}: \"default_deadline\" needs a unit suffix, e.g. \"900s\" or \"1500ms\"", context));
  }
  const auto    digits = text.substr(0, text.size() - (milliseconds ? 2U : 1U));
  std::uint64_t amount{};
  const auto [end, parse_error] = std::from_chars(digits.data(), digits.data() + digits.size(), amount);
  if (digits.empty() || parse_error != std::errc{} || end != digits.data() + digits.size() || amount == 0U ||
      amount > (milliseconds ? 86'400'000ULL : 86'400ULL)) {
    return invalid(std::format("{}: \"default_deadline\" must be a positive duration of at most one day", context));
  }
  return milliseconds ? std::chrono::milliseconds{amount} : std::chrono::milliseconds{amount * 1000U};
}

auto parse_vendor(std::string_view vendor, const etc::json::object& object) -> std::expected<provider_settings, error> {
  const auto context = std::format("providers.{}", vendor);
  if (const auto keys = validate_keys(object, vendor_keys, context); !keys) {
    return std::unexpected(keys.error());
  }
  provider_settings settings;
  settings.vendor_ = std::string(vendor);

  auto command = absolute_path(object, "command", context);
  if (!command) {
    return std::unexpected(command.error());
  }
  settings.command_ = std::move(*command);

  auto credential_text = required_string(object, "credential", context);
  if (!credential_text) {
    return std::unexpected(credential_text.error());
  }
  auto credential = parse_credential(*credential_text, context);
  if (!credential) {
    return std::unexpected(credential.error());
  }
  settings.credential_ = std::move(*credential);

  auto state_dir = absolute_path(object, "state_dir", context);
  if (!state_dir) {
    return std::unexpected(state_dir.error());
  }
  settings.state_dir_ = std::move(*state_dir);

  auto path = parse_path_list(object, context);
  if (!path) {
    return std::unexpected(path.error());
  }
  settings.path_ = std::move(*path);

  auto range = parse_version_range(object, context);
  if (!range) {
    return std::unexpected(range.error());
  }
  settings.version_range_ = std::move(*range);

  auto model = read_string(object, "default_model", context);
  if (!model) {
    return std::unexpected(model.error());
  }
  if (*model) {
    if ((*model)->empty() || has_nul(**model)) {
      return invalid(std::format("{}: \"default_model\" must be a non-empty string without NUL", context));
    }
    settings.default_model_ = std::move(**model);
  }

  auto deadline_text = read_string(object, "default_deadline", context);
  if (!deadline_text) {
    return std::unexpected(deadline_text.error());
  }
  if (*deadline_text) {
    auto deadline = parse_deadline(**deadline_text, context);
    if (!deadline) {
      return std::unexpected(deadline.error());
    }
    settings.default_deadline_ = *deadline;
  }

  auto trusted = read_bool(object, "usage_trusted", context);
  if (!trusted) {
    return std::unexpected(trusted.error());
  }
  settings.usage_trusted_ = *trusted;
  return settings;
}

} // namespace

auto compare_versions(std::string_view left, std::string_view right) -> std::optional<int> {
  const auto components = [](std::string_view text) -> std::optional<std::vector<std::uint64_t>> {
    if (text.empty()) {
      return std::nullopt;
    }
    std::vector<std::uint64_t> parts;
    for (const auto piece : std::views::split(text, '.')) {
      const std::string_view digits(piece.begin(), piece.end());
      std::uint64_t          number{};
      const auto [end, parse_error] = std::from_chars(digits.data(), digits.data() + digits.size(), number);
      if (digits.empty() || parse_error != std::errc{} || end != digits.data() + digits.size()) {
        return std::nullopt;
      }
      parts.push_back(number);
    }
    return parts;
  };
  auto lhs = components(left);
  auto rhs = components(right);
  if (!lhs || !rhs) {
    return std::nullopt;
  }
  const auto width = std::max(lhs->size(), rhs->size());
  lhs->resize(width, 0U);
  rhs->resize(width, 0U);
  const auto order = *lhs <=> *rhs;
  return order < 0 ? -1 : (order > 0 ? 1 : 0);
}

auto parse_provider_configuration(std::string_view text) -> std::expected<provider_configuration, error> {
  auto document = etc::json::document::parse(text);
  if (!document) {
    return invalid(std::format("providers: {}", document.error().message()));
  }
  auto root = document->root().get_object();
  if (!root) {
    return invalid("providers: root must be an object");
  }
  if (const auto keys = validate_keys(*root, root_keys, "providers"); !keys) {
    return std::unexpected(keys.error());
  }
  const auto version = member_at(*root, "schema_version");
  if (!version) {
    return invalid("providers: \"schema_version\" is required");
  }
  const auto version_number = version->get<std::int64_t>();
  if (!version_number || *version_number != 1) {
    return invalid("providers: \"schema_version\" must be 1");
  }

  auto vendors = read_object(*root, "providers", "providers");
  if (!vendors) {
    return std::unexpected(vendors.error());
  }
  provider_configuration configuration;
  if (!*vendors) {
    return configuration;
  }
  std::vector<std::string_view> seen;
  for (const auto& member : **vendors) {
    if (!std::ranges::contains(known_vendors, member.key_)) {
      return invalid(std::format("providers: unknown vendor \"{}\" (expected claude, codex or fixture)", member.key_));
    }
    if (std::ranges::contains(seen, member.key_)) {
      return invalid(std::format("providers: duplicate vendor \"{}\"", member.key_));
    }
    seen.push_back(member.key_);
    auto object = member.value_.get_object();
    if (!object) {
      return invalid(std::format("providers.{}: must be an object", member.key_));
    }
    auto settings = parse_vendor(member.key_, *object);
    if (!settings) {
      return std::unexpected(settings.error());
    }
    configuration.providers_.push_back(std::move(*settings));
  }
  std::ranges::sort(configuration.providers_, {}, &provider_settings::vendor_);
  return configuration;
}

auto load_provider_configuration(const std::filesystem::path& file) -> std::expected<provider_configuration, error> {
  if (!file.is_absolute()) {
    return invalid(std::format("providers: {} must be an absolute path", file.string()));
  }
  std::error_code file_error;
  const auto      status = std::filesystem::symlink_status(file, file_error);
  if (file_error || !std::filesystem::is_regular_file(status)) {
    return invalid(std::format("providers: {} must be a real regular file", file.string()));
  }
  const auto size = std::filesystem::file_size(file, file_error);
  if (file_error || size > max_document_bytes) {
    return invalid(std::format("providers: {} exceeds the {} byte ceiling", file.string(), max_document_bytes));
  }
  std::ifstream input(file, std::ios::binary);
  if (!input) {
    return invalid(std::format("providers: {} is unreadable", file.string()));
  }
  const std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  return parse_provider_configuration(text);
}

auto provider_configuration_digest(const provider_configuration& configuration) -> std::string {
  // Length-prefixed fields, so no value can be crafted to read as a field
  // boundary and make two different configurations render identically.
  std::string canonical = "centurion.providers.v1\n";
  const auto  field     = [&canonical](std::string_view name, std::string_view value) {
    canonical += std::format("{}:{}:{}\n", name, value.size(), value);
  };
  for (const auto& provider : configuration.providers_) {
    field("vendor", provider.vendor_);
    field("command", provider.command_.string());
    switch (provider.credential_.source_) {
    case credential_source::none:
      field("credential", "none");
      break;
    case credential_source::environment:
      field("credential", "env");
      field("credential.variable", provider.credential_.variable_);
      break;
    case credential_source::file:
      field("credential", "file");
      field("credential.file", provider.credential_.file_.string());
      break;
    }
    field("state_dir", provider.state_dir_.string());
    for (const auto& directory : provider.path_) {
      field("path", directory.string());
    }
    field("version_range.at_least", provider.version_range_.at_least_);
    field("version_range.below", provider.version_range_.below_);
    field("default_model", provider.default_model_.value_or(""));
    field("default_model.set", provider.default_model_ ? "1" : "0");
    field("default_deadline_ms",
          provider.default_deadline_ ? std::format("{}", provider.default_deadline_->count()) : std::string{"unset"});
    field("usage_trusted", provider.usage_trusted_ ? (*provider.usage_trusted_ ? "true" : "false") : std::string_view{"unset"});
  }
  return crypto::sha256_hex(canonical);
}

auto find_provider(const provider_configuration& configuration, std::string_view vendor) noexcept -> const provider_settings* {
  const auto found = std::ranges::find(configuration.providers_, vendor, &provider_settings::vendor_);
  return found == configuration.providers_.end() ? nullptr : &*found;
}

} // namespace centurion::config
