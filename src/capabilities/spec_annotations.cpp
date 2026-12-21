/// @file
/// @brief The spec version read: contract, validation and the no-follow read.
module;

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

module centurion.capabilities.spec_annotations;

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.capabilities.session_stdout;

namespace centurion::capabilities::spec_annotations {
namespace {

namespace json = centurion::engine::json;

// The input is one object whose `op` selects the fields; the validator below holds the exact rules.
constexpr auto input_schema = std::string_view{
    R"({"type":"object","required":["op"],"additionalProperties":false,"properties":{"op":{"enum":["version","batch"]},"path":{"type":"string","minLength":1,"maxLength":256},"revision":{"type":"integer","minimum":1,"maximum":1000},"answered":{"type":"object","required":["batch_id","answers"],"additionalProperties":false,"properties":{"batch_id":{"type":"string","pattern":"^[0-9a-f]{64}$"},"answers":{"type":"array","minItems":1,"maxItems":64,"items":{"type":"object","required":["id","verdict","text"],"additionalProperties":false,"properties":{"id":{"type":"string","pattern":"^[a-z0-9._-]{1,32}$"},"verdict":{"enum":["applied","declined","answered"]},"text":{"type":"string","minLength":1,"maxLength":1024}}}}}},"batch_id":{"type":"string","pattern":"^[0-9a-f]{64}$"}},"oneOf":[{"properties":{"op":{"const":"version"}},"required":["path","revision"]},{"properties":{"op":{"const":"batch"}},"required":["batch_id"]}]})"};
constexpr auto result_schema = std::string_view{
    R"({"type":"object","additionalProperties":false,"properties":{"error":{"enum":["no_worktree","git_failed","spec_unreadable","spec_too_large","store_unavailable","record_conflict","batch_missing"]},"run_id":{"type":"string"},"revision":{"type":"integer","minimum":1},"path":{"type":"string","maxLength":256},"blob":{"type":"string","pattern":"^[0-9a-f]{40}$|^[0-9a-f]{64}$"},"bytes":{"type":"integer","minimum":0,"maximum":65536},"lines":{"type":"integer","minimum":0},"text":{"type":"string"},"created":{"type":"boolean"},"version":{"const":1},"batch_id":{"type":"string","pattern":"^[0-9a-f]{64}$"},"gate_run_id":{"type":"string"},"gate_key":{"type":"string"},"spec_path":{"type":"string"},"actor_kind":{"enum":["person","workflow"]},"by_claimed":{"type":"string"},"comments":{"type":"array"}},"oneOf":[{"required":["error"]},{"required":["run_id","revision","path","blob","bytes","lines","text","created"]},{"required":["version","batch_id","gate_run_id","gate_key","spec_path","blob","actor_kind","by_claimed","comments"]}]})"};
constexpr auto limits_schema = std::string_view{
    R"({"type":"object","required":["repository"],"additionalProperties":false,"properties":{"repository":{"type":"string","maxLength":4096}}})"};

[[nodiscard]] auto fixed(std::string_view text) -> std::unexpected<std::string> {
  return std::unexpected{std::string{text}};
}

[[nodiscard]] auto lower_hex(std::string_view text, std::size_t size) -> bool {
  return text.size() == size &&
         std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

[[nodiscard]] auto utf8_valid(std::string_view text) -> bool {
  return workspace_changes::sanitize_utf8(text) == text;
}

// A comment id: 1 to 32 characters of [a-z0-9._-].
[[nodiscard]] auto answer_id(std::string_view id) -> bool {
  return !id.empty() && id.size() <= 32 && std::ranges::all_of(id, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
  });
}

// UTF-8 text without a control character, except a line feed or a tab, and with a character that is not a space.
[[nodiscard]] auto plain_text(std::string_view text) -> bool {
  if (!utf8_valid(text)) {
    return false;
  }
  auto visible = false;
  for (auto const ch : text) {
    auto const byte = static_cast<unsigned char>(ch);
    if ((byte < 0x20 && ch != '\n' && ch != '\t') || byte == 0x7F) {
      return false;
    }
    visible = visible || (ch != ' ' && ch != '\n' && ch != '\t');
  }
  return visible;
}

// Why a path is not a relative path inside a worktree, as a fixed text, or an empty text. No empty, `.` or `..` segment, no
// `.git` segment in any case, no backslash, no control byte, UTF-8.
[[nodiscard]] auto path_ok(std::string_view path) -> bool {
  if (path.empty() || path.size() > max_path_bytes || path.front() == '/' || !utf8_valid(path)) {
    return false;
  }
  if (std::ranges::any_of(path, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F || c == '\\'; })) {
    return false;
  }
  for (auto const part : std::views::split(path, '/')) {
    auto const segment = std::string_view{part.begin(), part.end()};
    if (segment.empty() || segment == "." || segment == "..") {
      return false;
    }
    auto lower = std::string{segment};
    std::ranges::transform(lower, lower.begin(),
                           [](char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c); });
    if (lower == ".git") {
      return false;
    }
  }
  return true;
}

