// `centurion actor list|add|grant|revoke` in this process, with `--local`: the same handler
// `centuriond` serves, over a store the command opens as the other writers do. The migration's first actor, `owner`
// for principal `local`, manages; a person without `manage` changes nothing; a principal with no actor is refused.
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

import std;
import centurion.cmd.centurion.application;
import centurion.engine.commands;
import centurion.engine.async;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.host;
import centurion.store;

namespace {

namespace app    = centurion::cmd::centurion;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;
namespace store  = centurion::store;

struct outcome {
  int         code_{};
  std::string out_;
  std::string err_;
};

/// A directory with the command tree over an engine database in it, and no `CENTURION_STORE`.
class bench {
  fs::path                                     _root;
  std::optional<std::string>                   _previous_store;
  engine::async::thread_executor               _executor;
  std::shared_ptr<engine::extension::registry> _registry;
  engine::runtime::runtime_options             _options;

public:
  bench() {
    if (auto const* current = std::getenv("CENTURION_STORE")) {
      _previous_store = current;
    }
    ::unsetenv("CENTURION_STORE");
    auto pattern = (fs::temp_directory_path() / "cd-actor-XXXXXX").string();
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
    if (_previous_store) {
      ::setenv("CENTURION_STORE", _previous_store->c_str(), 1);
    }
  }

  [[nodiscard]] auto store_path() const -> fs::path {
    return _root / "centurion-store.db";
  }

  /// Runs `centurion --database <db> [--principal P] WORDS...`.
  [[nodiscard]] auto cli(std::vector<std::string> words, std::optional<std::string> principal = {}) const -> outcome {
    auto line = std::vector<std::string>{"centurion", "--database", (_root / "centurion.db").string()};
    if (principal) {
      line.insert(line.end(), {"--principal", *principal});
    }
    line.insert(line.end(), words.begin(), words.end());
    auto pointers = std::vector<char const*>{};
    for (auto const& word : line) {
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

} // namespace

TEST_CASE("actor list --local on a store only --local has opened shows owner and the conductor", "[actors][cli]") {
  bench const here;
  auto const  listed = here.cli({"actor", "list", "--local"});
  INFO(listed.out_ << listed.err_);
  REQUIRE(listed.code_ == 0);
  CHECK(listed.out_.contains("owner  person  principal local  grants comment,ready,begin,gate.answer,steer,manage,publish"));
  CHECK(listed.out_.contains("centurion-delivery-conductor  workflow  bundle centurion-delivery-conductor  grants -"));

  auto const json = here.cli({"--json", "actor", "list", "--local"});
  REQUIRE(json.code_ == 0);
  CHECK(json.out_.starts_with(R"({"actors":[)"));
}

TEST_CASE("owner adds a person and grants it actions; that person cannot grant itself more", "[actors][cli]") {
  bench const here;
  auto const  added = here.cli({"actor", "add", "person", "alice", "--for-principal", "alice", "--local"});
  INFO(added.out_ << added.err_);
  REQUIRE(added.code_ == 0);
  CHECK(added.out_.contains("added alice  person  principal alice  grants -"));

  auto const again = here.cli({"actor", "add", "person", "alice", "--for-principal", "alice", "--local"});
  REQUIRE(again.code_ == 0);
  CHECK(again.out_.contains("already there: alice"));

  auto const granted = here.cli({"actor", "grant", "alice", "comment, ready", "--local"});
  INFO(granted.out_ << granted.err_);
  REQUIRE(granted.code_ == 0);
  CHECK(granted.out_.contains("granted comment,ready: alice  person  principal alice  grants comment,ready"));

  auto const chat = here.cli({"actor", "add", "person", "chat", "--for-principal", "chat", "--acts-for", "local", "--local"});
  INFO(chat.out_ << chat.err_);
  REQUIRE(chat.code_ == 0);
  CHECK(chat.out_.contains("added chat  person  principal chat  acts for local  grants -"));

  auto const self = here.cli({"actor", "grant", "alice", "begin", "--local"}, "alice");
  INFO(self.out_ << self.err_);
  CHECK(self.code_ == 2);
  CHECK(self.err_.contains("not_granted"));

  auto const stranger = here.cli({"actor", "list", "--local"}, "stranger");
  CHECK(stranger.code_ == 1);
  CHECK(stranger.err_.contains("not_found"));

  auto const revoked = here.cli({"actor", "revoke", "alice", "ready", "--local"});
  REQUIRE(revoked.code_ == 0);
  CHECK(revoked.out_.contains("revoked ready: alice  person  principal alice  grants comment"));

  auto opened = store::open_reader(here.store_path(), store::identity_of(here.store_path().parent_path() / "centurion.db"));
  REQUIRE(opened.has_value());
  REQUIRE(opened->has_value());
  auto alice = store::actor_for_principal((*opened)->connection_, "alice");
  REQUIRE(alice.has_value());
  REQUIRE(alice->has_value());
  CHECK((*alice)->grants_ == std::vector<std::string>{"comment"});
}

TEST_CASE("actor commands refuse bad usage before they open the store", "[actors][cli]") {
  bench const here;
  CHECK(here.cli({"actor", "add", "robot", "r2", "--for-principal", "r2", "--local"}).code_ == 2);
  CHECK(here.cli({"actor", "add", "person", "bob", "--local"}).code_ == 2);
  CHECK(here.cli({"actor", "add", "workflow", "w", "--for-principal", "w", "--local"}).code_ == 2);
  CHECK(here.cli({"actor", "grant", "owner", ",", "--local"}).code_ == 2);
  CHECK_FALSE(fs::exists(here.store_path()));
  auto const unknown = here.cli({"actor", "grant", "owner", "fly", "--local"});
  CHECK(unknown.code_ == 2);
  CHECK(unknown.err_.contains("unknown action"));
}
