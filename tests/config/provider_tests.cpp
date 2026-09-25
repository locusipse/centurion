// Provider configuration (plan 1045 task 6592).

#include <catch2/catch_test_macros.hpp>
#include <cstdlib>
#include <sys/stat.h>

import centurion.config;
import std;

namespace {

using centurion::config::compare_versions;
using centurion::config::credential_source;
using centurion::config::find_provider;
using centurion::config::load_provider_configuration;
using centurion::config::parse_provider_configuration;
using centurion::config::provider_configuration_digest;

/// A temp directory that removes itself.
class scratch_directory {
  std::filesystem::path _root;

public:
  explicit scratch_directory(std::string_view tag)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-providers-{}-{}", tag, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_root);
  }
  ~scratch_directory() {
    std::error_code ignored;
    std::filesystem::remove_all(_root, ignored);
  }
  scratch_directory(const scratch_directory&)                    = delete;
  auto operator=(const scratch_directory&) -> scratch_directory& = delete;

  [[nodiscard]] auto path() const -> const std::filesystem::path& {
    return _root;
  }

  [[nodiscard]] auto write(std::string_view name, std::string_view text, std::filesystem::perms mode) const
      -> std::filesystem::path {
    const auto file = _root / name;
    std::ofstream(file, std::ios::binary) << text;
    std::filesystem::permissions(file, mode, std::filesystem::perm_options::replace);
    return file;
  }
};

/// One vendor's object with `credential` and one extra field substituted in.
auto vendor_json(std::string_view credential = R"("none")", std::string_view extra = "") -> std::string {
  return std::format(R"({{
      "command": "/opt/vendor/bin/fixture-vendor",
      "credential": {},
      "state_dir": "/home/operator/.fixture",
      "path": ["/opt/vendor/bin", "/usr/bin", "/bin"],
      "version_range": {{"at_least": "1.4.0", "below": "2.0.0"}}{}
    }})",
                     credential, extra);
}

/// `text` with the one occurrence of `from` replaced by `to`; the case fails if `from` is absent.
auto replaced(std::string text, std::string_view from, std::string_view to) -> std::string {
  const auto at = text.find(from);
  INFO(from);
  REQUIRE(at != std::string::npos);
  text.replace(at, from.size(), to);
  return text;
}

auto document(std::string_view vendors) -> std::string {
  return std::format(R"({{"schema_version": 1, "providers": {{{}}}}})", vendors);
}

auto refusal_of(std::string_view text) -> std::string {
  auto parsed = parse_provider_configuration(text);
  INFO(text);
  REQUIRE_FALSE(parsed.has_value());
  return std::string(parsed.error().message());
}

} // namespace

