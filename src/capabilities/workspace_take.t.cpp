// The `workspace.take` contract: its input, and the text of a conflict. The take itself is tested in
// agent_run_isolated.t.cpp, and its resume in the tests of the resume wrapper.
#include <catch2/catch_test_macros.hpp>

import std;
import centurion.capabilities.workspace_take;

namespace take = centurion::capabilities::workspace_take;

TEST_CASE("a take's input is exactly the lowercase UUID of one call", "[workspace][take]") {
  constexpr auto id = "0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3c4d";
  auto const     ok = take::validate_input(std::format(R"({{"activity_id":"{}"}})", id));
  REQUIRE(ok.has_value());
  CHECK(*ok == id);
  for (auto const* bad :
       {"", "{}", "[]", R"({"activity_id":3})", R"({"activity_id":"../x"})",
        R"({"activity_id":"0A1B2C3D-4E5F-4A6B-8C7D-9E0F1A2B3C4D"})",
        R"({"activity_id":"0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3c4d","path":"/etc"})",
        R"({"activity_id":"0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3c4d","activity_id":"0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3c4d"})",
        R"({"activity_id":"refs/centurion/calls/0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3c4d"})"}) {
    INFO(bad);
    auto const refused = take::validate_input(bad);
    REQUIRE_FALSE(refused.has_value());
    // The reason is fixed text: it never repeats what the caller sent.
    CHECK_FALSE(refused.error().contains("etc"));
  }
}

TEST_CASE("a conflict's message names the call and the paths, and is cut at its bound", "[workspace][take]") {
  constexpr auto id = "0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3c4d";
  CHECK(take::conflict_message(id, {"a.txt"}) ==
        "the kept work of call 0a1b2c3d-4e5f-4a6b-8c7d-9e0f1a2b3c4d conflicts with the run's worktree in 1 path: a.txt");
  CHECK(take::conflict_message(id, {"a.txt", "dir/b.txt"}).ends_with("in 2 paths: a.txt, dir/b.txt"));
  // A path with a control character or bytes that are not UTF-8 is shown as text, never as it is.
  CHECK(take::conflict_message(id, {std::string{"a\nb\xff"}}).ends_with("path: a?b\xEF\xBF\xBD"));

  auto many = std::vector<std::string>{};
  for (auto index = 0; index < 500; ++index) {
    many.push_back(std::format("src/some/deep/directory/file-{}.cpp", index));
  }
  auto const long_message = take::conflict_message(id, many);
  CHECK(long_message.size() <= take::max_message_bytes);
  CHECK(long_message.contains("in 500 paths: src/some/deep/directory/file-0.cpp, "));
  CHECK(long_message.ends_with(", ..."));
  CHECK_FALSE(long_message.contains("file-499"));

  // One path longer than the bound still leaves the count and the mark.
  auto const one = take::conflict_message(id, {std::string(5'000, 'x')});
  CHECK(one.size() <= take::max_message_bytes);
  CHECK(one.ends_with(": ..."));
}
