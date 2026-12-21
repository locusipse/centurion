#include <catch2/catch_test_macros.hpp>

#ifdef CENTURION_IMPULSOR_SESSION
import std;
import centurion.capabilities.session_codex_observer;
import centurion.capabilities.session_docker;
import impulsor.session;
import impulsor.session.local;

TEST_CASE("the pinned Codex startup exposes a verifiable composer or blocks for sign-in", "[.codex-startup]") {
  using namespace std::chrono_literals;
  namespace codex  = centurion::capabilities::session_codex_observer;
  namespace docker = centurion::capabilities::session_docker;
  namespace term   = impulsor::session;

  auto const guest  = std::getenv("CENTURION_CODEX_PROBE_GUEST");
  auto const socket = std::getenv("CENTURION_CODEX_PROBE_SOCKET");
  auto const name   = std::getenv("CENTURION_CODEX_PROBE_NAME");
  REQUIRE(guest);
  REQUIRE(socket);
  REQUIRE(name);
  REQUIRE((std::string_view{name} == "centurion-colours-codex" || std::string_view{name} == "centurion-colours-codex-exec"));
  auto const preflight = std::chrono::steady_clock::now() + 8s;
  REQUIRE(docker::verify_guest(socket, guest, name, preflight));

  auto       args    = std::vector<std::string>{"exec",
                                                guest,
                                                "/usr/bin/env",
                                                "-i",
                                                "HOME=/home/node",
                                                "PATH=/usr/local/bin:/usr/bin:/bin",
                                                "CODEX_HOME=/home/node/codex",
                                                "/usr/local/bin/codex",
                                                "--version"};
  auto const version = docker::command(socket, args, preflight, 128);
  REQUIRE(version);
  REQUIRE(*version == "codex-cli 0.174.0\n");
  args.pop_back();
  args.insert(args.end(), {"login", "status"});
  auto const authenticated = docker::command(socket, args, preflight, 1024).has_value();

  auto terminal = term::local::local_host{};
  auto group    = terminal.open_empty_group("Codex startup");
  REQUIRE(group);
  auto child = terminal.spawn({
      .group_id_            = group->group_id_,
      .label_               = "Codex startup",
      .cwd_                 = "/tmp",
      .command_             = {},
      .env_                 = {},
      .size_                = term::size{.cols_ = 100, .rows_ = 30},
      .argv_                = {"/opt/homebrew/bin/docker",
                               "--config",
                               "/var/empty",
                               "--host",
                               std::string("unix://") + socket,
                               "exec",
                               "-it",
                               "--workdir",
                               "/fixture",
                               guest,
                               "/usr/bin/env",
                               "-i",
                               "HOME=/home/node",
                               "PATH=/usr/local/bin:/usr/bin:/bin",
                               "TERM=xterm-256color",
                               "CODEX_HOME=/home/node/codex",
                               "SSL_CERT_FILE=/home/node/codex-ca-bundle.pem",
                               "CODEX_CA_CERTIFICATE=/home/node/codex-ca-bundle.pem",
                               "/usr/bin/timeout",
                               "--foreground",
                               "--kill-after=1s",
                               "8s",
                               "/usr/local/bin/codex",
                               "--sandbox",
                               "workspace-write",
                               "-c",
                               "approval_policy=\"never\"",
                               "-c",
                               "history.persistence=\"none\"",
                               "--cd",
                               "/fixture",
                               "--no-alt-screen"},
      .terminal_replies_    = true,
      .inherit_environment_ = false,
  });
  REQUIRE(child);
  auto       readiness = codex::readiness{};
  auto       ready     = false;
  auto const until     = std::chrono::steady_clock::now() + 8s;
  while (std::chrono::steady_clock::now() < until && !ready && !readiness.blocked()) {
    auto const screen = terminal.take_snapshot(child->session_id_);
    REQUIRE(screen);
    auto const visible = screen->cursor_ && screen->cursor_->visible_;
    auto const column  = visible ? std::optional<std::size_t>{screen->cursor_->x_} : std::nullopt;
    auto const row     = visible ? std::optional<std::size_t>{screen->cursor_->y_} : std::nullopt;
    ready = readiness.observe(codex::classify(screen->text_, column, row), authenticated, std::chrono::steady_clock::now());
    std::this_thread::sleep_for(50ms);
  }
  CHECK(ready == authenticated);
  CHECK(readiness.blocked() == !authenticated);
  auto const events = terminal.events(child->session_id_, 0);
  REQUIRE(events);
  CHECK(std::ranges::none_of(*events, [](auto const& item) { return item.kind_ == term::event_kind::input; }));
  // Docker may leave an exec process running when its client disconnects. Wait for the guest timer.
  auto       exit    = terminal.exit_status_of(child->session_id_);
  auto const stopped = until + 2s;
  while (exit && !exit->has_value() && std::chrono::steady_clock::now() < stopped) {
    std::this_thread::sleep_for(50ms);
    exit = terminal.exit_status_of(child->session_id_);
  }
  REQUIRE(exit);
  REQUIRE(exit->has_value());
  CHECK((**exit).code_ == 124);
  CHECK(terminal.close_group(group->group_id_));
}
#endif