TEST_CASE("a complete provider configuration loads every field", "[config][providers][6592]") {
  const auto text = document(
      std::format(R"("fixture": {}, "codex": {})",
                  vendor_json(R"("env:FIXTURE_TOKEN")",
                              R"(, "default_model": "fixture-large", "default_deadline": "900s", "usage_trusted": true)"),
                  vendor_json()));
  auto parsed = parse_provider_configuration(text);
  INFO((parsed.has_value() ? std::string{} : std::string(parsed.error().message())));
  REQUIRE(parsed.has_value());

  // Sorted by vendor, whatever order the document used.
  REQUIRE(parsed->providers_.size() == 2U);
  CHECK(parsed->providers_[0].vendor_ == "codex");
  CHECK(parsed->providers_[1].vendor_ == "fixture");

  const auto* fixture = find_provider(*parsed, "fixture");
  REQUIRE(fixture != nullptr);
  CHECK(fixture->command_ == "/opt/vendor/bin/fixture-vendor");
  CHECK(fixture->credential_.source_ == credential_source::environment);
  CHECK(fixture->credential_.variable_ == "FIXTURE_TOKEN");
  CHECK(fixture->state_dir_ == "/home/operator/.fixture");
  CHECK(fixture->path_ == std::vector<std::filesystem::path>{"/opt/vendor/bin", "/usr/bin", "/bin"});
  CHECK(fixture->version_range_.at_least_ == "1.4.0");
  CHECK(fixture->version_range_.below_ == "2.0.0");
  CHECK(fixture->default_model_ == std::optional<std::string>{"fixture-large"});
  CHECK(fixture->default_deadline_ == std::optional{std::chrono::milliseconds{900'000}});
  CHECK(fixture->usage_trusted_ == std::optional{true});

  // Optional fields left out stay unset rather than acquiring a value.
  const auto* codex = find_provider(*parsed, "codex");
  REQUIRE(codex != nullptr);
  CHECK(codex->credential_.source_ == credential_source::none);
  CHECK_FALSE(codex->default_model_.has_value());
  CHECK_FALSE(codex->default_deadline_.has_value());
  CHECK_FALSE(codex->usage_trusted_.has_value());

  CHECK(find_provider(*parsed, "claude") == nullptr);
}

TEST_CASE("a document with no providers configures none", "[config][providers][6592]") {
  for (const auto* text : {R"({"schema_version": 1})", R"({"schema_version": 1, "providers": {}})"}) {
    INFO(text);
    auto parsed = parse_provider_configuration(text);
    REQUIRE(parsed.has_value());
    CHECK(parsed->providers_.empty());
  }
}

TEST_CASE("the digest carries the credential's name and never its value", "[config][providers][6592]") {
  // The scenario's two halves: the variable NAME is configuration, so renaming
  // it must change the fingerprint; the VALUE is a secret, so no value may
  // reach it. The daemon's environment is set to two different values between
  // loads to show the value is not being read.
  const auto with_variable = [](std::string_view name) {
    auto parsed =
        parse_provider_configuration(document(std::format(R"("fixture": {})", vendor_json(std::format(R"("env:{}")", name)))));
    REQUIRE(parsed.has_value());
    return provider_configuration_digest(*parsed);
  };

  REQUIRE(::setenv("CENTURION_6592_CANARY", "canary-value-one-6592", 1) == 0);
  const auto first = with_variable("CENTURION_6592_CANARY");
  REQUIRE(::setenv("CENTURION_6592_CANARY", "canary-value-two-6592", 1) == 0);
  const auto second = with_variable("CENTURION_6592_CANARY");
  ::unsetenv("CENTURION_6592_CANARY");

  CHECK(first == second);
  CHECK(first.size() == 64U);
  CHECK_FALSE(first.contains("canary"));
  CHECK(with_variable("CENTURION_6592_RENAMED") != first);
}

TEST_CASE("every configured field moves the digest", "[config][providers][6592]") {
  // A field left out of the canonical rendering would let a configuration
  // change without the fingerprint noticing. Each variant differs from the
  // base in exactly one field.
  const auto digest_of = [](const std::string& vendor) {
    auto parsed = parse_provider_configuration(document(std::format(R"("fixture": {})", vendor)));
    INFO(vendor);
    REQUIRE(parsed.has_value());
    return provider_configuration_digest(*parsed);
  };
  const auto base = digest_of(vendor_json());

  const std::vector<std::string> variants{
      replaced(vendor_json(), "fixture-vendor", "other-vendor-x"),
      vendor_json(R"("env:TOKEN")"),
      replaced(vendor_json(), "/home/operator/.fixture", "/home/operator/.fixtur2"),
      replaced(vendor_json(), R"("/usr/bin", "/bin")", R"("/bin", "/usr/bin")"),
      replaced(vendor_json(), "1.4.0", "1.4.1"),
      replaced(vendor_json(), "2.0.0", "2.0.1"),
      vendor_json(R"("none")", R"(, "default_model": "m")"),
      vendor_json(R"("none")", R"(, "default_deadline": "60s")"),
      vendor_json(R"("none")", R"(, "usage_trusted": false)"),
      vendor_json(R"("none")", R"(, "usage_trusted": true)"),
  };
  std::set<std::string> seen{base};
  for (const auto& variant : variants) {
    const auto digest = digest_of(variant);
    INFO(variant);
    CHECK(digest != base);
    seen.insert(digest);
  }
  CHECK(seen.size() == variants.size() + 1U);
}

TEST_CASE("no value can impersonate a field boundary in the digest", "[config][providers][6592]") {
  // A state directory containing "\npath:/extra" renders, field by naive
  // field, exactly like a real extra PATH entry. Two different launches must
  // never share a fingerprint, so each field is length-prefixed.
  const auto digest_of = [](const std::string& vendor) {
    auto parsed = parse_provider_configuration(document(std::format(R"("fixture": {})", vendor)));
    INFO(vendor);
    REQUIRE(parsed.has_value());
    return provider_configuration_digest(*parsed);
  };
  const auto smuggled = digest_of(replaced(vendor_json(), "/home/operator/.fixture", R"(/home/operator/.fixture\npath:/extra)"));
  const auto genuine  = digest_of(replaced(vendor_json(), R"(["/opt/vendor/bin")", R"(["/extra", "/opt/vendor/bin")"));
  CHECK(smuggled != genuine);
}

TEST_CASE("the scenario's refusals each fail with a named diagnostic", "[config][providers][6592]") {
  CHECK(refusal_of(document(std::format(R"("fixture": {})", vendor_json(R"("none")", R"(, "colour": "blue")"))))
            .contains("unknown key \"colour\""));
  CHECK(refusal_of(document(std::format(R"("fixture": {})", vendor_json(R"("keychain:x")")))).contains("\"keychain\""));
  CHECK(refusal_of(document(std::format(R"("fixture": {})", vendor_json(R"("env:A=B")")))).contains("no '='"));
  CHECK(refusal_of(document(std::format(R"("fixture": {})", replaced(vendor_json(), "/opt/vendor/bin/fixture-vendor",
                                                                     "opt/vendor/bin/fixture-vendor/"))))
            .contains("\"command\" must be an absolute path"));
}

TEST_CASE("a file credential must be private to this user", "[config][providers][6592]") {
  const scratch_directory scratch("credential-file");
  const auto              private_file =
      scratch.write("token", "secret-token-6592", std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
  const auto shared_file = scratch.write("shared", "secret-token-6592",
                                         std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                                             std::filesystem::perms::group_read | std::filesystem::perms::others_read);
  const auto link        = scratch.path() / "link";
  std::filesystem::create_symlink(private_file, link);

  const auto with_file = [](const std::filesystem::path& file) {
    return document(std::format(R"("fixture": {})", vendor_json(std::format(R"("file:{}")", file.string()))));
  };

  auto accepted = parse_provider_configuration(with_file(private_file));
  INFO((accepted.has_value() ? std::string{} : std::string(accepted.error().message())));
  REQUIRE(accepted.has_value());
  CHECK(accepted->providers_[0].credential_.source_ == credential_source::file);
  CHECK(accepted->providers_[0].credential_.file_ == private_file);

  // Mode 0644, the scenario's case, is refused and names the mode.
  const auto shared = refusal_of(with_file(shared_file));
  CHECK(shared.contains("group or others"));
  CHECK(shared.contains("644"));
  // A symlink is refused even when it points at a private file.
  CHECK(refusal_of(with_file(link)).contains("uniquely linked regular file"));
  CHECK(refusal_of(with_file(scratch.path() / "missing")).contains("cannot be inspected"));
  CHECK(refusal_of(document(std::format(R"("fixture": {})", vendor_json(R"("file:relative/token")")))).contains("absolute"));

  // Loading inspects the file; it never reads it, so the secret appears in
  // neither the configuration nor any diagnostic.
  CHECK_FALSE(shared.contains("secret-token"));
}

TEST_CASE("a mistyped credential is not echoed back", "[config][providers][6592]") {
  // An operator who pasted the secret itself where a reference belongs must
  // not see it repeated in a log line.
  const auto unprefixed = refusal_of(document(std::format(R"("fixture": {})", vendor_json(R"("hunter2-secret")"))));
  CHECK_FALSE(unprefixed.contains("hunter2"));
  CHECK(unprefixed.contains("<unprefixed>"));
  const auto prefixed = refusal_of(document(std::format(R"("fixture": {})", vendor_json(R"("keychain:hunter2-secret")"))));
  CHECK_FALSE(prefixed.contains("hunter2"));
}

TEST_CASE("the document shape is closed", "[config][providers][6592]") {
  CHECK(refusal_of(R"({"providers": {}})").contains("\"schema_version\" is required"));
  CHECK(refusal_of(R"({"schema_version": 2})").contains("must be 1"));
  CHECK(refusal_of(R"({"schema_version": 1, "extra": true})").contains("unknown key \"extra\""));
  CHECK(refusal_of(document(std::format(R"("gemini": {})", vendor_json()))).contains("unknown vendor \"gemini\""));
  CHECK(refusal_of(document(R"("fixture": "claude")")).contains("must be an object"));
  CHECK(refusal_of(R"([1, 2])").contains("root must be an object"));
}

TEST_CASE("each required vendor field is required", "[config][providers][6592]") {
  for (const std::string field : {"command", "credential", "state_dir", "path", "version_range"}) {
    INFO(field);
    // Drop the field's line from the vendor object.
    auto       vendor = vendor_json();
    const auto start  = vendor.find(std::format("\"{}\"", field));
    REQUIRE(start != std::string::npos);
    const auto line_start = vendor.rfind('\n', start);
    const auto line_end   = vendor.find('\n', start);
    vendor.erase(line_start, line_end - line_start);
    // The last field carries no trailing comma; keep the object valid.
    if (field == "version_range") {
      vendor.replace(vendor.rfind(','), 1, "");
    }
    CHECK(refusal_of(document(std::format(R"("fixture": {})", vendor))).contains(std::format("\"{}\"", field)));
  }
}

TEST_CASE("paths, versions and deadlines are validated", "[config][providers][6592]") {
  const auto with_path = [](std::string_view path) {
    return document(std::format(R"("fixture": {})", replaced(vendor_json(), R"(["/opt/vendor/bin", "/usr/bin", "/bin"])", path)));
  };
  CHECK(refusal_of(with_path("[]")).contains("non-empty array"));
  CHECK(refusal_of(with_path(R"(["relative/bin"])")).contains("absolute directory"));
  CHECK(refusal_of(with_path(R"(["/usr/bin:/bin"])")).contains("without ':'"));

  const auto with_range = [](std::string_view range) {
    return document(
        std::format(R"("fixture": {})", replaced(vendor_json(), R"({"at_least": "1.4.0", "below": "2.0.0"})", range)));
  };
  CHECK(refusal_of(with_range(R"({"at_least": "2.0.0", "below": "2.0.0"})")).contains("must be below"));
  CHECK(refusal_of(with_range(R"({"at_least": "3.0", "below": "2.0.0"})")).contains("must be below"));
  CHECK(refusal_of(with_range(R"({"at_least": "1.x", "below": "2.0.0"})")).contains("dotted numeric"));
  CHECK(refusal_of(with_range(R"({"at_least": "1.0.0"})")).contains("\"below\" is required"));
  CHECK(refusal_of(with_range(R"({"at_least": "1.0.0", "below": "2", "latest": true})")).contains("unknown key"));

  const auto with_deadline = [](std::string_view deadline) {
    return document(
        std::format(R"("fixture": {})", vendor_json(R"("none")", std::format(R"(, "default_deadline": "{}")", deadline))));
  };
  CHECK(refusal_of(with_deadline("900")).contains("unit suffix"));
  CHECK(refusal_of(with_deadline("0s")).contains("positive duration"));
  CHECK(refusal_of(with_deadline("2d")).contains("unit suffix"));
  CHECK(refusal_of(with_deadline("86401s")).contains("at most one day"));
  auto milliseconds = parse_provider_configuration(with_deadline("1500ms"));
  REQUIRE(milliseconds.has_value());
  CHECK(milliseconds->providers_[0].default_deadline_ == std::optional{std::chrono::milliseconds{1500}});
}

TEST_CASE("versions compare numerically, component by component", "[config][providers][6592]") {
  CHECK(compare_versions("1.10.0", "1.9.9") == std::optional{1});
  CHECK(compare_versions("2", "2.0.0") == std::optional{0});
  CHECK(compare_versions("2.0.0", "2.0.1") == std::optional{-1});
  CHECK(compare_versions("1.0.0-beta", "1.0.0") == std::nullopt);
  CHECK(compare_versions("", "1.0") == std::nullopt);
  CHECK(compare_versions("1..0", "1.0") == std::nullopt);
}

TEST_CASE("loading refuses anything but a real regular file", "[config][providers][6592]") {
  const scratch_directory scratch("load");
  const auto              file   = scratch.write("providers.json", document(std::format(R"("fixture": {})", vendor_json())),
                                                 std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
  auto                    loaded = load_provider_configuration(file);
  INFO((loaded.has_value() ? std::string{} : std::string(loaded.error().message())));
  REQUIRE(loaded.has_value());
  CHECK(loaded->providers_.size() == 1U);

  const auto link = scratch.path() / "link.json";
  std::filesystem::create_symlink(file, link);
  CHECK_FALSE(load_provider_configuration(link).has_value());
  CHECK_FALSE(load_provider_configuration("relative/providers.json").has_value());
  CHECK_FALSE(load_provider_configuration(scratch.path() / "absent.json").has_value());
}
