module centurion.identity;

import std;

namespace centurion::identity {

uuid_v7_source::uuid_v7_source() : _random(std::random_device{}()) {
}

auto uuid_v7_source::operator()() -> std::string {
  std::array<std::uint8_t, 16> bytes{};
  const auto                   milliseconds = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  std::scoped_lock lock(_mutex);
  for (auto index = 0U; index < 6U; ++index) {
    const auto shift = static_cast<unsigned>((5U - index) * 8U);
    bytes[index]     = static_cast<std::uint8_t>((milliseconds >> shift) & 0xffU);
  }
  const auto first_random  = _random();
  const auto second_random = _random();
  bytes[6]                 = static_cast<std::uint8_t>(0x70U | ((first_random >> 56U) & 0x0fU));
  bytes[7]                 = static_cast<std::uint8_t>((first_random >> 48U) & 0xffU);
  bytes[8]                 = static_cast<std::uint8_t>(0x80U | ((first_random >> 40U) & 0x3fU));
  for (auto index = 9U; index < 16U; ++index) {
    const auto shift = static_cast<unsigned>((15U - index) * 8U);
    bytes[index]     = static_cast<std::uint8_t>((second_random >> shift) & 0xffU);
  }
  return std::format("{:02x}{:02x}{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-"
                     "{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
                     bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8], bytes[9],
                     bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
}

} // namespace centurion::identity
