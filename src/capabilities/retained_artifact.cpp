module centurion.capabilities.retained_artifact;
import std;
import centurion.engine.crypto;

namespace centurion::capabilities::retained_artifact {
/// @cond implementation
auto publish(std::filesystem::path const& directory, std::string_view name, std::string_view bytes) -> std::optional<descriptor> {
  constexpr auto allowed = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.";
  if (name.empty() || name.starts_with('.') || name.size() > 128 || name.find_first_not_of(allowed) != name.npos ||
      bytes.size() > 4 * 1024 * 1024) {
    return std::nullopt;
  }
  auto       record    = descriptor{std::string{name}, engine::crypto::sha256_hex(bytes), bytes.size()};
  auto const temporary = directory / (".artifact-" + engine::crypto::random_hex_token());
  auto       staged    = std::ofstream{temporary, std::ios::binary | std::ios::noreplace};
  if (!staged) {
    return std::nullopt;
  }
  staged.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  staged.close();
  std::error_code error;
  if (staged) {
    std::filesystem::permissions(temporary, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write, error);
    if (!error) {
      std::filesystem::rename(temporary, directory / ("artifact-" + record.sha256_), error);
      if (!error) {
        return record;
      }
    }
  }
  std::filesystem::remove(temporary, error);
  return std::nullopt;
}
/// @endcond
} // namespace centurion::capabilities::retained_artifact
