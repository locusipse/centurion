// The read of `centurion.read_file@1` (ADR-0111 section 2, proposal 0023 check C3): relative paths only, each component
// opened without following a symbolic link, regular files only, bounded, with the SHA-256 of the bytes read.
#include <catch2/catch_test_macros.hpp>

#include <sys/stat.h>

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.store;
import centurion.host.workspace_read;

namespace {

namespace fs   = std::filesystem;
namespace cap  = centurion::engine::capability;
namespace json = centurion::engine::json;
namespace wr   = centurion::host::workspace_read;

auto write(fs::path const& path, std::string_view text) -> void {
  fs::create_directories(path.parent_path());
  auto out = std::ofstream{path, std::ios::binary};
  out << text;
  REQUIRE(out.good());
}

/// A repository directory and, beside it, a secret outside it.
class place {
  fs::path _root;

public:
  place() {
    auto error = std::error_code{};
    _root = fs::canonical(fs::temp_directory_path(), error) / ("centurion-read-" + centurion::engine::crypto::random_hex_token());
    REQUIRE(fs::create_directories(_root / "repo"));
    write(_root / "repo" / "README.md", "Teal is the colour.\n");
    write(_root / "repo" / "src" / "main.c", "int main(void) { return 0; }\n");
    write(_root / "outside" / "secret.txt", "do not read\n");
  }
  place(place const&)                    = delete;
  auto operator=(place const&) -> place& = delete;
  ~place() {
    auto error = std::error_code{};
    fs::remove_all(_root, error);
  }
  [[nodiscard]] auto repository() const -> fs::path {
    return _root / "repo";
  }
  [[nodiscard]] auto outside() const -> fs::path {
    return _root / "outside";
  }
  [[nodiscard]] auto granted() const -> wr::limits {
    return wr::limits{.repository_ = repository()};
  }
};

auto parse(std::string_view text) -> json::document {
  auto document = json::document::parse(text);
  REQUIRE(document.has_value());
  return std::move(*document);
}

auto field(json::document const& document, std::string_view key) -> std::string {
  auto text = document.root().at_key(key).and_then([](json::value v) { return v.get<std::string>(); });
  REQUIRE(text.has_value());
  return *text;
}

auto number(json::document const& document, std::string_view key) -> std::uint64_t {
  auto value = document.root().at_key(key).and_then([](json::value v) { return v.get<std::uint64_t>(); });
  REQUIRE(value.has_value());
  return *value;
}

auto read(place const& where, std::string_view path, std::uint64_t offset = 0, std::optional<std::uint64_t> length = {})
    -> json::document {
  auto const text = wr::read(wr::input{.path_ = std::string{path}, .offset_ = offset, .length_ = length}, where.granted());
  INFO(text);
  return parse(text);
}

} // namespace

TEST_CASE("read_file reads a file of the repository with its SHA-256", "[read_file]") {
  auto const where  = place{};
  auto const result = read(where, "./src//main.c");
  CHECK(field(result, "outcome") == "read");
  CHECK(field(result, "path") == "src/main.c");
  CHECK(field(result, "encoding") == "utf8");
  CHECK(field(result, "content") == "int main(void) { return 0; }\n");
  CHECK(field(result, "sha256") == centurion::engine::crypto::sha256_hex("int main(void) { return 0; }\n"));
  CHECK(number(result, "size") == 29);
  CHECK_FALSE(result.root().at_key("truncated").and_then([](json::value v) { return v.get<bool>(); }).value());
}

TEST_CASE("read_file reads a range, and says when the file goes on", "[read_file]") {
  auto const where  = place{};
  auto const result = read(where, "README.md", 5, 4);
  CHECK(field(result, "content") == "is t");
  CHECK(number(result, "offset") == 5);
  CHECK(number(result, "length") == 4);
  CHECK(result.root().at_key("truncated").and_then([](json::value v) { return v.get<bool>(); }).value());
  CHECK(field(read(where, "README.md", 100), "content").empty());
}

