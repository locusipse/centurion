/**
 * @file
 * @brief Implementation of the configured bundle directory (ADR-0055).
 */
module centurion.daemon.bundles;

import std;
import etc.json;
import centurion.crypto;
import centurion.store;

namespace centurion::daemon {
namespace {

/** @brief The manifest file that makes a subdirectory a bundle. */
constexpr std::string_view manifest_file = "bundle.json";

/** @brief The only manifest schema this daemon understands. */
constexpr std::int64_t supported_schema_version = 1;

/** @brief Build a classified failure. */
auto fail(bundle_load_failure kind, std::string bundle, std::string message) -> std::unexpected<bundle_load_error> {
  return std::unexpected(bundle_load_error{.kind_ = kind, .bundle_ = std::move(bundle), .message_ = std::move(message)});
}

/** @brief Read a whole file, or classify why it could not be read. */
auto read_file(const std::filesystem::path& path) -> std::expected<std::string, std::string> {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    return std::unexpected(std::format("cannot open {}", path.string()));
  }
  std::string contents{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  if (input.bad()) {
    return std::unexpected(std::format("cannot read {}", path.string()));
  }
  return contents;
}

/** @brief Whether `entry` stays inside `directory` once resolved. */
auto stays_within(const std::filesystem::path& directory, const std::filesystem::path& entry) -> bool {
  std::error_code failure;
  const auto      base   = std::filesystem::weakly_canonical(directory, failure);
  const auto      target = std::filesystem::weakly_canonical(entry, failure);
  if (failure) {
    return false;
  }
  auto base_part   = base.begin();
  auto target_part = target.begin();
  for (; base_part != base.end(); ++base_part, ++target_part) {
    if (target_part == target.end() || *base_part != *target_part) {
      return false;
    }
  }
  return true;
}

} // namespace

auto bundle_load_error::text() const -> std::string {
  return bundle_.empty() ? message_ : std::format("bundle '{}': {}", bundle_, message_);
}

auto parse_bundle_manifest(std::string_view text) -> std::expected<bundle_manifest, bundle_load_error> {
  auto document = etc::json::document::parse(text);
  if (!document) {
    return fail(bundle_load_failure::malformed, {},
                std::format("manifest is not JSON: {}", std::string(document.error().message())));
  }
  auto root = document->root().get_object();
  if (!root) {
    return fail(bundle_load_failure::malformed, {}, "manifest is not a JSON object");
  }

  bundle_manifest          manifest;
  bool                     saw_schema_version = false;
  bool                     saw_input_contract = false;
  std::vector<std::string> missing;

  // The manifest is CLOSED: an unknown key is refused, never ignored, the same
  // rule the daemon's own configuration schema applies. A silently ignored key
  // is how a typo'd `authorized_principals` becomes an inert bundle nobody can
  // start, diagnosed as an authorization puzzle rather than a spelling error.
  for (auto member : *root) {
    const auto key = member.key_;
    if (key == "schema_version") {
      auto value = member.value_.get<std::int64_t>();
      if (!value || *value != supported_schema_version) {
        return fail(bundle_load_failure::malformed, {}, std::format("schema_version must be {}", supported_schema_version));
      }
      saw_schema_version = true;
    } else if (key == "name") {
      auto value = member.value_.get<std::string>();
      if (!value || value->empty()) {
        return fail(bundle_load_failure::malformed, {}, "name must be a non-empty string");
      }
      manifest.name_ = *value;
    } else if (key == "version") {
      auto value = member.value_.get<std::uint64_t>();
      if (!value || *value == 0) {
        return fail(bundle_load_failure::malformed, {}, "version must be an integer greater than zero");
      }
      manifest.version_ = *value;
    } else if (key == "entry") {
      auto value = member.value_.get<std::string>();
      if (!value || value->empty()) {
        return fail(bundle_load_failure::malformed, {}, "entry must be a non-empty string");
      }
      manifest.entry_ = *value;
    } else if (key == "lua_version") {
      auto value = member.value_.get<std::string>();
      if (!value || value->empty()) {
        return fail(bundle_load_failure::malformed, {}, "lua_version must be a non-empty string");
      }
      manifest.lua_version_ = *value;
    } else if (key == "engine_version") {
      auto value = member.value_.get<std::string>();
      if (!value || value->empty()) {
        return fail(bundle_load_failure::malformed, {}, "engine_version must be a non-empty string");
      }
      manifest.engine_version_ = *value;
    } else if (key == "input_contract") {
      if (member.value_.type() != etc::json::value_type::object) {
        return fail(bundle_load_failure::malformed, {}, "input_contract must be a JSON object");
      }
      // Minified here so the frozen contract text and its digest are the host's
      // canonical rendering, not the manifest's incidental whitespace.
      auto canonical = etc::json::minify(member.value_);
      if (!canonical) {
        return fail(bundle_load_failure::malformed, {},
                    std::format("input_contract cannot be canonicalized: {}", std::string(canonical.error().message())));
      }
      manifest.input_contract_json_ = std::move(*canonical);
      saw_input_contract            = true;
    } else if (key == "authorized_principals") {
      auto principals = member.value_.get_array();
      if (!principals) {
        return fail(bundle_load_failure::malformed, {}, "authorized_principals must be an array of strings");
      }
      for (auto principal : *principals) {
        auto value = principal.get<std::string>();
        if (!value || value->empty()) {
          return fail(bundle_load_failure::malformed, {}, "authorized_principals must hold non-empty strings");
        }
        manifest.authorized_principals_.push_back(*value);
      }
    } else if (key == "capabilities") {
      // What this bundle's runs may exercise through gated contracts
      // (ADR-0068). Optional, and absent means none. Installing the manifest is
      // the operator's grant, so an unregistered capability refuses the bundle
      // by name rather than being dropped.
      auto capabilities = member.value_.get_array();
      if (!capabilities) {
        return fail(bundle_load_failure::malformed, {}, "capabilities must be an array of strings");
      }
      for (auto capability : *capabilities) {
        auto value = capability.get<std::string>();
        if (!value || !store::registered_capability(*value)) {
          return fail(bundle_load_failure::malformed, {},
                      value ? std::format("capability '{}' is not in the gap register", *value)
                            : std::string{"capabilities must hold strings"});
        }
        if (std::ranges::contains(manifest.capabilities_, *value)) {
          return fail(bundle_load_failure::malformed, {}, std::format("capability '{}' is listed twice", *value));
        }
        manifest.capabilities_.push_back(*value);
      }
      std::ranges::sort(manifest.capabilities_);
    } else {
      return fail(bundle_load_failure::malformed, {}, std::format("unknown manifest key '{}'", key));
    }
  }

  if (!saw_schema_version) {
    missing.emplace_back("schema_version");
  }
  if (manifest.name_.empty()) {
    missing.emplace_back("name");
  }
  if (manifest.version_ == 0) {
    missing.emplace_back("version");
  }
  if (manifest.entry_.empty()) {
    missing.emplace_back("entry");
  }
  if (manifest.lua_version_.empty()) {
    missing.emplace_back("lua_version");
  }
  if (manifest.engine_version_.empty()) {
    missing.emplace_back("engine_version");
  }
  if (!saw_input_contract) {
    missing.emplace_back("input_contract");
  }
  if (!missing.empty()) {
    // `authorized_principals` is deliberately absent from this list: an empty
    // set is a legitimate, inert bundle under ADR-0047, and so is an omitted
    // one. Fail-closed is the same answer either way.
    return fail(bundle_load_failure::malformed, {}, std::format("manifest is missing required key(s): {}", [&missing] {
                  std::string joined;
                  for (const auto& key : missing) {
                    joined += joined.empty() ? key : std::format(", {}", key);
                  }
                  return joined;
                }()));
  }
  return manifest;
}

auto install_bundles(const std::filesystem::path& directory, const std::filesystem::path& database_path,
                     store::timestamp installed_at) -> std::expected<std::vector<installed_bundle_report>, bundle_load_error> {
  if (directory.empty()) {
    return std::vector<installed_bundle_report>{};
  }

  std::error_code failure;
  if (!std::filesystem::is_directory(directory, failure)) {
    return fail(bundle_load_failure::unreadable, {}, std::format("bundles_dir {} is not a directory", directory.string()));
  }

  // Sorted so the installation order — and therefore the first failure a
  // misconfigured directory reports — does not depend on readdir order.
  std::vector<std::filesystem::path> candidates;
  for (const auto& entry : std::filesystem::directory_iterator(directory, failure)) {
    if (entry.is_directory(failure) && std::filesystem::exists(entry.path() / manifest_file, failure)) {
      candidates.push_back(entry.path());
    }
  }
  if (failure) {
    return fail(bundle_load_failure::unreadable, {},
                std::format("cannot read bundles_dir {}: {}", directory.string(), failure.message()));
  }
  std::ranges::sort(candidates);
  if (candidates.empty()) {
    return std::vector<installed_bundle_report>{};
  }

  auto database = store::database::open(store::options{.path_ = database_path});
  if (!database) {
    return fail(bundle_load_failure::unreadable, {},
                std::format("open {}: {}", database_path.string(), std::string(database.error().message())));
  }
  store::bundle_repository             repository(*database);
  crypto::uuid_v7_source               identifiers;
  std::vector<installed_bundle_report> reports;

  for (const auto& bundle_directory : candidates) {
    const auto name = bundle_directory.filename().string();

    auto manifest_text = read_file(bundle_directory / manifest_file);
    if (!manifest_text) {
      return fail(bundle_load_failure::unreadable, name, manifest_text.error());
    }
    auto manifest = parse_bundle_manifest(*manifest_text);
    if (!manifest) {
      return fail(manifest.error().kind_, name, manifest.error().message_);
    }

    const auto entry_path = bundle_directory / manifest->entry_;
    if (!stays_within(bundle_directory, entry_path)) {
      return fail(bundle_load_failure::malformed, name,
                  std::format("entry '{}' resolves outside the bundle directory", manifest->entry_));
    }
    auto source = read_file(entry_path);
    if (!source) {
      return fail(bundle_load_failure::unreadable, name, source.error());
    }
    manifest->source_                = std::move(*source);
    manifest->source_sha256_         = crypto::sha256_hex(manifest->source_);
    manifest->input_contract_sha256_ = crypto::sha256_hex(manifest->input_contract_json_);

    auto installed = repository.install(store::install_workflow_bundle_request{
        .id_       = identifiers(),
        .identity_ = store::workflow_bundle_identity{.name_                  = manifest->name_,
                                                     .version_               = manifest->version_,
                                                     .input_contract_json_   = manifest->input_contract_json_,
                                                     .input_contract_sha256_ = manifest->input_contract_sha256_,
                                                     .authorized_principals_ = manifest->authorized_principals_},
        .definition_ =
            store::workflow_definition{
                .id_                    = identifiers(),
                .name_                  = manifest->name_,
                .version_               = manifest->version_,
                .source_                = manifest->source_,
                .source_sha256_         = manifest->source_sha256_,
                .lua_version_           = manifest->lua_version_,
                .engine_version_        = manifest->engine_version_,
                .capabilities_json_     = "{}",
                .default_policy_json_   = "{}",
                .origin_                = store::workflow_origin::file,
                .created_by_session_id_ = std::nullopt,
                .created_at_            = installed_at,
                .capability_grants_     = manifest->capabilities_,
            },
        .installed_at_ = installed_at,
    });
    if (!installed) {
      // A changed bundle under an installed name@version lands here as the
      // repository's redefinition refusal (ADR-0047), which is exactly the
      // "edited the Lua, forgot to bump the version" mistake.
      return fail(bundle_load_failure::install, name, std::string(installed.error().message()));
    }

    if (auto published = repository.publish(manifest->name_, manifest->version_, installed_at); !published) {
      return fail(bundle_load_failure::publish, name, std::string(published.error().message()));
    }

    reports.push_back(installed_bundle_report{.qualified_name_ = installed->bundle_.qualified_name_,
                                              .source_sha256_  = manifest->source_sha256_,
                                              .reinstalled_    = installed->reinstalled_});
  }
  return reports;
}

} // namespace centurion::daemon
