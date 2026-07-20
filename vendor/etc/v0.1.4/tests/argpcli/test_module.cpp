#include <catch2/catch_test_macros.hpp>

import etc.argpcli;

TEST_CASE("the public module exports its semantic version", "[module]") {
  REQUIRE(etc::argpcli::version == "0.1.4");
}
