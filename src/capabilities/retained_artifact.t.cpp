#include <catch2/catch_test_macros.hpp>
import std;
import centurion.engine.crypto;
import centurion.capabilities.retained_artifact;

TEST_CASE("retained artifacts match exact published bytes and refuse path names", "[host][artifact]") {
  namespace fs = std::filesystem;
  using centurion::capabilities::retained_artifact::publish;
  auto root = fs::temp_directory_path() / centurion::engine::crypto::random_hex_token();
  REQUIRE(fs::create_directory(root));
  auto const first = publish(root, "NOTES.md", "red\n");
  REQUIRE(first);
  CHECK(first->sha256_ == centurion::engine::crypto::sha256_hex("red\n"));
  CHECK(first->size_ == 4);
  auto file = std::ifstream(root / ("artifact-" + first->sha256_), std::ios::binary);
  CHECK(std::string(std::istreambuf_iterator<char>{file}, {}) == "red\n");
  CHECK_FALSE(publish(root, "../private", "no"));
  CHECK_FALSE(publish(root / "missing", "NOTES.md", "no"));
  fs::remove_all(root);
}
