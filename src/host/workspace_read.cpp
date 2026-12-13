/// @file
/// @brief The `workspace.read` capability (ADR-0111 section 2).
module;

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

module centurion.host.workspace_read;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.store;
import centurion.host.agent_contract;
import centurion.host.session_stdout;

namespace centurion::host::workspace_read {
namespace {

namespace cap  = engine::capability;
namespace json = engine::json;
namespace st   = engine::store;

constexpr auto input_schema = std::string_view{
    R"({"type":"object","required":["path"],"additionalProperties":false,"properties":{"path":{"type":"string","minLength":1,"maxLength":4096},"offset":{"type":"integer","minimum":0},"length":{"type":"integer","minimum":1,"maximum":262144}}})"};
constexpr auto result_schema = std::string_view{
    R"({"type":"object","required":["outcome","path"],"additionalProperties":false,"properties":{"outcome":{"enum":["read","refused","not_found","not_a_file","symlink","too_large","io_error"]},"path":{"type":"string"},"reason":{"type":"string"},"offset":{"type":"integer","minimum":0},"length":{"type":"integer","minimum":0},"size":{"type":"integer","minimum":0},"truncated":{"type":"boolean"},"encoding":{"enum":["utf8","base64"]},"content":{"type":"string"},"sha256":{"type":"string","pattern":"^[0-9a-f]{64}$"}}})"};
constexpr auto limits_schema = std::string_view{
    R"({"type":"object","required":["repository"],"additionalProperties":false,"properties":{"repository":{"type":"string","maxLength":4096},"max_read_bytes":{"type":"integer","minimum":1,"maximum":262144},"max_result_bytes":{"type":"integer","minimum":1024,"maximum":393216}}})"};

auto fixed(std::string_view reason) -> std::unexpected<std::string> {
  return std::unexpected{std::string{reason}};
}

auto refuse(std::string code, std::string message) -> cap::call_outcome {
  return std::unexpected(cap::capability_failure{.code_ = std::move(code), .message_ = std::move(message), .retryable_ = false});
}

// True when @p text is well-formed UTF-8: no overlong form, no surrogate, nothing past U+10FFFF.
auto utf8(std::string_view text) -> bool {
  auto i = std::size_t{};
  while (i < text.size()) {
    auto const lead = static_cast<unsigned char>(text[i]);
    if (lead < 0x80) {
      ++i;
      continue;
    }
    auto extra = std::size_t{};
    auto point = std::uint32_t{};
    if (lead >= 0xc2 && lead <= 0xdf) {
      extra = 1;
      point = lead & 0x1fu;
    } else if (lead >= 0xe0 && lead <= 0xef) {
      extra = 2;
      point = lead & 0x0fu;
    } else if (lead >= 0xf0 && lead <= 0xf4) {
      extra = 3;
      point = lead & 0x07u;
    } else {
      return false;
    }
    if (i + extra >= text.size()) {
      return false;
    }
    for (auto k = std::size_t{1}; k <= extra; ++k) {
      auto const next = static_cast<unsigned char>(text[i + k]);
      if ((next & 0xc0u) != 0x80u) {
        return false;
      }
      point = (point << 6u) | (next & 0x3fu);
    }
    if ((extra == 2 && (point < 0x800 || (point >= 0xd800 && point <= 0xdfff))) ||
        (extra == 3 && (point < 0x10000 || point > 0x10ffff))) {
      return false;
    }
    i += extra + 1;
  }
  return true;
}

// The path's components, or nothing when the path is refused: absolute, NUL, invalid UTF-8, an empty or `..` component.
// A `.` component is dropped.
auto components(std::string_view path) -> std::optional<std::vector<std::string>> {
  if (path.empty() || path.size() > max_path_bytes || path.front() == '/' || path.contains('\0') || !utf8(path)) {
    return std::nullopt;
  }
  auto parts = std::vector<std::string>{};
  for (auto const part : std::views::split(path, '/')) {
    auto const name = std::string_view{part.begin(), part.end()};
    if (name.empty() || name == ".") {
      continue;
    }
    if (name == "..") {
      return std::nullopt;
    }
    parts.emplace_back(name);
  }
  if (parts.empty()) {
    return std::nullopt;
  }
  return parts;
}

// Closes a descriptor when it goes out of scope.
class descriptor {
  int _fd{-1};

public:
  explicit descriptor(int fd) : _fd(fd) {
  }
  descriptor(descriptor const&)                    = delete;
  auto operator=(descriptor const&) -> descriptor& = delete;
  descriptor(descriptor&& other) noexcept : _fd(std::exchange(other._fd, -1)) {
  }
  auto operator=(descriptor&& other) noexcept -> descriptor& {
    if (this != &other) {
      if (_fd >= 0) {
        ::close(_fd);
      }
      _fd = std::exchange(other._fd, -1);
    }
    return *this;
  }
  ~descriptor() {
    if (_fd >= 0) {
      ::close(_fd);
    }
  }
  [[nodiscard]] auto get() const -> int {
    return _fd;
  }
  [[nodiscard]] auto valid() const -> bool {
    return _fd >= 0;
  }
};

auto failure(std::string_view outcome, std::string_view path, std::string_view reason) -> std::string {
  auto w = json::writer{};
  auto text =
      w.begin_object().key("outcome").value(outcome).key("path").value(path).key("reason").value(reason).end_object().finish();
  return text ? *text : std::string{R"({"outcome":"io_error","path":"","reason":"the result could not be encoded"})"};
}

// An `openat` failure as an outcome. `ELOOP` (and `EMLINK` on some systems) is a symbolic link met with `O_NOFOLLOW`.
auto open_failure(int error, std::string_view path) -> std::string {
  switch (error) {
  case ELOOP:
  case EMLINK:
    return failure("symlink", path, "a component of the path is a symbolic link");
  case ENOENT:
    return failure("not_found", path, "no such file");
  case ENOTDIR:
    return failure("not_found", path, "a component of the path is not a directory");
  case EACCES:
  case EPERM:
    return failure("io_error", path, "permission denied");
  default:
    return failure("io_error", path, "the file could not be opened");
  }
}

class read_capability final : public cap::capability {
  cap::capability_descriptor _descriptor{.name_                 = std::string{capability_name},
                                         .version_              = 1,
                                         .input_schema_digest_  = engine::crypto::sha256_hex(input_schema),
                                         .output_schema_digest_ = engine::crypto::sha256_hex(result_schema),
                                         .limits_schema_digest_ = engine::crypto::sha256_hex(limits_schema),
                                         .default_              = cap::call_default::run_again,
                                         .implementation_       = std::string{implementation}};

public:
  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  auto call(cap::capability_context context, json::value input_value, json::value limits_value)
      -> engine::async::task<cap::call_outcome> override {
    if (context.caller_.origin_ != st::workflow_origin::file || context.granted_by_.origin_ != st::workflow_origin::file) {
      co_return refuse("read_admission_refused", "only an installed bundle may read the repository");
    }
    auto const limits_text = json::minify(limits_value);
    auto const granted     = limits_text ? validate_limits(*limits_text) : fixed("the grant is not valid");
    if (!granted) {
      co_return refuse("read_admission_refused", "the workspace.read grant is not valid");
    }
    auto const input_text = json::minify(input_value);
    auto const call       = input_text ? validate_input(*input_text) : fixed("the input is not valid JSON");
    if (!call) {
      co_return refuse("read_input_refused", call.error());
    }
    auto const text     = read(*call, *granted);
    auto       value    = json::document::parse(text);
    auto       recorded = json::document::parse(text);
    if (!value || !recorded) {
      co_return refuse("read_result_refused", "the read result could not be encoded");
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
  }
};

} // namespace

/// @cond implementation
auto input_schema_json() -> std::string_view {
  return input_schema;
}

auto result_schema_json() -> std::string_view {
  return result_schema;
}

auto limits_schema_json() -> std::string_view {
  return limits_schema;
}

auto input_schema_sha256() -> std::string {
  return engine::crypto::sha256_hex(input_schema);
}

auto result_schema_sha256() -> std::string {
  return engine::crypto::sha256_hex(result_schema);
}

auto validate_limits(std::string_view text) -> std::expected<limits, std::string> {
  if (text.empty() || text.size() > 8'192) {
    return fixed("limits are empty or too large");
  }
  auto const document = session_stdout::strict_object(text);
  if (!document) {
    return fixed("limits are not one JSON object with unique keys");
  }
  auto const root   = document->root();
  auto const object = root.get_object();
  if (!object) {
    return fixed("limits are not one JSON object with unique keys");
  }
  auto out = limits{};
  for (auto const entry : *object) {
    if (entry.key_ == "repository") {
      auto const repository = entry.value_.get<std::string_view>();
      if (!repository) {
        return fixed("repository must be a string");
      }
      auto path = agent_contract::repository_path(*repository);
      if (!path) {
        return std::unexpected{std::move(path.error())};
      }
      out.repository_ = std::move(*path);
    } else if (entry.key_ == "max_read_bytes") {
      auto const number = entry.value_.get<std::uint64_t>();
      if (!number || *number < 1 || *number > max_read_bytes) {
        return fixed("max_read_bytes must be an integer from 1 to 262144");
      }
      out.max_read_bytes_ = *number;
    } else if (entry.key_ == "max_result_bytes") {
      auto const number = entry.value_.get<std::uint64_t>();
      if (!number || *number < 1'024 || *number > max_result_bytes) {
        return fixed("max_result_bytes must be an integer from 1024 to 393216");
      }
      out.max_result_bytes_ = *number;
    } else {
      return fixed("limits may have only repository, max_read_bytes and max_result_bytes");
    }
  }
  if (out.repository_.empty()) {
    return fixed("limits must have repository");
  }
  return out;
}

auto validate_input(std::string_view text) -> std::expected<input, std::string> {
  if (text.empty() || text.size() > 16'384) {
    return fixed("the input is empty or too large");
  }
  auto const document = session_stdout::strict_object(text);
  if (!document) {
    return fixed("the input is not one JSON object with unique keys");
  }
  auto const object = document->root().get_object();
  if (!object) {
    return fixed("the input is not one JSON object with unique keys");
  }
  auto out      = input{};
  auto has_path = false;
  for (auto const entry : *object) {
    if (entry.key_ == "path") {
      auto const path = entry.value_.get<std::string_view>();
      if (!path) {
        return fixed("path must be a string");
      }
      out.path_ = std::string{*path};
      has_path  = true;
    } else if (entry.key_ == "offset") {
      auto const number = entry.value_.get<std::uint64_t>();
      if (!number) {
        return fixed("offset must be a non-negative integer");
      }
      out.offset_ = *number;
    } else if (entry.key_ == "length") {
      auto const number = entry.value_.get<std::uint64_t>();
      if (!number || *number < 1 || *number > max_read_bytes) {
        return fixed("length must be an integer from 1 to 262144");
      }
      out.length_ = *number;
    } else {
      return fixed("the input may have only path, offset and length");
    }
  }
  if (!has_path) {
    return fixed("the input must have path");
  }
  return out;
}

auto read(input const& call, limits const& granted) -> std::string {
  auto const parts = components(call.path_);
  // A path that is refused is never echoed: it may be absolute, or not UTF-8.
  if (!parts) {
    return failure("refused", "", "the path must be relative, UTF-8, without NUL and without a .. component");
  }
  auto normalized = std::string{};
  for (auto const& part : *parts) {
    normalized += normalized.empty() ? part : "/" + part;
  }
  if (call.length_ && *call.length_ > granted.max_read_bytes_) {
    return failure("too_large", normalized, "the length is more than the grant allows");
  }

  auto directory = descriptor{::open(granted.repository_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
  if (!directory.valid()) {
    return failure("io_error", normalized, "the repository could not be opened");
  }
  for (auto i = std::size_t{}; i + 1 < parts->size(); ++i) {
    auto next = descriptor{::openat(directory.get(), (*parts)[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
    if (!next.valid()) {
      auto const error = errno;
      // A symbolic link to a directory opened with O_DIRECTORY | O_NOFOLLOW fails ENOTDIR on some systems: ask.
      struct stat link{};
      if (error == ENOTDIR && ::fstatat(directory.get(), (*parts)[i].c_str(), &link, AT_SYMLINK_NOFOLLOW) == 0 &&
          S_ISLNK(link.st_mode)) {
        return failure("symlink", normalized, "a component of the path is a symbolic link");
      }
      return open_failure(error, normalized);
    }
    directory = std::move(next);
  }
  // O_NONBLOCK: a FIFO opens without waiting for a writer, and is then refused as not a regular file.
  auto file = descriptor{::openat(directory.get(), parts->back().c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
  if (!file.valid()) {
    return open_failure(errno, normalized);
  }
  struct stat info{};
  if (::fstat(file.get(), &info) != 0) {
    return failure("io_error", normalized, "the file could not be read");
  }
  if (S_ISDIR(info.st_mode)) {
    return failure("not_a_file", normalized, "the path names a directory");
  }
  if (!S_ISREG(info.st_mode)) {
    return failure("not_a_file", normalized, "the path names something other than a regular file");
  }

  auto const size   = static_cast<std::uint64_t>(info.st_size);
  auto const offset = std::min(call.offset_, size);
  auto const wanted = call.length_.value_or(granted.max_read_bytes_);
  auto const length = std::min(wanted, size - offset);
  auto       bytes  = std::string(static_cast<std::size_t>(length), '\0');
  auto       done   = std::size_t{};
  while (done < bytes.size()) {
    auto const got = ::pread(file.get(), bytes.data() + done, bytes.size() - done, static_cast<off_t>(offset + done));
    if (got < 0) {
      if (errno == EINTR) {
        continue;
      }
      return failure("io_error", normalized, "the file could not be read");
    }
    if (got == 0) {
      break;
    }
    done += static_cast<std::size_t>(got);
  }
  bytes.resize(done);

  auto const text    = utf8(bytes);
  auto const content = text ? bytes : engine::crypto::base64_encode(bytes);
  auto       w       = json::writer{};
  auto       encoded = w.begin_object()
                           .key("outcome")
                           .value("read")
                           .key("path")
                           .value(std::string_view{normalized})
                           .key("offset")
                           .value(offset)
                           .key("length")
                           .value(static_cast<std::uint64_t>(bytes.size()))
                           .key("size")
                           .value(size)
                           .key("truncated")
                           .value(offset + bytes.size() < size)
                           .key("encoding")
                           .value(text ? "utf8" : "base64")
                           .key("content")
                           .value(std::string_view{content})
                           .key("sha256")
                           .value(std::string_view{engine::crypto::sha256_hex(bytes)})
                           .end_object()
                           .finish();
  if (!encoded) {
    return failure("io_error", normalized, "the result could not be encoded");
  }
  if (encoded->size() > granted.max_result_bytes_) {
    return failure("too_large", normalized, "the result is larger than the grant allows; read a smaller range");
  }
  return std::move(*encoded);
}

auto make() -> std::shared_ptr<engine::capability::capability> {
  return std::make_shared<read_capability>();
}
/// @endcond

} // namespace centurion::host::workspace_read
