#ifdef CENTURION_IMPULSOR_SESSION
#include <catch2/catch_test_macros.hpp>

import centurion.capabilities.colours_fixture;
import centurion.capabilities.session_guest;

TEST_CASE("guest fixture evidence admits only a recognized bounded checkpoint", "[host][colours]") {
  namespace fixture = centurion::capabilities::colours_fixture;
  using centurion::capabilities::session_guest::decode_checkpoint;

  auto const final = decode_checkpoint("31\n");
  REQUIRE(final);
  CHECK(final->notes_ == fixture::notes::red_blue);
  CHECK(final->count_ == fixture::count::written);
  auto const count_first = decode_checkpoint("01\n");
  REQUIRE(count_first);
  CHECK(count_first->notes_ == fixture::notes::absent);
  CHECK(count_first->count_ == fixture::count::written);
  CHECK_FALSE(decode_checkpoint("31\nprivate"));
  CHECK_FALSE(decode_checkpoint("32\n"));
  auto const green = decode_checkpoint("40\n");
  REQUIRE(green);
  CHECK(green->notes_ == fixture::notes::green);
  CHECK(green->count_ == fixture::count::absent);
  CHECK_FALSE(decode_checkpoint("51\n"));
  CHECK_FALSE(decode_checkpoint("31"));
}
#endif