[[nodiscard]] auto string_field(json::value object, std::string_view key) -> std::optional<std::string_view> {
  auto const found = object.at_key(key).and_then([](json::value v) { return v.get<std::string_view>(); });
  if (!found) {
    return std::nullopt;
  }
  return *found;
}

[[nodiscard]] auto parse_answered(json::value root) -> std::expected<answered, std::string> {
  auto const object = root.get_object();
  if (!object) {
    return fixed("answered must be an object");
  }
  for (auto const entry : *object) {
    if (entry.key_ != "batch_id" && entry.key_ != "answers") {
      return fixed("answered must have exactly batch_id and answers");
    }
  }
  auto const batch = string_field(root, "batch_id");
  if (!batch || !lower_hex(*batch, 64)) {
    return fixed("answered.batch_id must be 64 lowercase hex digits");
  }
  auto const list = root.at_key("answers").and_then([](json::value v) { return v.get_array(); });
  if (!list || list->size() < 1 || list->size() > max_answers) {
    return fixed("answered.answers must be 1 to 64 answers");
  }
  auto out  = answered{.batch_id_ = std::string{*batch}, .answers_ = {}};
  auto seen = std::set<std::string, std::less<>>{};
  for (auto const item : *list) {
    auto const fields = item.get_object();
    if (!fields) {
      return fixed("an answer must be an object");
    }
    for (auto const entry : *fields) {
      if (entry.key_ != "id" && entry.key_ != "verdict" && entry.key_ != "text") {
        return fixed("an answer must have exactly id, verdict and text");
      }
    }
    auto const id      = string_field(item, "id");
    auto const verdict = string_field(item, "verdict");
    auto const text    = string_field(item, "text");
    if (!id || !answer_id(*id) || !seen.emplace(*id).second) {
      return fixed("an answer id must be unique, 1 to 32 characters of a-z, 0-9, '.', '_' and '-'");
    }
    if (!verdict || (*verdict != "applied" && *verdict != "declined" && *verdict != "answered")) {
      return fixed("an answer verdict must be applied, declined or answered");
    }
    if (!text || text->empty() || text->size() > max_answer_bytes || !plain_text(*text)) {
      return fixed("an answer text must be 1 to 1,024 bytes of UTF-8 without control characters");
    }
    out.answers_.push_back(answer{std::string{*id}, std::string{*verdict}, std::string{*text}});
  }
  return out;
}

