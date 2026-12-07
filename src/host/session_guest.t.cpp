#ifdef CENTURION_IMPULSOR_SESSION
#include <catch2/catch_test_macros.hpp>

import centurion.host.colours_fixture;
import centurion.host.session_guest;

TEST_CASE("guest fixture evidence admits only a recognized bounded checkpoint", "[host][colours]") {
  namespace fixture = centurion::host::colours_fixture;
  using centurion::host::session_guest::decode_checkpoint;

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
  CHECK_FALSE(decode_checkpoint("41\n"));
  CHECK_FALSE(decode_checkpoint("31"));
}
#endif
