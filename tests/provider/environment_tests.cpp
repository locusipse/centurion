// The provider child's closed environment and credential reading (plan 1045
// tasks 6593 and 6599).

#include <catch2/catch_test_macros.hpp>
#include <cstdlib>

import centurion.config;
import centurion.exec;
import centurion.provider;
import etc.json;
import std;

namespace {

using centurion::provider::provider_environment;
using centurion::provider::read_credential;
using centurion::provider::secret;

constexpr std::string_view canary = "canary-credential-6599-e2c1";

/// A temp directory that removes itself.
class scratch_directory {
  std::filesystem::path _root;

public:
  explicit scratch_directory(std::string_view tag)
      : _root(std::filesystem::temp_directory_path() /
              std::format("centurion-provider-env-{}-{}", tag, std::chrono::steady_clock::now().time_since_epoch().count())) {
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
};

/// Sets one variable in this process for the case, restoring it afterwards.
class scoped_variable {
  std::string                _name;
  std::optional<std::string> _previous;

public:
  scoped_variable(std::string name, std::string_view value) : _name(std::move(name)) {
    if (const char* const current = std::getenv(_name.c_str()); current != nullptr) {
      _previous = current;
    }
    REQUIRE(::setenv(_name.c_str(), std::string(value).c_str(), 1) == 0);
  }
  scoped_variable(const scoped_variable&)                    = delete;
  auto operator=(const scoped_variable&) -> scoped_variable& = delete;
  ~scoped_variable() {
    if (_previous) {
      ::setenv(_name.c_str(), _previous->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
};

auto fixture_settings(centurion::config::provider_credential credential = {}) -> centurion::config::provider_settings {
  return centurion::config::provider_settings{
      .vendor_           = "fixture",
      .command_          = CENTURION_FIXTURE_VENDOR,
      .credential_       = std::move(credential),
      .state_dir_        = "/opt/vendor/state",
      .path_             = {"/usr/bin", "/bin"},
      .version_range_    = {.at_least_ = "1.4.0", .below_ = "2.0.0"},
      .default_model_    = std::nullopt,
      .default_deadline_ = std::nullopt,
      .usage_trusted_    = std::nullopt,
  };
}

auto from_environment(std::string variable) -> centurion::config::provider_credential {
  return {.source_ = centurion::config::credential_source::environment, .variable_ = std::move(variable), .file_ = {}};
}

auto names_of(const std::vector<centurion::exec::environment_entry>& environment) -> std::vector<std::string> {
  std::vector<std::string> names;
  for (const auto& entry : environment) {
    names.push_back(entry.name_);
  }
  return names;
}

auto value_of(const std::vector<centurion::exec::environment_entry>& environment, std::string_view name)
    -> std::optional<std::string> {
  const auto found = std::ranges::find(environment, name, &centurion::exec::environment_entry::name_);
  return found == environment.end() ? std::nullopt : std::optional{found->value_};
}

} // namespace

// A secret has no formatter, so `std::format("{}", token)` cannot compile.
static_assert(!std::formattable<secret, char>);

TEST_CASE("the environment carries exactly the allowlisted variables", "[provider][environment][6593]") {
  const scoped_variable credential("CENTURION_6593_SOURCE", canary);
  const scoped_variable stray("CENTURION_6593_STRAY", "must-not-reach-the-child");
  const scoped_variable locale("LANG", "en_US.UTF-8");
  const auto            environment = provider_environment(fixture_settings(from_environment("CENTURION_6593_SOURCE")),
                                                           *read_credential(from_environment("CENTURION_6593_SOURCE")));

  // Sorted by name. HOME and TMPDIR are absent on purpose: the request's
  // scratch_ supplies them, so two sources can never disagree.
  auto expected = std::vector<std::string>{"FIXTURE_VENDOR_HOME", "FIXTURE_VENDOR_TOKEN", "LANG", "PATH"};
  for (const std::string_view optional : {"LC_ALL", "LC_CTYPE"}) {
    if (std::getenv(std::string(optional).c_str()) != nullptr) {
      expected.emplace_back(optional);
    }
  }
  std::ranges::sort(expected);
  CHECK(names_of(environment) == expected);

  CHECK(value_of(environment, "PATH") == std::optional<std::string>{"/usr/bin:/bin"});
  CHECK(value_of(environment, "FIXTURE_VENDOR_HOME") == std::optional<std::string>{"/opt/vendor/state"});
  CHECK(value_of(environment, "LANG") == std::optional<std::string>{"en_US.UTF-8"});
  // Under the VENDOR's variable only, never under the name the host read it from.
  CHECK(value_of(environment, "FIXTURE_VENDOR_TOKEN") == std::optional<std::string>{std::string(canary)});
  CHECK_FALSE(value_of(environment, "CENTURION_6593_SOURCE").has_value());
  CHECK_FALSE(value_of(environment, "CENTURION_6593_STRAY").has_value());
}

TEST_CASE("each vendor gets its own state and credential variable", "[provider][environment][6593]") {
  CHECK(centurion::provider::state_variable("claude") == "CLAUDE_CONFIG_DIR");
  CHECK(centurion::provider::state_variable("codex") == "CODEX_HOME");
  CHECK(centurion::provider::credential_variable("claude") == "ANTHROPIC_API_KEY");
  CHECK(centurion::provider::credential_variable("codex") == "CODEX_API_KEY");

  auto settings          = fixture_settings();
  settings.vendor_       = "claude";
  const auto environment = provider_environment(settings, std::nullopt);
  CHECK(value_of(environment, "CLAUDE_CONFIG_DIR") == std::optional<std::string>{"/opt/vendor/state"});
  // credential = none: the vendor authenticates from its state directory, and
  // no credential variable is set at all, not even an empty one.
  CHECK_FALSE(value_of(environment, "ANTHROPIC_API_KEY").has_value());
}

TEST_CASE("the child sees the vendor state directory and nothing else", "[provider][environment][6593]") {
  // The scenario, through the real supervisor and the fixture's echo-env: the
  // child's own view of its environment, not the list handed to run().
  const scratch_directory scratch("child");
  const scoped_variable   credential("CENTURION_6593_SOURCE", canary);
  const scoped_variable   stray("CENTURION_6593_STRAY", "must-not-reach-the-child");
  const auto              settings = fixture_settings(from_environment("CENTURION_6593_SOURCE"));
  const auto              attempt  = scratch.path() / "attempt";
  std::filesystem::create_directories(attempt);

  const centurion::exec::command_request request{.executable_        = settings.command_,
                                                 .arguments_         = {"--shape", "claude", "--behaviour", "echo-env"},
                                                 .working_directory_ = scratch.path(),
                                                 .environment_ =
                                                     provider_environment(settings, *read_credential(settings.credential_)),
                                                 .deadline_          = std::chrono::seconds{20},
                                                 .termination_grace_ = std::chrono::milliseconds{250},
                                                 .output_limit_      = 1U << 20U,
                                                 .limits_            = {},
                                                 .transcript_        = std::nullopt,
                                                 .scratch_           = centurion::provider::attempt_scratch_for(attempt)};
  auto                                   outcome = centurion::exec::run(request);
  INFO((outcome.has_value() ? std::string{} : outcome.error().message_));
  REQUIRE(outcome.has_value());
  INFO(outcome->standard_output_);

  // The last line is the Claude-shaped result whose text is the environment.
  std::string_view stream = outcome->standard_output_;
  stream.remove_suffix(1);
  const auto result = etc::json::document::parse(stream.substr(stream.rfind('\n') + 1));
  REQUIRE(result.has_value());
  const auto object = result->root().get_object();
  REQUIRE(object.has_value());
  std::optional<std::string> reported;
  for (const auto& member : *object) {
    if (member.key_ == "result") {
      reported = *member.value_.get<std::string>();
    }
  }
  REQUIRE(reported.has_value());
  const auto environment = etc::json::document::parse(*reported);
  REQUIRE(environment.has_value());
  std::map<std::string, std::string> seen;
  for (const auto& member : *environment->root().get_object()) {
    seen.emplace(std::string(member.key_), *member.value_.get<std::string>());
  }

  CHECK(seen.at("FIXTURE_VENDOR_HOME") == "/opt/vendor/state");
  CHECK(seen.at("FIXTURE_VENDOR_TOKEN") == canary);
  CHECK(seen.at("PATH") == "/usr/bin:/bin");
  CHECK(seen.at("HOME") == (attempt / "home").string());
  CHECK(seen.at("TMPDIR") == (attempt / "tmp").string());
  for (const auto& [name, value] : seen) {
    INFO(name);
    const bool allowed = name == "FIXTURE_VENDOR_HOME" || name == "FIXTURE_VENDOR_TOKEN" || name == "PATH" || name == "HOME" ||
                         name == "TMPDIR" || name == "LANG" || name == "LC_ALL" || name == "LC_CTYPE";
    CHECK(allowed);
  }

  // The supervisor's telemetry is the surface that leaves the trust boundary;
  // the credential must not be in it (task 6599's canary, at this layer).
  const auto telemetry = centurion::exec::telemetry_json(centurion::exec::telemetry_for(request, *outcome));
  CHECK_FALSE(telemetry.contains(canary));
}

TEST_CASE("a credential is read at launch and never echoed", "[provider][credential][6599]") {
  SECTION("none needs nothing") {
    auto read = read_credential({});
    REQUIRE(read.has_value());
    CHECK_FALSE(read->has_value());
  }
  SECTION("an unset or empty variable is refused, naming the variable") {
    ::unsetenv("CENTURION_6599_ABSENT");
    auto absent = read_credential(from_environment("CENTURION_6599_ABSENT"));
    REQUIRE_FALSE(absent.has_value());
    CHECK(absent.error().contains("CENTURION_6599_ABSENT"));
    const scoped_variable empty("CENTURION_6599_EMPTY", "");
    CHECK_FALSE(read_credential(from_environment("CENTURION_6599_EMPTY")).has_value());
  }
}

TEST_CASE("a file credential is re-checked when it is read", "[provider][credential][6599]") {
  const scratch_directory scratch("file");
  const auto              file = scratch.path() / "token";
  std::ofstream(file, std::ios::binary) << canary << '\n';
  std::filesystem::permissions(file, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::replace);
  const centurion::config::provider_credential credential{
      .source_ = centurion::config::credential_source::file, .variable_ = {}, .file_ = file};

  auto read = read_credential(credential);
  INFO((read.has_value() ? std::string{} : read.error()));
  REQUIRE(read.has_value());
  REQUIRE(read->has_value());
  // The trailing newline an editor writes is not part of the token.
  CHECK((*read)->reveal() == canary);

  // Loosened after the configuration loaded: refused now, when it matters.
  std::filesystem::permissions(file, std::filesystem::perms::group_read, std::filesystem::perm_options::add);
  auto loosened = read_credential(credential);
  REQUIRE_FALSE(loosened.has_value());
  CHECK(loosened.error().contains("private"));
  CHECK_FALSE(loosened.error().contains(canary));

  std::filesystem::permissions(file, std::filesystem::perms::group_read, std::filesystem::perm_options::remove);
  std::ofstream(file, std::ios::binary | std::ios::trunc) << "\n";
  auto empty = read_credential(credential);
  REQUIRE_FALSE(empty.has_value());
  CHECK(empty.error().contains("empty"));
}

TEST_CASE("redact removes every form of a credential a vendor is known to echo", "[provider][credential][6599]") {
  const centurion::provider::secret key("sk-inval-0123456789-6599");
  using centurion::provider::redact;
  CHECK(redact("key sk-inval-0123456789-6599 rejected", key) == "key [redacted] rejected");
  // codex 0.157.0's masked form, and the same shape with any run of stars.
  CHECK(redact("Incorrect API key provided: sk-inval***6599.", key) == "Incorrect API key provided: [redacted].");
  CHECK(redact("sk-inval*6599 and sk-inval**********6599", key) == "[redacted] and [redacted]");
  // A masked form in another shape still starts with the prefix.
  CHECK(redact("key sk-inval...6599", key) == "key [redacted]...6599");
  CHECK(redact("twice: sk-inval-0123456789-6599sk-inval-0123456789-6599", key) == "twice: [redacted][redacted]");
  CHECK(redact("nothing to see", key) == "nothing to see");
  CHECK(redact("", key).empty());

  // A short value: the prefix would be most of it, so only the whole value
  // is matched, and text sharing its first characters is left alone.
  const centurion::provider::secret short_key("abcdefgh12");
  CHECK(redact("abcdefgh12 and abcdefghXY", short_key) == "[redacted] and abcdefghXY");
}

TEST_CASE("a credential split across stream chunks is redacted as if the stream arrived whole",
          "[provider][credential][redaction][6591]") {
  // Decision 1152: the supervisor scrubs stdout chunk by chunk, and a read
  // boundary can fall anywhere, including inside the credential or its
  // masked form. Every two-way and three-way split must yield what redacting
  // the whole stream yields.
  const secret               key("sk-inval-0123456789-6599");
  constexpr std::string_view stream =
      R"({"type":"error","message":"key sk-inval-0123456789-6599 rejected"}
{"message":"Incorrect API key provided: sk-inval***6599."}
{"tail":"sk-inval")";
  const auto whole = centurion::provider::redact(stream, key);
  REQUIRE_FALSE(whole.contains("sk-inval"));
  for (std::size_t first = 0; first <= stream.size(); ++first) {
    centurion::provider::output_redactor split(key);
    auto                                 out = split.feed(stream.substr(0, first), false);
    out += split.feed(stream.substr(first), false);
    out += split.feed({}, true);
    INFO(first);
    REQUIRE(out == whole);
  }
  for (std::size_t first = 0; first <= stream.size(); first += 7) {
    for (std::size_t second = first; second <= stream.size(); second += 3) {
      centurion::provider::output_redactor split(key);
      auto                                 out = split.feed(stream.substr(0, first), false);
      out += split.feed(stream.substr(first, second - first), false);
      out += split.feed(stream.substr(second), false);
      out += split.feed({}, true);
      INFO(first << "/" << second);
      REQUIRE(out == whole);
    }
  }
  // Byte by byte, the worst case.
  centurion::provider::output_redactor bytes(key);
  std::string                          out;
  for (const char character : stream)
    out += bytes.feed(std::string_view(&character, 1), false);
  out += bytes.feed({}, true);
  CHECK(out == whole);
}
