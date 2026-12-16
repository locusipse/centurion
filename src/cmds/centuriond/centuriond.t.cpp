// The `centuriond` binary (ADR-0100): started by hand with only `--database` and a cooldown it serves and retires; started on
// demand by a client with Centurion's defaults, as `centurion --daemon auto` starts it, it is joined as compatible.
#include <catch2/catch_test_macros.hpp>

#include <spawn.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

import std;
import etcli;
import centurion.daemon;
import centurion.engine.client;
import centurion.engine.transport;
import centurion.engine.wire;

namespace {

// The command surface a tree declares, one line for each command path, positional and option, in the format of
// command-surface.txt.
template <auto& Tree> auto surface_of_tree() -> std::vector<std::string> {
  auto lines   = std::vector<std::string>{};
  auto path_of = [](std::size_t node) {
    auto words = std::vector<std::string_view>{};
    for (auto current = node; current != etcli::npos && current != 0; current = Tree.nodes_[current].parent_) {
      words.push_back(Tree.nodes_[current].name_.view());
    }
    std::ranges::reverse(words);
    auto path = std::string{};
    for (auto const word : words) {
      path += (path.empty() ? "" : " ");
      path += word;
    }
    return path;
  };
  for (std::size_t node = 0; node < Tree.size(); ++node) {
    auto const& command = Tree.nodes_[node];
    auto const  path    = node == 0 ? std::string{"(global)"} : path_of(node);
    if (node != 0) {
      lines.push_back("command " + path);
    }
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_[index];
      auto        line   = std::format("option {} {}", path, option.long_name_.view());
      if (!option.environment_.empty()) {
        line += std::format(" env {}", option.environment_.view());
      }
      lines.push_back(std::move(line));
    }
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      lines.push_back(std::format("positional {} <{}>", path, command.positionals_[index].name_.view()));
    }
  }
  std::ranges::sort(lines);
  return lines;
}

// The lines of a surface file: comments and blank lines dropped, a `[session]` line kept only when @p session is true, and a
// `[retired]` line never (the tree must not have it).
auto surface_of_file(std::string const& path, bool session, std::vector<std::string>* retired = nullptr)
    -> std::vector<std::string> {
  auto lines = std::vector<std::string>{};
  auto input = std::ifstream{path};
  REQUIRE(input.good());
  for (auto line = std::string{}; std::getline(input, line);) {
    if (line.empty() || line.front() == '#') {
      continue;
    }
    if (line.starts_with("[session] ")) {
      if (session) {
        lines.push_back(line.substr(10));
      }
    } else if (line.starts_with("[retired] ")) {
      if (retired != nullptr) {
        retired->push_back(line.substr(10));
      }
    } else {
      lines.push_back(line);
    }
  }
  std::ranges::sort(lines);
  return lines;
}

} // namespace