TEST_CASE("read_file stops at the grant's read limit", "[read_file]") {
  auto const where = place{};
  write(where.repository() / "big.txt", std::string(2'000, 'x'));
  auto limits            = where.granted();
  limits.max_read_bytes_ = 1'000;
  auto const result      = parse(wr::read(wr::input{.path_ = "big.txt", .offset_ = 0, .length_ = {}}, limits));
  CHECK(number(result, "length") == 1'000);
  CHECK(result.root().at_key("truncated").and_then([](json::value v) { return v.get<bool>(); }).value());
  CHECK(field(parse(wr::read(wr::input{.path_ = "big.txt", .offset_ = 0, .length_ = 1'500}, limits)), "outcome") == "too_large");
}

TEST_CASE("read_file encodes binary content and a range that splits a character as base64", "[read_file]") {
  auto const where = place{};
  write(where.repository() / "bytes.bin", std::string{"\x00\xff\x01", 3});
  auto const binary = read(where, "bytes.bin");
  CHECK(field(binary, "encoding") == "base64");
  CHECK(centurion::engine::crypto::base64_decode(field(binary, "content")) == std::string{"\x00\xff\x01", 3});
  write(where.repository() / "accent.txt", "caf\xc3\xa9");
  CHECK(field(read(where, "accent.txt", 0, 4), "encoding") == "base64");
  CHECK(field(read(where, "accent.txt"), "encoding") == "utf8");
}

TEST_CASE("read_file refuses a path before opening anything, without echoing it", "[read_file]") {
  auto const where = place{};
  for (auto const& path : {std::string{"/etc/passwd"}, std::string{"../outside/secret.txt"}, std::string{"src/../../x"},
                           std::string{"a\0b", 3}, std::string{"\xff\xfe"}, std::string{"."}, std::string{"./"}}) {
    CAPTURE(path);
    auto const result = read(where, path);
    CHECK(field(result, "outcome") == "refused");
    CHECK(field(result, "path").empty());
  }
}

TEST_CASE("read_file never follows a symbolic link", "[read_file]") {
  auto const where = place{};
  fs::create_symlink(where.outside() / "secret.txt", where.repository() / "link.txt");
  fs::create_directory_symlink(where.outside(), where.repository() / "out");
  fs::create_symlink("README.md", where.repository() / "inside.txt");
  CHECK(field(read(where, "link.txt"), "outcome") == "symlink");
  CHECK(field(read(where, "out/secret.txt"), "outcome") == "symlink");
  CHECK(field(read(where, "inside.txt"), "outcome") == "symlink");
}

TEST_CASE("read_file reads only regular files", "[read_file]") {
  auto const where = place{};
  CHECK(field(read(where, "src"), "outcome") == "not_a_file");
  CHECK(field(read(where, "missing.txt"), "outcome") == "not_found");
  CHECK(field(read(where, "README.md/x"), "outcome") == "not_found");
  auto const fifo = where.repository() / "pipe";
  REQUIRE(::mkfifo(fifo.c_str(), 0600) == 0);
  CHECK(field(read(where, "pipe"), "outcome") == "not_a_file");
}

TEST_CASE("read_file's result stays within the grant's result limit", "[read_file]") {
  auto const where = place{};
  write(where.repository() / "binary.bin", std::string(3'000, '\xff'));
  auto limits              = where.granted();
  limits.max_result_bytes_ = 2'048;
  auto const result        = parse(wr::read(wr::input{.path_ = "binary.bin", .offset_ = 0, .length_ = {}}, limits));
  CHECK(field(result, "outcome") == "too_large");
}

TEST_CASE("read_file's grant and input are checked", "[read_file]") {
  CHECK(wr::validate_limits(R"({"repository":"/tmp/repo"})").has_value());
  CHECK(wr::validate_limits(R"({"repository":"/tmp/repo","max_read_bytes":1024})")->max_read_bytes_ == 1024);
  CHECK_FALSE(wr::validate_limits(R"({"repository":"relative"})").has_value());
  CHECK_FALSE(wr::validate_limits(R"({"repository":"/tmp/repo","max_read_bytes":300000})").has_value());
  CHECK_FALSE(wr::validate_limits(R"({"repository":"/tmp/repo","extra":1})").has_value());
  CHECK_FALSE(wr::validate_limits(R"({})").has_value());
  CHECK(wr::validate_input(R"({"path":"a.txt","offset":3,"length":10})").has_value());
  CHECK_FALSE(wr::validate_input(R"({"path":"a.txt","length":0})").has_value());
  CHECK_FALSE(wr::validate_input(R"({"path":"a.txt","mode":"w"})").has_value());
  CHECK_FALSE(wr::validate_input(R"({"offset":1})").has_value());
}

TEST_CASE("workspace.read admits only an installed bundle and returns the read", "[read_file]") {
  auto const where          = place{};
  auto       implementation = wr::make();
  CHECK(implementation->descriptor().default_ == cap::call_default::run_again);
  auto const grant = std::format(R"({{"repository":"{}"}})", where.repository().string());
  auto       call  = [&](centurion::engine::store::workflow_origin origin) {
    auto data     = parse(R"({"path":"README.md"})");
    auto limits   = parse(grant);
    auto executor = centurion::engine::async::thread_executor{};
    auto scope    = centurion::engine::async::task_scope{executor};
    auto result   = std::optional<cap::call_outcome>{};
    auto consume  = [&]() -> centurion::engine::async::task<void> {
      auto context                = cap::capability_context{};
      context.caller_.origin_     = origin;
      context.granted_by_.origin_ = origin;
      result                      = co_await implementation->call(std::move(context), data.root(), limits.root());
    };
    REQUIRE(scope.spawn(consume()));
    REQUIRE(scope.join().failures_.empty());
    REQUIRE(result.has_value());
    return std::move(*result);
  };
  auto const installed = call(centurion::engine::store::workflow_origin::file);
  REQUIRE(installed.has_value());
  auto const text = json::minify(installed->value_.root());
  REQUIRE(text.has_value());
  CHECK(field(parse(*text), "content") == "Teal is the colour.\n");
  auto const generated = call(centurion::engine::store::workflow_origin::generated);
  REQUIRE_FALSE(generated.has_value());
  CHECK(generated.error().code_ == "read_admission_refused");
}
