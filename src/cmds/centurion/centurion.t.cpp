// The `centurion` command tree: the engine's command families run Lua workflows that call activities on Centurion's
// registry (ADR-0058's exit criterion), and `version` prints both versions.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.version;
import centurion.host;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;

constexpr std::string_view echo_schema = R"({"type":"object","required":["text"],"properties":{"text":{"type":"string"}}})";

// A stand-in for a Centurion activity, `test.echo@1`: returns its input's `text`.
class echo_handler final : public engine::extension::activity_handler {
public:
  auto execute(engine::async::task_scope& /*owned_work*/, engine::activity::activity_context context)
      -> engine::async::task<engine::activity::execution_result> override {
    auto const input = engine::json::document::parse(context.claim_.activity_.input_json_);
    auto       text  = std::string{};
    if (input) {
      if (auto found = input->at_key("text").and_then([](engine::json::value value) { return value.get<std::string>(); })) {
        text = std::move(*found);
      }
    }
    auto reply = engine::json::writer{}.begin_object().key("text").value(text).end_object().finish();
    co_return engine::activity::execution_result{.status_        = engine::activity::execution_status::succeeded,
                                                 .result_json_   = reply ? std::optional{std::move(*reply)} : std::nullopt,
                                                 .error_class_   = {},
                                                 .error_message_ = {},
                                                 .error_json_    = std::nullopt,
                                                 .retry_after_   = std::nullopt};
  }
};

// Centurion's registry, with `test.echo@1` added, as the binary's runtime options.
struct echo_host {
  engine::async::thread_executor               executor_{};
  std::shared_ptr<engine::extension::registry> registry_;

  echo_host() {
    auto made = centurion::host::make_extensions(executor_);
    REQUIRE(made.has_value());
    registry_ = std::move(*made);
    auto const descriptor =
        engine::extension::activity_descriptor{.namespace_               = "test",
                                               .name_                    = "echo",
                                               .contract_version_        = 1,
                                               .input_schema_digest_     = engine::crypto::sha256_hex(echo_schema),
                                               .result_schema_digest_    = engine::crypto::sha256_hex(echo_schema),
                                               .result_nullable_         = false,
                                               .effect_                  = engine::store::activity_effect::pure,
                                               .required_capabilities_   = {},
                                               .max_concurrent_attempts_ = 1};
    REQUIRE(registry_->register_extension(descriptor, [] { return std::make_unique<echo_handler>(); }, executor_).has_value());
    REQUIRE(registry_->authorize(descriptor.qualified_name(), {}).has_value());
  }
};

// A temporary directory removed when the test ends.
struct scratch {
  std::filesystem::path path_ = std::filesystem::temp_directory_path() /
                                std::format("centurion-cli-{}", std::chrono::steady_clock::now().time_since_epoch().count());
  scratch() {
    std::filesystem::create_directories(path_);
  }
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;
  ~scratch() {
    auto ignored = std::error_code{};
    std::filesystem::remove_all(path_, ignored);
  }
};

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

// Runs `centurion` over @p base with @p words after the program name.
auto run_app(centurion::engine::runtime::runtime_options const& base, std::vector<std::string> words) -> outcome {
  auto application = app::make_application(base);
  REQUIRE(application.has_value());
  words.insert(words.begin(), "centurion");
  auto pointers = std::vector<char const*>{};
  for (auto const& word : words) {
    pointers.push_back(word.c_str());
  }
  auto out  = std::ostringstream{};
  auto err  = std::ostringstream{};
  auto code = application->run(pointers, out, err);
  return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
}

} // namespace

TEST_CASE("centurion runs a bundle that calls a Centurion activity", "[centurion][commands]") {
  auto const space    = scratch{};
  auto       host     = echo_host{};
  auto const base     = centurion::host::runtime_options(space.path_ / "unused.db", host.registry_);
  auto const database = (space.path_ / "centurion.db").string();

  auto const installed = run_app(base, {"--database", database, "bundle", "install", CENTURION_TEST_BUNDLES});
  INFO(installed.out_ << installed.err_);
  REQUIRE(installed.code_ == 0);
  auto const started =
      run_app(base, {"--database", database, "run", "start", "echo", "--input", R"({"text":"hi"})", "--wait", "--timeout", "30"});
  INFO(started.out_ << started.err_);
  CHECK(started.code_ == 0);
  CHECK(started.out_.contains(R"({"echoed":"hi"})"));
}

TEST_CASE("centurion runs a script that calls a Centurion activity", "[centurion][commands]") {
  auto const space  = scratch{};
  auto       host   = echo_host{};
  auto const base   = centurion::host::runtime_options(space.path_ / "unused.db", host.registry_);
  auto const script = std::filesystem::path(CENTURION_TEST_BUNDLES) / "echo" / "main.lua";
  auto const ran =
      run_app(base, {"--database", (space.path_ / "centurion.db").string(), "script", "run", script.string(), "--engine-version",
                     "lua-5.5-v5", "--input", R"({"text":"there"})", "--wait", "--timeout", "30"});
  INFO(ran.out_ << ran.err_);
  CHECK(ran.code_ == 0);
  CHECK(ran.out_.contains(R"({"echoed":"there"})"));
}

TEST_CASE("the database defaults to centurion.db", "[centurion]") {
  CHECK(app::defaults.database_variable_ == "CENTURION_DATABASE");
  CHECK(app::defaults.database_file_ == "centurion.db");
}

TEST_CASE("version prints Centurion's version and the engine's", "[centurion][version]") {
  auto const [code, out, err] = run_app(centurion::engine::runtime::runtime_options{}, {"version"});
  CHECK(code == 0);
  CHECK(out.contains(std::format("centurion {}\n", app::version())));
  CHECK(out.contains(std::format("centurion-engine {}\n", engine::version::to_string(engine::version::current))));
}

TEST_CASE("an unknown command is a usage error", "[centurion]") {
  CHECK(run_app(centurion::engine::runtime::runtime_options{}, {"no-such-command"}).code_ == 2);
}
