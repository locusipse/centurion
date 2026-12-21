// The Docker profile gate is verified with synthetic inspect reports.
#include <catch2/catch_test_macros.hpp>

#ifdef CENTURION_IMPULSOR_SESSION

import std;
import centurion.capabilities.session_docker;

namespace {

namespace docker = centurion::capabilities::session_docker;
using namespace std::chrono_literals;

constexpr auto id   = "c588c410129c4d0137d78da37ad8c889351db322e5011c99edb3c4fad24c73e1";
constexpr auto name = "centurion-colours-codex";

auto approved() -> std::string {
  return R"("c588c410129c4d0137d78da37ad8c889351db322e5011c99edb3c4fad24c73e1" "/centurion-colours-codex" )"
         R"("sha256:c57a94e963b6a97d7e1d5f17bd8e84103d3b13b88cb68bb80fd95aa303a2b151" )"
         R"("1000:1000" ["docker-entrypoint.sh"] ["/bin/sleep","infinity"] true false false true false true )"
         R"("none" 1073741824 "bridge" ["no-new-privileges"] ["ALL"] null null null null null [] )"
         R"({"/fixture":"rw,nosuid,nodev,noexec,uid=1000,gid=1000,mode=0700,size=16m",)"
         R"("/home/node":"rw,nosuid,nodev,noexec,uid=1000,gid=1000,mode=0700,size=128m",)"
         R"("/tmp":"rw,nosuid,nodev,noexec,mode=1777,size=64m"} false {} "" "private" [] null "no")"
         "\n";
}

} // namespace

TEST_CASE("Docker guest inspection binds to the exact approved image and configuration", "[host][session_docker]") {
  auto const report = approved();
  REQUIRE(docker::verify_inspection(report, id, name));
  CHECK_FALSE(docker::verify_inspection(report, id, "centurion-colours-claude"));
  CHECK_FALSE(docker::verify_inspection(report, "c588c41", name));
  CHECK_FALSE(docker::verify_inspection(report, id, "arbitrary-container"));
  CHECK_FALSE(docker::verify_inspection(report + report, id, name));
  auto codex_exec = report;
  codex_exec.replace(codex_exec.find(name), std::string_view{name}.size(), "centurion-colours-codex-exec");
  CHECK_FALSE(docker::verify_inspection(codex_exec, id, "centurion-colours-codex-exec"));
  auto const offset = codex_exec.find("no-new-privileges");
  codex_exec.replace(offset, std::string_view{"no-new-privileges"}.size(), R"(no-new-privileges","seccomp=unconfined)");
  CHECK_FALSE(docker::verify_inspection(codex_exec, id, "centurion-colours-codex-exec"));

  auto const mutations = std::array{
      std::pair{"sha256:c57a94e", "sha256:e57a94e"},
      std::pair{"1000:1000", "0:0"},
      std::pair{"true false false true false true", "false false false true false true"},
      std::pair{"true false false true false true", "true false false false false true"},
      std::pair{"true false false true false true", "true false false true true true"},
      std::pair{"\"none\" 1073741824", "\"json-file\" 1073741824"},
      std::pair{"no-new-privileges", "another-option"},
      std::pair{"[\"ALL\"] null", "[] [\"SYS_ADMIN\"]"},
      std::pair{"null null null null []", "[\"/host:/guest\"] null null null []"},
      std::pair{"mode=0700,size=16m", "mode=0777,size=16m"},
      std::pair{"\"private\" [] null", "\"host\" [] null"},
  };
  for (auto const& [before, after] : mutations) {
    INFO(before);
    auto       modified = report;
    auto const at       = modified.find(before);
    REQUIRE(at != std::string::npos);
    modified.replace(at, std::string_view(before).size(), after);
    CHECK_FALSE(docker::verify_inspection(modified, id, name));
  }
}

TEST_CASE("Docker control rejects relative sockets and ordinary files before dispatch", "[host][session_docker]") {
  auto const args     = std::array<std::string, 1>{"version"};
  auto const deadline = std::chrono::steady_clock::now() + 5s;
  auto const relative = docker::command("docker.sock", args, deadline);
  auto const no_sock  = docker::command("/dev/null", args, deadline);
  REQUIRE_FALSE(relative);
  REQUIRE_FALSE(no_sock);
  CHECK(relative.error() == no_sock.error());
  CHECK(relative.error() == "the Docker control command configuration was refused");
}

#endif
