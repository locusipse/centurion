// `centurion run metrics`: it sums the `model_calls` rows of a root run from Centurion's store by vendor
// and model, in text and as the `centurion.run_metrics.v1` JSON; it reads a missing or older store as having no call, and
// never creates or migrates one.
#include <catch2/catch_test_macros.hpp>

#include <sqlite3.h>
#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.commands;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store.sqlite;
import centurion.host;
import centurion.store;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace json   = centurion::engine::json;
namespace sqlite = centurion::engine::store::sqlite;
namespace store  = centurion::store;

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

/// Sets or clears an environment variable for one test and restores what was there.
class environment {
  std::string                _name;
  std::optional<std::string> _previous;

public:
  environment(std::string name, std::optional<std::string> value) : _name(std::move(name)) {
    if (auto const* current = std::getenv(_name.c_str())) {
      _previous = current;
    }
    set(value);
  }
  environment(environment const&)                    = delete;
  auto operator=(environment const&) -> environment& = delete;
  ~environment() {
    set(_previous);
  }

private:
  void set(std::optional<std::string> const& value) const {
    if (value) {
      ::setenv(_name.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(_name.c_str());
    }
  }
};

/// A directory with the command tree over an engine database in it that is never created: `run metrics` must not need it.
class bench {
  fs::path                                     _root;
  environment                                  _no_store{"CENTURION_STORE", std::nullopt};
  engine::async::thread_executor               _executor;
  std::shared_ptr<engine::extension::registry> _registry;
  engine::runtime::runtime_options             _options;

public:
  bench() {
    auto pattern = (fs::temp_directory_path() / "cd-run-metrics-XXXXXX").string();
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root     = fs::canonical(pattern);
    auto made = centurion::host::make_extensions(_executor);
    REQUIRE(made.has_value());
    _registry = std::move(*made);
    _options  = centurion::host::runtime_options(_root / "centurion.db", _registry);
  }
  bench(bench const&)                    = delete;
  auto operator=(bench const&) -> bench& = delete;
  ~bench() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }

  [[nodiscard]] auto engine_database() const -> fs::path {
    return _root / "centurion.db";
  }
  [[nodiscard]] auto store_path() const -> fs::path {
    return _root / "centurion-store.db";
  }

  [[nodiscard]] auto cli(std::vector<std::string> words) const -> outcome {
    words.insert(words.begin(), {"centurion", "--database", engine_database().string()});
    auto pointers = std::vector<char const*>{};
    for (auto const& word : words) {
      pointers.push_back(word.c_str());
    }
    auto application = app::make_application(_options, centurion::engine::commands::daemon_mode::join);
    REQUIRE(application.has_value());
    auto out  = std::ostringstream{};
    auto err  = std::ostringstream{};
    auto code = application->run(pointers, out, err);
    return {.code_ = code, .out_ = out.str(), .err_ = err.str()};
  }
};

auto call(std::string run, std::string activity, std::string vendor, std::string model, std::string outcome,
          std::uint64_t latency, std::optional<double> cost, std::optional<std::uint64_t> input) -> store::model_call_row {
  auto out           = store::model_call_row{};
  out.run_id_        = std::move(run);
  out.caller_run_id_ = "caller-1";
  out.activity_id_   = std::move(activity);
  out.attempt_id_    = "1";
  out.kind_          = "model";
  out.vendor_        = std::move(vendor);
  out.model_         = std::move(model);
  out.outcome_       = std::move(outcome);
  out.latency_ms_    = latency;
  out.cost_usd_      = cost;
  out.input_tokens_  = input;
  out.output_tokens_ = input ? std::optional<std::uint64_t>{*input / 2} : std::nullopt;
  out.billing_       = cost ? "api_list_price" : "tokens_only";
  out.ended_at_ms_   = 1000 + static_cast<std::int64_t>(latency);
  return out;
}

auto parse(std::string_view text) -> json::document {
  auto document = json::document::parse(text);
  INFO(text);
  REQUIRE(document.has_value());
  return std::move(*document);
}

auto at(json::document const& document, std::string_view pointer) -> std::string {
  auto const value = document.root().at_pointer(pointer);
  INFO(pointer);
  REQUIRE(value.has_value());
  if (auto text = value->get<std::string_view>()) {
    return std::string{*text};
  }
  auto minified = json::minify(*value);
  REQUIRE(minified.has_value());
  return *minified;
}

} // namespace