namespace {

namespace daemon = centurion::daemon;
namespace engine = centurion::engine;
namespace fs     = std::filesystem;

/// A short directory for a database, so its socket path fits.
class space {
  fs::path _root;

public:
  space() {
    auto pattern = std::string{"/tmp/cdb-XXXXXX"};
    REQUIRE(::mkdtemp(pattern.data()) != nullptr);
    _root = fs::canonical(pattern);
  }
  space(space const&)                    = delete;
  auto operator=(space const&) -> space& = delete;
  ~space() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  [[nodiscard]] auto database() const -> fs::path {
    return _root / "c.db";
  }
  [[nodiscard]] auto store_file() const -> fs::path {
    return _root / "c-store.db";
  }
};

auto served(engine::wire::welcome const& welcome, std::string_view op) -> bool {
  return std::ranges::contains(welcome.ops_, op);
}

/// The contracts digest a `centurion` client compares with its daemon's (engine ADR-0026).
auto own_contracts(fs::path const& database) -> std::string {
  auto composed = daemon::compose(database);
  REQUIRE(composed.has_value());
  auto names = std::vector<std::string>{};
  for (auto const& contract : composed->extensions_->authorized_contracts()) {
    names.push_back(contract.qualified_name_);
  }
  return engine::transport::contracts_digest(names);
}

/// Waits until no daemon serves @p database.
auto wait_retired(fs::path const& database) -> bool {
  for (auto tries = 0; tries < 500; ++tries) {
    if (!engine::transport::served_by(database)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  return false;
}

} // namespace

TEST_CASE("centuriond with only a database and a cooldown serves, then retires when idle", "[centuriond]") {
  space const here;
  auto        words = std::vector<std::string>{CENTURIOND_BIN, "--database", here.database().string(), "--idle-exit", "500ms"};
  auto        argv  = std::vector<char*>{};
  for (auto& word : words) {
    argv.push_back(word.data());
  }
  argv.push_back(nullptr);
  auto child = ::pid_t{};
  REQUIRE(::posix_spawn(&child, CENTURIOND_BIN, nullptr, nullptr, argv.data(), environ) == 0);

  auto joined = std::expected<engine::client::connection, engine::client::error>{
      std::unexpected(engine::client::error{engine::client::error_code::connect, "not yet"})};
  for (auto tries = 0; tries < 500 && !joined; ++tries) {
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
    joined = engine::client::connection::open(engine::client::daemon_socket(here.database()), {.scope_ = "local"});
  }
  REQUIRE(joined.has_value());
  CHECK(joined->welcome().server_ == daemon::server_name());
  CHECK(joined->welcome().contracts_ == own_contracts(here.database()));
  CHECK_FALSE(served(joined->welcome(), "interaction.answer"));
  CHECK_FALSE(served(joined->welcome(), "run.signal"));
  CHECK(fs::exists(here.store_file()));
  auto status = joined->call("daemon.status");
  REQUIRE(status.has_value());
  CHECK(status->contains(R"("mode":"on_demand")"));
  joined = std::unexpected(engine::client::error{engine::client::error_code::closed, "done"});

  auto exit_status = 0;
  REQUIRE(::waitpid(child, &exit_status, 0) == child);
  CHECK(WIFEXITED(exit_status));
  CHECK(WEXITSTATUS(exit_status) == 0);
  CHECK_FALSE(engine::transport::served_by(here.database()).has_value());
  CHECK_FALSE(fs::exists(engine::client::daemon_socket(here.database())));
}

TEST_CASE("a client with Centurion's defaults starts centuriond on demand and joins it", "[centuriond]") {
  space const here;
  auto const  defaults = daemon::global_defaults();
  auto        joined   = engine::client::start_or_join({.database_  = here.database(),
                                                        .command_   = {CENTURIOND_BIN},
                                                        .idle_exit_ = std::chrono::milliseconds{300},
                                                        .server_    = defaults.server_,
                                                        .contracts_ = own_contracts(here.database()),
                                                        .connect_   = {.scope_ = "local"}});
  INFO((joined ? std::string{} : std::string{joined.error().message()}));
  REQUIRE(joined.has_value());
  CHECK(served(joined->welcome(), "run.start_bundle"));
  CHECK_FALSE(served(joined->welcome(), "interaction.answer"));
  CHECK_FALSE(served(joined->welcome(), "run.signal"));
  joined = std::unexpected(engine::client::error{engine::client::error_code::closed, "done"});
  CHECK(wait_retired(here.database()));
}

TEST_CASE("centuriond's tree declares the command surface it had before the move to etcli-cpp, and no other (P-195)",
          "[centuriond][surface]") {
  constexpr auto& tree   = daemon::command_tree;
  auto const      before = surface_of_file(CENTURIOND_SURFACE, false);
  auto const      after  = surface_of_tree<tree>();
  REQUIRE_FALSE(before.empty());
  auto missing = std::vector<std::string>{};
  auto added   = std::vector<std::string>{};
  std::ranges::set_difference(before, after, std::back_inserter(missing));
  std::ranges::set_difference(after, before, std::back_inserter(added));
  for (auto const& line : missing) {
    UNSCOPED_INFO("missing: " << line);
  }
  for (auto const& line : added) {
    UNSCOPED_INFO("added: " << line);
  }
  CHECK(missing.empty());
  CHECK(added.empty());
  CHECK(before == after);
  // The capacity profile is sized to the tree: the root, `serve`, `serve status` and `serve stop`.
  CHECK(tree.size() == daemon::command_capacities.max_nodes_);
}
