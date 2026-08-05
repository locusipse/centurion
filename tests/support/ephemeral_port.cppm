/**
 * @file
 * @brief Test-only module handing out kernel-assigned loopback listener ports.
 *
 * @note This module requires an **active Catch2 run context** for the same
 * reason, and with the same deliberate trade, documented on
 * `centurion.test.process_warmup`: failures are reported through `REQUIRE` so
 * they surface as a located test failure rather than as an error code a call
 * site would drop.
 */
module;

#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

export module centurion.test.ephemeral_port;

import std;

namespace centurion::test {

/**
 * @brief Reserves a loopback TCP port the kernel is not currently handing out.
 *
 * Hand-assigned fixed listener ports are not safe when the Catch2 binaries run
 * concurrently (task 5873): the loser of a collision fails its bind, its client
 * connect still succeeds against the *winner's* daemon because the end-to-end
 * tests share one transport token, and the request then commits into the other
 * test's database — surfacing much later as an unexplained missing row.
 * Reserving an ephemeral port from the kernel gives each listener an address no
 * sibling test can be holding.
 *
 * The probe socket is bound to obtain the assignment and then closed, so the
 * port is free for the caller to bind. This is a reservation by convention
 * rather than by lease: the kernel will not immediately reassign the number,
 * which is what makes it safe in practice, but nothing holds it.
 *
 * @return Host-order TCP port number on 127.0.0.1.
 */
export auto reserve_ephemeral_port() -> std::uint16_t {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  REQUIRE(fd >= 0);
  ::sockaddr_in address{};
  address.sin_family      = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port        = 0;
  REQUIRE(::bind(fd, reinterpret_cast<const ::sockaddr*>(std::addressof(address)), sizeof(address)) == 0);
  ::socklen_t size = sizeof(address);
  REQUIRE(::getsockname(fd, reinterpret_cast<::sockaddr*>(std::addressof(address)), std::addressof(size)) == 0);
  ::close(fd);
  return ntohs(address.sin_port);
}

} // namespace centurion::test