TEST_CASE("run metrics reports no call when no store exists, and creates nothing", "[run_metrics]") {
  auto const space = bench{};
  auto const shown = space.cli({"--json", "run", "metrics", "root-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  auto const doc = parse(shown.out_);
  CHECK(at(doc, "/format") == "centurion.run_metrics.v1");
  CHECK(at(doc, "/root_run_id") == "root-1");
  CHECK(at(doc, "/models") == "[]");
  CHECK(at(doc, "/resume_notes") == "[]");
  CHECK(at(doc, "/total/calls") == "0");
  CHECK(at(doc, "/total/latency_ms") == R"({"p50":null,"p95":null})");
  CHECK_FALSE(fs::exists(space.store_path()));
  CHECK_FALSE(fs::exists(space.engine_database()));

  auto const text = space.cli({"run", "metrics", "root-1"});
  REQUIRE(text.code_ == 0);
  CHECK(text.out_.starts_with("No model call of run root-1 is recorded."));
}

TEST_CASE("run metrics sums a root run's calls by vendor and model, with replays apart", "[run_metrics]") {
  auto const space  = bench{};
  auto       opened = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
  REQUIRE(opened.has_value());
  REQUIRE(store::put_model_call(*opened, call("root-1", "a1", "claude", "sonnet", "completed", 100, 0.5, 10)));
  REQUIRE(store::put_model_call(*opened, call("root-1", "a2", "claude", "sonnet", "completed", 300, 0.25, 20)));
  REQUIRE(store::put_model_call(*opened, call("root-1", "a3", "claude", "sonnet", "vendor_failed", 200, 0.25, std::nullopt)));
  REQUIRE(store::put_model_call(*opened, call("root-1", "a4", "codex", "gpt", "completed", 50, std::nullopt, 7)));
  auto replayed            = call("root-1", "a5", "claude", "sonnet", "completed", 1, 9.0, 99);
  replayed.implementation_ = "replay";
  REQUIRE(store::put_model_call(*opened, replayed));
  REQUIRE(store::put_model_call(*opened, call("root-2", "b1", "claude", "sonnet", "completed", 5, 7.0, 1)));

  auto const shown = space.cli({"--json", "run", "metrics", "root-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  auto const doc = parse(shown.out_);
  CHECK(doc.root().at_key("models")->get_array()->size() == 2);
  CHECK(
      at(doc, "/models/0") ==
      R"({"vendor":"claude","model":"sonnet","calls":3,"replayed_calls":1,"reused_calls":0,"outcomes":{"completed":2,"vendor_failed":1},)"
      R"("tokens":{"input":30,"output":15,"cache_read":null,"cache_write":null},"cost_usd":1,"unpriced_calls":0,)"
      R"("cost_estimated_usd":0,"subscription_calls":0,)"
      R"("latency_ms":{"p50":200,"p95":300}})");
  CHECK(at(doc, "/models/1/vendor") == "codex");
  CHECK(at(doc, "/models/1/unpriced_calls") == "1");
  CHECK(at(doc, "/total/calls") == "4");
  CHECK(at(doc, "/total/replayed_calls") == "1");
  CHECK(at(doc, "/total/cost_usd") == "1");

  auto const text = space.cli({"run", "metrics", "root-1"});
  REQUIRE(text.code_ == 0);
  CHECK(text.out_.contains("Model calls of run root-1\n"));
  CHECK(text.out_.contains("claude sonnet: 3 calls, 1 replayed\n"));
  CHECK(text.out_.contains("outcomes: completed 2, vendor_failed 1\n"));
  CHECK(text.out_.contains("cost: 1.000000 USD (0 unpriced calls)\n"));
  CHECK(text.out_.contains("latency: p50 200 ms, p95 300 ms\n"));
  CHECK(text.out_.contains("codex gpt: 1 call\n"));
}

TEST_CASE("run metrics tells an estimated cost and a subscription's calls from the vendor's own", "[run_metrics]") {
  auto const space  = bench{};
  auto       opened = store::open_writer(space.store_path(), store::identity_of(space.engine_database()));
  REQUIRE(opened.has_value());
  auto estimated     = call("root-1", "a1", "codex", "gpt-6-luna", "completed", 100, 0.25, 10);
  estimated.billing_ = "codex_list_price_estimate";
  REQUIRE(store::put_model_call(*opened, estimated));
  auto plan     = call("root-1", "a2", "codex", "gpt-6-luna", "completed", 100, 0.0, 10);
  plan.billing_ = "subscription";
  REQUIRE(store::put_model_call(*opened, plan));
  auto unpriced     = call("root-1", "a3", "codex", "gpt-6-luna", "completed", 100, std::nullopt, 10);
  unpriced.billing_ = "codex_unpriced";
  REQUIRE(store::put_model_call(*opened, unpriced));

  auto const shown = space.cli({"--json", "run", "metrics", "root-1"});
  REQUIRE(shown.code_ == 0);
  auto const doc = parse(shown.out_);
  CHECK(at(doc, "/models/0/cost_usd") == "0.25");
  CHECK(at(doc, "/models/0/cost_estimated_usd") == "0.25");
  CHECK(at(doc, "/models/0/subscription_calls") == "1");
  CHECK(at(doc, "/models/0/unpriced_calls") == "1");

  auto const text = space.cli({"run", "metrics", "root-1"});
  REQUIRE(text.code_ == 0);
  CHECK(text.out_.contains("of which 0.250000 estimated"));
  CHECK(text.out_.contains("1 on a subscription at no cost per token"));
}

TEST_CASE("run metrics reads a store from before the table as having no call, and leaves it as it is", "[run_metrics]") {
  auto const space = bench{};
  {
    auto scripts = std::vector<sqlite::migration_file>{};
    for (auto const& file : store::migration_files()) {
      if (!file.name_.starts_with("0014") && !file.name_.starts_with("0015") && !file.name_.starts_with("0016") &&
          !file.name_.starts_with("0017") && !file.name_.starts_with("0018") && !file.name_.starts_with("0019") &&
          !file.name_.starts_with("0020") && !file.name_.starts_with("0021")) {
        scripts.push_back(file);
      }
    }
    auto set = sqlite::migrator::from_files(scripts, "test", std::string{store::migrations_table});
    REQUIRE(set.has_value());
    auto db = store::database::open(sqlite::options{.path_ = space.store_path()});
    REQUIRE(db.has_value());
    REQUIRE(set->run(*db).has_value());
  }
  auto const shown = space.cli({"--json", "run", "metrics", "root-1"});
  INFO(shown.err_);
  REQUIRE(shown.code_ == 0);
  CHECK(at(parse(shown.out_), "/total/calls") == "0");
  auto const reopened = store::open_reader(space.store_path(), store::identity_of(space.engine_database()));
  REQUIRE(reopened.has_value());
  REQUIRE(reopened->has_value());
  CHECK(sqlite3_exec((*reopened)->connection_.native_handle(), "select 1 from model_calls", nullptr, nullptr, nullptr) !=
        SQLITE_OK);
}