// Opens @p relative below the real directory @p worktree, one component at a time, refusing a link at any of them. Returns
// the descriptor of a regular file, or -1.
[[nodiscard]] auto open_below(std::filesystem::path const& worktree, std::string_view relative) -> int {
  auto directory = ::open(worktree.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (directory < 0) {
    return -1;
  }
  auto parts = std::vector<std::string>{};
  for (auto const part : std::views::split(relative, '/')) {
    parts.emplace_back(part.begin(), part.end());
  }
  for (std::size_t index = 0; index < parts.size(); ++index) {
    auto const last = index + 1 == parts.size();
    // A file is opened without blocking, so a FIFO cannot hold the read; it is refused after fstat.
    auto const flags =
        last ? (O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC) : (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    auto const next = ::openat(directory, parts[index].c_str(), flags);
    ::close(directory);
    if (next < 0) {
      return -1;
    }
    directory = next;
  }
  return directory;
}

enum class read_status : std::uint8_t { ok, unreadable, too_large };

// The bytes of the regular file @p relative below @p worktree, at most 64 KiB.
[[nodiscard]] auto read_below(std::filesystem::path const& worktree, std::string_view relative, std::string& out) -> read_status {
  auto const descriptor = open_below(worktree, relative);
  if (descriptor < 0) {
    return read_status::unreadable;
  }
  auto        closer = std::unique_ptr<int, void (*)(int*)>{new int{descriptor}, [](int* fd) {
                                                       ::close(*fd);
                                                       delete fd;
                                                            }};
  struct stat info{};
  if (::fstat(descriptor, &info) != 0 || !S_ISREG(info.st_mode)) {
    return read_status::unreadable;
  }
  if (info.st_size < 0 || static_cast<std::uint64_t>(info.st_size) > max_result_bytes) {
    return read_status::too_large;
  }
  out.clear();
  char buffer[8192];
  while (true) {
    auto const count = ::read(descriptor, buffer, sizeof buffer);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count < 0) {
      return read_status::unreadable;
    }
    if (count == 0) {
      break;
    }
    out.append(buffer, static_cast<std::size_t>(count));
    if (out.size() > max_result_bytes) {
      return read_status::too_large;
    }
  }
  return read_status::ok;
}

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
auto limits_schema_sha256() -> std::string {
  return engine::crypto::sha256_hex(limits_schema);
}

auto validate_limits(std::string_view limits_json) -> std::expected<limits, std::string> {
  return workspace_changes::validate_limits(limits_json);
}

auto validate_input(std::string_view input_json) -> std::expected<call, std::string> {
  if (input_json.empty() || input_json.size() > max_input_bytes) {
    return fixed("the input is empty or too large");
  }
  auto const document = session_stdout::strict_object(input_json);
  if (!document) {
    return fixed("the input is not one JSON object with unique keys");
  }
  auto const root   = document->root();
  auto const object = root.get_object();
  if (!object) {
    return fixed("the input is not one JSON object with unique keys");
  }
  auto const op = string_field(root, "op");
  if (!op || (*op != "version" && *op != "batch")) {
    return fixed("op must be version or batch");
  }
  auto const allowed = [&](std::string_view key) {
    return key == "op" || (*op == "version" ? (key == "path" || key == "revision" || key == "answered") : key == "batch_id");
  };
  for (auto const entry : *object) {
    if (!allowed(entry.key_)) {
      return fixed(*op == "version" ? "a version call has exactly op, path, revision and optionally answered"
                                    : "a batch call has exactly op and batch_id");
    }
  }
  auto out = call{};
  if (*op == "batch") {
    auto const id = string_field(root, "batch_id");
    if (!id || !lower_hex(*id, 64)) {
      return fixed("batch_id must be 64 lowercase hex digits");
    }
    out.operation_ = operation::batch;
    out.batch_id_  = std::string{*id};
    return out;
  }
  auto const path = string_field(root, "path");
  if (!path || !path_ok(*path)) {
    return fixed("path must be a relative path of at most 256 bytes with no empty, ., .. or .git segment");
  }
  auto const revision = root.at_key("revision").and_then([](json::value v) { return v.get<std::int64_t>(); });
  if (!revision || *revision < 1 || *revision > max_revision) {
    return fixed("revision must be an integer from 1 to 1000");
  }
  out.operation_ = operation::version;
  out.path_      = std::string{*path};
  out.revision_  = *revision;
  if (auto const given = root.at_key("answered"); given) {
    auto parsed = parse_answered(*given);
    if (!parsed) {
      return std::unexpected{std::move(parsed.error())};
    }
    out.answered_ = std::move(*parsed);
  }
  return out;
}

auto count_lines(std::string_view text) -> std::uint64_t {
  auto lines = static_cast<std::uint64_t>(std::ranges::count(text, '\n'));
  if (!text.empty() && text.back() != '\n') {
    ++lines;
  }
  return lines;
}

auto error_json(std::string_view code) -> std::string {
  auto text = json::writer{}.begin_object().key("error").value(code).end_object().finish();
  return text ? std::move(*text) : std::string{R"({"error":"git_failed"})"};
}

auto read(workspace_changes::request const& where, call const& input) -> std::expected<spec_text, std::string_view> {
  try {
    auto       error  = std::error_code{};
    auto const status = std::filesystem::symlink_status(where.worktree_, error);
    if (error || !std::filesystem::exists(status)) {
      return std::unexpected{std::string_view{"no_worktree"}};
    }
    // Only a real directory: never a link that could point elsewhere.
    if (!std::filesystem::is_directory(status) || std::filesystem::is_symlink(status)) {
      return std::unexpected{std::string_view{"git_failed"}};
    }
    auto const worktree = std::filesystem::canonical(where.worktree_, error);
    if (error) {
      return std::unexpected{std::string_view{"git_failed"}};
    }
    auto bytes = std::string{};
    switch (read_below(worktree, input.path_, bytes)) {
    case read_status::unreadable:
      return std::unexpected{std::string_view{"spec_unreadable"}};
    case read_status::too_large:
      return std::unexpected{std::string_view{"spec_too_large"}};
    case read_status::ok:
      break;
    }
    // A spec is text: UTF-8, and no NUL.
    if (!utf8_valid(bytes) || bytes.contains('\0')) {
      return std::unexpected{std::string_view{"spec_unreadable"}};
    }
    auto blob = workspace_changes::blob_id(where, bytes);
    if (!blob) {
      return std::unexpected{std::string_view{"git_failed"}};
    }
    auto const lines = count_lines(bytes);
    return spec_text{.path_ = input.path_, .blob_ = std::move(*blob), .text_ = std::move(bytes), .lines_ = lines};
  } catch (...) {
    return std::unexpected{std::string_view{"git_failed"}};
  }
}

auto version_json(std::string_view run_id, std::int64_t revision, spec_text const& file, bool created) -> std::string {
  auto text = json::writer{}
                  .begin_object()
                  .key("run_id")
                  .value(run_id)
                  .key("revision")
                  .value(revision)
                  .key("path")
                  .value(std::string_view{file.path_})
                  .key("blob")
                  .value(std::string_view{file.blob_})
                  .key("bytes")
                  .value(static_cast<std::uint64_t>(file.text_.size()))
                  .key("lines")
                  .value(file.lines_)
                  .key("text")
                  .value(std::string_view{file.text_})
                  .key("created")
                  .value(created)
                  .end_object()
                  .finish();
  if (!text || text->size() > max_result_bytes) {
    return error_json("spec_too_large");
  }
  return std::move(*text);
}
/// @endcond

} // namespace centurion::capabilities::spec_annotations
