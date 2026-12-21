/// @file
/// @brief The workspace snapshot: contract, caps and the hardened git read.
module;

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

module centurion.capabilities.workspace_changes;

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.capabilities.agent_contract;
import centurion.capabilities.git_sandbox;
import centurion.capabilities.session_stdout;

namespace centurion::capabilities::workspace_changes {
namespace {

namespace json = centurion::engine::json;
using namespace std::chrono_literals;

constexpr auto input_schema = std::string_view{
    R"({"type":"object","required":["label"],"additionalProperties":false,"properties":{"label":{"type":"string","maxLength":128},"key":{"type":"string","minLength":1,"maxLength":64,"pattern":"^[A-Za-z0-9._-]+$"},"branch":{"type":"string","minLength":1,"maxLength":128,"pattern":"^[A-Za-z0-9][A-Za-z0-9._/-]*$"}},"oneOf":[{"required":["key"]},{"required":["branch"]}]})"};
constexpr auto result_schema = std::string_view{
    R"({"type":"object","additionalProperties":false,"properties":{"error":{"enum":["no_worktree","git_failed"]},"branch_exists":{"type":"boolean"},"base_commit":{"type":"string","pattern":"^[0-9a-f]{40}$"},"head":{"type":"string","pattern":"^[0-9a-f]{40}$"},"files":{"type":"array","maxItems":256,"items":{"type":"object","required":["path","status","added","removed"],"additionalProperties":false,"properties":{"path":{"type":"string","maxLength":1024},"path_truncated":{"const":true},"status":{"enum":["A","M","D","T","?"]},"uncommitted":{"const":true},"added":{"type":"integer","minimum":0},"removed":{"type":"integer","minimum":0}}}},"diff":{"type":"string","maxLength":32768},"truncated":{"type":"boolean"}},"oneOf":[{"required":["error"]},{"required":["branch_exists"]},{"required":["base_commit","head","files","diff","truncated"]}]})"};
constexpr auto limits_schema = std::string_view{
    R"({"type":"object","required":["repository"],"additionalProperties":false,"properties":{"repository":{"type":"string","maxLength":4096}}})"};

[[nodiscard]] auto fixed(std::string_view text) -> std::unexpected<std::string> {
  return std::unexpected{std::string{text}};
}

// The length of the well-formed UTF-8 character that starts @p text, or 0 when it does not start one.
[[nodiscard]] auto character_length(std::string_view text) -> std::size_t {
  if (text.empty()) {
    return 0;
  }
  auto const    lead   = static_cast<unsigned char>(text.front());
  std::size_t   length = 0;
  std::uint32_t point  = 0;
  if (lead < 0x80) {
    return 1;
  }
  if (lead >= 0xC2 && lead <= 0xDF) {
    length = 2;
    point  = lead & 0x1FU;
  } else if (lead >= 0xE0 && lead <= 0xEF) {
    length = 3;
    point  = lead & 0x0FU;
  } else if (lead >= 0xF0 && lead <= 0xF4) {
    length = 4;
    point  = lead & 0x07U;
  } else {
    return 0;
  }
  if (text.size() < length) {
    return 0;
  }
  for (std::size_t k = 1; k < length; ++k) {
    auto const next = static_cast<unsigned char>(text[k]);
    if ((next & 0xC0U) != 0x80U) {
      return 0;
    }
    point = (point << 6U) | (next & 0x3FU);
  }
  if ((length == 3 && point < 0x800) || (length == 4 && (point < 0x10000 || point > 0x10FFFF)) ||
      (point >= 0xD800 && point <= 0xDFFF)) {
    return 0;
  }
  return length;
}

[[nodiscard]] auto utf8_valid(std::string_view text) -> bool {
  while (!text.empty()) {
    auto const length = character_length(text);
    if (length == 0) {
      return false;
    }
    text.remove_prefix(length);
  }
  return true;
}

// A conservative branch name, as centurion.commit@1 takes one: git accepts more, and a leading '-' or an '@' has no place here.
[[nodiscard]] auto plain_branch(std::string_view name) -> bool {
  auto const alphanumeric = [](char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
  };
  if (name.empty() || name.size() > max_branch_bytes || !alphanumeric(name.front())) {
    return false;
  }
  auto const allowed = [&](char ch) { return alphanumeric(ch) || ch == '.' || ch == '_' || ch == '/' || ch == '-'; };
  if (!std::ranges::all_of(name, allowed)) {
    return false;
  }
  return !name.contains("..") && !name.contains("//") && !name.contains("/.") && !name.ends_with('/') && !name.ends_with('.') &&
         !name.ends_with(".lock");
}

// How many bytes the JSON writer spends on one byte of a string.
[[nodiscard]] auto escaped_size(char character) -> std::size_t {
  switch (character) {
  case '"':
  case '\\':
  case '\b':
  case '\f':
  case '\n':
  case '\r':
  case '\t':
    return 2;
  default:
    return static_cast<unsigned char>(character) < 0x20U ? 6 : 1;
  }
}

[[nodiscard]] auto hex40(std::string_view text) -> bool {
  return text.size() == 40 && std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

[[nodiscard]] auto status_text(char status) -> std::string {
  return std::string(1, status);
}

// One listed file as JSON.
[[nodiscard]] auto file_json(file_change const& file, bool cut) -> std::string {
  auto w = json::writer{};
  w.begin_object().key("path").value(file.path_);
  if (cut) {
    w.key("path_truncated").value(true);
  }
  w.key("status").value(status_text(file.status_));
  if (file.uncommitted_) {
    w.key("uncommitted").value(true);
  }
  w.key("added").value(file.added_).key("removed").value(file.removed_);
  auto text = w.end_object().finish();
  return text ? std::move(*text) : std::string{};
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
  if (limits_json.empty() || limits_json.size() > 8'192) {
    return fixed("limits are empty or too large");
  }
  auto const document = session_stdout::strict_object(limits_json);
  if (!document) {
    return fixed("limits are not one JSON object with unique keys");
  }
  auto const root   = document->root();
  auto const object = root.get_object();
  if (!object) {
    return fixed("limits are not one JSON object with unique keys");
  }
  for (auto const entry : *object) {
    if (entry.key_ != "repository") {
      return fixed("limits must have exactly repository");
    }
  }
  auto const repository = root.at_key("repository").and_then([](json::value v) { return v.get<std::string_view>(); });
  if (!repository) {
    return fixed("limits must have exactly repository");
  }
  auto path = agent_contract::repository_path(*repository);
  if (!path) {
    return std::unexpected{std::move(path.error())};
  }
  return limits{std::move(*path)};
}

auto validate_input(std::string_view input_json) -> std::expected<call_input, std::string> {
  if (input_json.empty() || input_json.size() > 1'024) {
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
  auto has_branch = false;
  auto has_key    = false;
  for (auto const entry : *object) {
    if (entry.key_ == "branch") {
      has_branch = true;
    } else if (entry.key_ == "key") {
      has_key = true;
    } else if (entry.key_ != "label") {
      return fixed("the input must have a label and a key, or a label and a branch");
    }
  }
  if (has_branch == has_key) {
    return fixed("the input must have a label and either a key or a branch");
  }
  auto const label = root.at_key("label").and_then([](json::value v) { return v.get<std::string_view>(); });
  if (!label || label->size() > max_label_bytes ||
      std::ranges::any_of(*label, [](char ch) { return static_cast<unsigned char>(ch) < 0x20 || ch == 0x7F; }) ||
      !utf8_valid(*label)) {
    return fixed("label must be a UTF-8 string of at most 128 bytes without control characters");
  }
  auto call = call_input{.label_ = std::string{*label}, .key_ = std::nullopt, .branch_ = std::nullopt};
  if (has_branch) {
    auto const branch = root.at_key("branch").and_then([](json::value v) { return v.get<std::string_view>(); });
    if (!branch || !plain_branch(*branch)) {
      return fixed("branch must be a plain branch name of at most 128 characters");
    }
    call.branch_ = std::string{*branch};
  } else {
    auto const key   = root.at_key("key").and_then([](json::value v) { return v.get<std::string_view>(); });
    auto const plain = [](char ch) {
      return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' ||
             ch == '-';
    };
    if (!key || key->empty() || key->size() > max_key_bytes || !std::ranges::all_of(*key, plain)) {
      return fixed("key must be 1 to 64 characters of letters, digits and '.', '_' and '-'");
    }
    call.key_ = std::string{*key};
  }
  return call;
}

auto sanitize_utf8(std::string_view text) -> std::string {
  auto out = std::string{};
  out.reserve(text.size());
  while (!text.empty()) {
    auto const length = character_length(text);
    if (length == 0) {
      out.append("\xEF\xBF\xBD");
      text.remove_prefix(1);
    } else {
      out.append(text.substr(0, length));
      text.remove_prefix(length);
    }
  }
  return out;
}

auto cut_length(std::string_view text, std::size_t most) -> std::size_t {
  if (text.size() <= most) {
    return text.size();
  }
  auto length = most;
  // A continuation byte belongs to the character before it: back up to that character's first byte.
  while (length > 0 && (static_cast<unsigned char>(text[length]) & 0xC0U) == 0x80U) {
    --length;
  }
  return length;
}

auto encode(changes value) -> std::string {
  auto truncated = value.truncated_;

  // Files: at most 256, each path at most 1,024 bytes, the list within 32 KiB.
  if (value.files_.size() > max_files) {
    value.files_.resize(max_files);
    truncated = true;
  }
  auto cut     = std::vector<bool>(value.files_.size(), false);
  auto encoded = std::vector<std::string>{};
  auto listed  = std::size_t{2};
  auto kept    = std::size_t{0};
  for (auto& file : value.files_) {
    file.path_ = sanitize_utf8(file.path_);
    if (file.path_.size() > max_path_bytes) {
      file.path_.resize(cut_length(file.path_, max_path_bytes));
      cut[kept] = true;
      truncated = true;
    }
    auto text = file_json(file, cut[kept]);
    if (text.empty() || listed + text.size() + 1 > max_files_bytes) {
      truncated = true;
      break;
    }
    listed += text.size() + 1;
    encoded.push_back(std::move(text));
    ++kept;
  }
  if (kept < value.files_.size()) {
    truncated = true;
  }

  // The diff: at most 32 KiB, and what is left of the whole bound after the rest of the result.
  auto diff = sanitize_utf8(value.diff_);
  if (diff.size() > max_diff_bytes) {
    diff.resize(cut_length(diff, max_diff_bytes));
    truncated = true;
  }
  constexpr auto fixed_part = std::size_t{256}; // keys, both commits, the flag and the braces, with room to spare
  auto const     room       = max_result_bytes > fixed_part + listed ? max_result_bytes - fixed_part - listed : std::size_t{0};
  auto           spent      = std::size_t{0};
  auto           fits       = std::size_t{0};
  for (; fits < diff.size(); ++fits) {
    spent += escaped_size(diff[fits]);
    if (spent > room) {
      break;
    }
  }
  if (fits < diff.size()) {
    diff.resize(cut_length(diff, fits));
    truncated = true;
  }

  auto w = json::writer{};
  w.begin_object().key("base_commit").value(value.base_commit_).key("head").value(value.head_).key("files").begin_array();
  for (auto const& text : encoded) {
    auto const parsed = json::document::parse(text);
    if (parsed) {
      w.value(parsed->root());
    }
  }
  w.end_array().key("diff").value(diff).key("truncated").value(truncated).end_object();
  auto text = w.finish();
  if (!text || text->size() > max_result_bytes) {
    return git_failed_json();
  }
  return std::move(*text);
}

auto no_worktree_json() -> std::string {
  return R"({"error":"no_worktree"})";
}

auto git_failed_json() -> std::string {
  return R"({"error":"git_failed"})";
}

namespace {

using environment = std::vector<std::pair<std::string, std::string>>;

constexpr auto fixed_path = std::string_view{"/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin:/usr/local/bin"};

struct output {
  int         code_{};
  std::string out_;
  bool        cut_{false}; // more than the limit was written; the rest was dropped and git was stopped
};

// Runs one git command to completion with its stdout captured up to @p limit bytes, stdin and stderr on /dev/null and an
// explicit environment. It stops at @p where's token or deadline, or after 60 s, and kills the child then.
auto capture(request const& where, std::vector<std::string> const& argv, environment const& env, std::size_t limit)
    -> std::optional<output> {
  int pipes[2];
  if (::pipe(pipes) != 0) {
    return std::nullopt;
  }
  for (auto const fd : pipes) {
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
  }
  auto actions = posix_spawn_file_actions_t{};
  ::posix_spawn_file_actions_init(&actions);
  ::posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
  ::posix_spawn_file_actions_adddup2(&actions, pipes[1], 1);
  ::posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
  auto args = std::vector<char*>{};
  for (auto const& arg : argv) {
    args.push_back(const_cast<char*>(arg.c_str()));
  }
  args.push_back(nullptr);
  auto strings = std::vector<std::string>{};
  for (auto const& [key, value] : env) {
    strings.push_back(key + "=" + value);
  }
  auto vars = std::vector<char*>{};
  for (auto& entry : strings) {
    vars.push_back(entry.data());
  }
  vars.push_back(nullptr);
  auto       pid     = pid_t{};
  auto const started = ::posix_spawn(&pid, argv.front().c_str(), &actions, nullptr, args.data(), vars.data()) == 0;
  ::posix_spawn_file_actions_destroy(&actions);
  ::close(pipes[1]);
  if (!started) {
    ::close(pipes[0]);
    return std::nullopt;
  }
  auto       text     = std::string{};
  auto       healthy  = true;
  auto       cut      = false;
  auto const deadline = std::min(std::chrono::steady_clock::now() + 60s, where.deadline_);
  while (healthy) {
    if (where.stop_.stop_requested() || std::chrono::steady_clock::now() >= deadline) {
      healthy = false;
      break;
    }
    auto       poll  = pollfd{.fd = pipes[0], .events = POLLIN, .revents = 0};
    auto const ready = ::poll(&poll, 1, 100);
    if (ready < 0 && errno == EINTR) {
      continue;
    }
    if (ready < 0) {
      healthy = false;
      break;
    }
    if (ready == 0) {
      continue;
    }
    char       buffer[4096];
    auto const count = ::read(pipes[0], buffer, sizeof buffer);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      break;
    }
    text.append(buffer, static_cast<std::size_t>(count));
    if (text.size() > limit) {
      text.resize(limit);
      cut = true;
      break;
    }
  }
  ::close(pipes[0]);
  if (!healthy || cut) {
    ::kill(pid, SIGKILL);
  }
  auto status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  if (!healthy) {
    return std::nullopt;
  }
  if (cut) {
    return output{0, std::move(text), true};
  }
  if (!WIFEXITED(status)) {
    return std::nullopt;
  }
  return output{WEXITSTATUS(status), std::move(text), false};
}

// A private directory for the temporary index and objects, removed with the snapshot.
class scratch_directory {
  std::filesystem::path _path;

public:
  scratch_directory() {
    auto const* named = std::getenv("TMPDIR");
    auto        base  = std::filesystem::path{named && *named ? named : "/tmp"};
    if (!base.is_absolute()) {
      base = "/tmp";
    }
    auto pattern = (base / "centurion-changes-XXXXXX").string();
    if (::mkdtemp(pattern.data()) != nullptr) {
      _path = pattern;
    }
  }
  scratch_directory(scratch_directory const&)                    = delete;
  auto operator=(scratch_directory const&) -> scratch_directory& = delete;
  ~scratch_directory() {
    if (!_path.empty()) {
      auto error = std::error_code{};
      std::filesystem::remove_all(_path, error);
    }
  }
  [[nodiscard]] auto path() const -> std::filesystem::path const& {
    return _path;
  }
};

auto trimmed(std::string text) -> std::string {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
    text.pop_back();
  }
  return text;
}

auto real(std::string_view path) -> std::optional<std::filesystem::path> {
  auto error = std::error_code{};
  auto out   = std::filesystem::canonical(std::filesystem::path{path}, error);
  if (error) {
    return std::nullopt;
  }
  return out;
}

// The NUL-separated fields of @p text. A trailing NUL ends the last field.
auto fields(std::string_view text) -> std::vector<std::string_view> {
  auto out = std::vector<std::string_view>{};
  while (!text.empty()) {
    auto const end = text.find('\0');
    out.push_back(text.substr(0, end));
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
  }
  return out;
}

struct reader {
  request const&           where_;
  std::filesystem::path    git_;
  environment              plain_;   // no private index: the worktree's own, read-only
  environment              private_; // the private index and object directory
  std::vector<std::string> prefix_;
  /// When set, every command runs under it: it reads the worktree and the repository's git directory, and writes only
  /// the snapshot's own scratch directory. A worktree that a process of an agent call still writes cannot then make git
  /// read a file outside it by a link swapped in between git's two looks at a path.
  std::optional<git_sandbox::confinement> confine_{};

  reader(request const& where, std::filesystem::path git) : where_(where), git_(std::move(git)) {
  }

  [[nodiscard]] auto run(std::vector<std::string> arguments, environment const& env, std::size_t limit = 1'048'576) const
      -> std::optional<output> {
    auto argv = std::vector<std::string>{git_.string()};
    argv.insert(argv.end(), prefix_.begin(), prefix_.end());
    argv.insert(argv.end(), std::make_move_iterator(arguments.begin()), std::make_move_iterator(arguments.end()));
    if (confine_) {
      auto wrapped = git_sandbox::command(std::move(argv), *confine_);
      if (!wrapped) {
        return std::nullopt;
      }
      return capture(where_, *wrapped, env, limit);
    }
    return capture(where_, argv, env, limit);
  }
};

// The read-only git of a reader: an explicit environment with a private HOME and hooks, the file-system monitor, external
// diff and the user's attributes off, no transport allowed and no object fetched from a promisor remote. Its repository is
// @p admin, the directory the granted repository keeps for the worktree, and its work tree is @p worktree: git never looks
// at the worktree's own `.git`, which a process of a call can rewrite.
auto make_tool(request const& where, std::filesystem::path const& home, std::filesystem::path const& admin,
               std::filesystem::path const& worktree) -> reader {
  auto tool    = reader{where, where.git_.empty() ? std::filesystem::path{"/usr/bin/git"} : where.git_};
  tool.plain_  = {{"PATH", std::string{fixed_path}},
                  {"HOME", home.string()},
                  {"LANG", "C"},
                  {"LC_ALL", "C"},
                  {"GIT_CONFIG_GLOBAL", "/dev/null"},
                  {"GIT_CONFIG_NOSYSTEM", "1"},
                  {"GIT_ATTR_NOSYSTEM", "1"},
                  {"GIT_OPTIONAL_LOCKS", "0"},
                  {"GIT_TERMINAL_PROMPT", "0"},
                  {"GIT_NO_LAZY_FETCH", "1"}};
  tool.prefix_ = {"--no-optional-locks",
                  "-c",
                  "protocol.allow=never",
                  "-c",
                  "core.hooksPath=/dev/null",
                  "-c",
                  "core.fsmonitor=false",
                  "-c",
                  "core.attributesFile=/dev/null",
                  "-c",
                  "core.excludesFile=/dev/null",
                  "-c",
                  "core.untrackedCache=false",
                  "-c",
                  "diff.external=",
                  "-c",
                  "diff.noprefix=false",
                  "-c",
                  "diff.mnemonicPrefix=false",
                  "-c",
                  "color.ui=false",
                  "-C",
                  worktree.string()};
  tool.prefix_.push_back("--git-dir=" + admin.string());
  tool.prefix_.push_back("--work-tree=" + worktree.string());
  return tool;
}

// The directory the granted repository keeps for the worktree at @p tree, found in the repository's own records (the
// `gitdir` file of each entry under `<common>/worktrees/`), never through the worktree's `.git`. None when the repository
// has no record of that worktree.
auto worktree_admin(std::filesystem::path const& common, std::filesystem::path const& tree)
    -> std::optional<std::filesystem::path> {
  auto error = std::error_code{};
  for (auto entry = std::filesystem::directory_iterator{common / "worktrees", error};
       !error && entry != std::filesystem::end(entry); entry.increment(error)) {
    auto in   = std::ifstream{entry->path() / "gitdir"};
    auto line = std::string{};
    if (!std::getline(in, line)) {
      continue;
    }
    auto const link = std::filesystem::path{line};
    if (link.filename() == ".git" && real(link.parent_path().string()) == tree) {
      return entry->path();
    }
  }
  return std::nullopt;
}

// Where the granted repository keeps the work tree at @p where's worktree.
struct located {
  std::filesystem::path worktree_; ///< The worktree's real path.
  std::filesystem::path common_;   ///< The repository's common git directory.
  std::filesystem::path admin_;    ///< The directory the repository keeps for the worktree.
};

// The repository is the granted one's, asked of it, and the worktree is found in the records the repository keeps of its
// worktrees; the worktree's `.git` is never read. None when the repository has no record of the worktree.
auto locate(request const& where, std::filesystem::path const& home) -> std::optional<located> {
  // git reads an empty `-C` as the current directory, so a request with no repository must not reach it.
  if (!where.repository_.is_absolute()) {
    return std::nullopt;
  }
  auto const worktree = real(where.worktree_.string());
  if (!worktree) {
    return std::nullopt;
  }
  auto asked     = reader{where, where.git_.empty() ? std::filesystem::path{"/usr/bin/git"} : where.git_};
  asked.prefix_  = {"--no-optional-locks", "-c", "core.fsmonitor=false"};
  auto const out = asked.run({"-C", where.repository_.string(), "rev-parse", "--path-format=absolute", "--git-common-dir"},
                             {{"PATH", std::string{fixed_path}},
                              {"HOME", home.string()},
                              {"GIT_CONFIG_GLOBAL", "/dev/null"},
                              {"GIT_CONFIG_NOSYSTEM", "1"},
                              {"GIT_OPTIONAL_LOCKS", "0"},
                              {"GIT_TERMINAL_PROMPT", "0"}});
  if (!out || out->code_ != 0) {
    return std::nullopt;
  }
  auto const common = real(trimmed(out->out_));
  auto       admin  = common ? worktree_admin(*common, *worktree) : std::nullopt;
  if (!admin) {
    return std::nullopt;
  }
  return located{*worktree, *common, std::move(*admin)};
}

} // namespace

auto snapshot(request const& where) -> std::string {
  try {
    auto       error  = std::error_code{};
    auto const status = std::filesystem::symlink_status(where.worktree_, error);
    if (error || !std::filesystem::exists(status)) {
      return no_worktree_json();
    }
    // Only a real directory that is itself the top of a work tree: never a link that could point elsewhere.
    if (!std::filesystem::is_directory(status) || std::filesystem::is_symlink(status)) {
      return git_failed_json();
    }
    if (!where.git_.empty() && !where.git_.is_absolute()) {
      return git_failed_json();
    }
    auto const scratch = scratch_directory{};
    if (scratch.path().empty()) {
      return git_failed_json();
    }
    auto objects_dir = scratch.path() / "objects";
    std::filesystem::create_directories(objects_dir, error);
    if (error) {
      return git_failed_json();
    }
    auto const home = scratch.path() / "home";
    std::filesystem::create_directories(home, error);
    if (error) {
      return git_failed_json();
    }

    auto const place = locate(where, home);
    if (!place) {
      return git_failed_json();
    }
    auto const& worktree = place->worktree_;
    auto const& common   = place->common_;
    auto        tool     = make_tool(where, home, place->admin_, worktree);
    // From here on git is confined: the worktree and the git directory to read, the scratch directory to write.
    tool.confine_   = git_sandbox::confinement{.read_ = {worktree, common}, .write_ = {scratch.path()}, .files_ = {}};
    auto const head = tool.run({"rev-parse", "HEAD"}, tool.plain_);
    if (!head || head->code_ != 0 || !hex40(trimmed(head->out_))) {
      return git_failed_json();
    }
    auto value  = changes{};
    value.head_ = trimmed(head->out_);
    // The worktree began at the oldest entry of HEAD's reflog; a reflog that is missing or cut leaves HEAD as the base.
    value.base_commit_ = value.head_;
    if (auto const log = tool.run({"reflog", "show", "--format=%H", "HEAD"}, tool.plain_, 65'536);
        log && log->code_ == 0 && !log->cut_) {
      auto const text = trimmed(log->out_);
      auto const last = text.rfind('\n');
      auto const base = last == std::string::npos ? text : text.substr(last + 1);
      if (hex40(base)) {
        value.base_commit_ = base;
      }
    }

    // The private index and object store: the diff is built here, so the worktree's index and the repository's objects
    // are only read. The repository's own objects are reachable as an alternate.
    auto const shared_objects = (common / "objects").string();
    if (shared_objects.find(':') != std::string::npos) {
      return git_failed_json();
    }
    tool.private_ = tool.plain_;
    tool.private_.emplace_back("GIT_INDEX_FILE", (scratch.path() / "index").string());
    tool.private_.emplace_back("GIT_OBJECT_DIRECTORY", objects_dir.string());
    tool.private_.emplace_back("GIT_ALTERNATE_OBJECT_DIRECTORIES", shared_objects);

    auto const base = value.base_commit_;
    auto const done = [](std::optional<output> const& ran) { return ran && ran->code_ == 0; };
    if (!done(tool.run({"read-tree", base}, tool.private_)) || !done(tool.run({"add", "-A"}, tool.private_))) {
      return git_failed_json();
    }
    constexpr auto diff_flags =
        std::array<std::string_view, 5>{"--cached", "--no-ext-diff", "--no-textconv", "--no-renames", "--no-color"};
    auto listing = [&](std::string_view format) {
      auto arguments = std::vector<std::string>{"diff"};
      for (auto const flag : diff_flags) {
        arguments.emplace_back(flag);
      }
      arguments.emplace_back(format);
      arguments.emplace_back("-z");
      arguments.emplace_back(base);
      arguments.emplace_back("--");
      return tool.run(std::move(arguments), tool.private_);
    };
    auto const names   = listing("--name-status");
    auto const numbers = listing("--numstat");
    auto const others  = tool.run({"ls-files", "--others", "--exclude-standard", "-z"}, tool.plain_);
    // The paths where the worktree differs from HEAD: work no commit holds yet.
    auto const pending =
        tool.run({"diff", "--cached", "--no-ext-diff", "--no-textconv", "--no-renames", "--name-only", "-z", value.head_, "--"},
                 tool.private_);
    if (!done(names) || !done(numbers) || !done(others) || !done(pending)) {
      return git_failed_json();
    }
    value.truncated_ = names->cut_ || numbers->cut_ || others->cut_ || pending->cut_;
    auto uncommitted = std::set<std::string, std::less<>>{};
    for (auto const path : fields(pending->out_)) {
      uncommitted.emplace(path);
    }

    auto untracked = std::set<std::string, std::less<>>{};
    for (auto const path : fields(others->out_)) {
      untracked.emplace(path);
    }
    auto counts = std::map<std::string, std::pair<std::uint64_t, std::uint64_t>, std::less<>>{};
    for (auto const record : fields(numbers->out_)) {
      auto const first  = record.find('\t');
      auto const second = first == std::string_view::npos ? std::string_view::npos : record.find('\t', first + 1);
      if (second == std::string_view::npos) {
        continue;
      }
      auto added   = std::uint64_t{};
      auto removed = std::uint64_t{};
      // A binary file prints `-` for both counts; they stay 0.
      static_cast<void>(std::from_chars(record.data(), record.data() + first, added));
      static_cast<void>(std::from_chars(record.data() + first + 1, record.data() + second, removed));
      counts[std::string{record.substr(second + 1)}] = {added, removed};
    }
    auto const names_list = fields(names->out_);
    for (std::size_t index = 0; index + 1 < names_list.size(); index += 2) {
      auto const letter = names_list[index];
      auto const path   = std::string{names_list[index + 1]};
      if (letter.size() != 1 || std::string_view{"AMDT"}.find(letter.front()) == std::string_view::npos) {
        return git_failed_json();
      }
      auto file         = file_change{};
      file.path_        = path;
      file.status_      = letter.front() == 'A' && untracked.contains(path) ? '?' : letter.front();
      file.uncommitted_ = uncommitted.contains(path);
      if (auto const found_counts = counts.find(path); found_counts != counts.end()) {
        file.added_   = found_counts->second.first;
        file.removed_ = found_counts->second.second;
      }
      value.files_.push_back(std::move(file));
    }

    if (!value.files_.empty()) {
      auto arguments = std::vector<std::string>{"diff"};
      for (auto const flag : diff_flags) {
        arguments.emplace_back(flag);
      }
      arguments.insert(arguments.end(), {"--src-prefix=a/", "--dst-prefix=b/", base, "--"});
      // Read a little past the cap so a cut shows as one. Invalid bytes grow when they are replaced, so the cap is
      // applied again after.
      auto const patch = tool.run(std::move(arguments), tool.private_, max_diff_bytes + 64);
      if (!done(patch)) {
        return git_failed_json();
      }
      value.diff_      = patch->out_;
      value.truncated_ = value.truncated_ || patch->cut_;
    }
    return encode(std::move(value));
  } catch (...) {
    return git_failed_json();
  }
}
/// @endcond

auto read_git(request const& where, std::vector<std::string> arguments, std::size_t limit) -> std::optional<git_output> {
  try {
    if (!where.git_.empty() && !where.git_.is_absolute()) {
      return std::nullopt;
    }
    auto const scratch = scratch_directory{};
    if (scratch.path().empty()) {
      return std::nullopt;
    }
    auto       error = std::error_code{};
    auto const home  = scratch.path() / "home";
    std::filesystem::create_directories(home, error);
    if (error) {
      return std::nullopt;
    }
    // The repository is the granted one's, asked of it, and git runs confined as the snapshot's does: it reads the
    // worktree and the repository, and writes only its scratch directory. A root with no granted repository, or one that
    // does not record the worktree, is refused.
    auto const place = locate(where, home);
    if (!place) {
      return std::nullopt;
    }
    auto tool = make_tool(where, home, place->admin_, place->worktree_);
    tool.confine_ =
        git_sandbox::confinement{.read_ = {place->worktree_, place->common_}, .write_ = {scratch.path()}, .files_ = {}};
    auto ran = tool.run(std::move(arguments), tool.plain_, limit);
    if (!ran) {
      return std::nullopt;
    }
    return git_output{.code_ = ran->code_, .out_ = std::move(ran->out_), .cut_ = ran->cut_};
  } catch (...) {
    return std::nullopt;
  }
}

auto branch_exists(request const& where, std::string_view branch) -> std::string {
  try {
    if (!plain_branch(branch) || (!where.git_.empty() && !where.git_.is_absolute())) {
      return git_failed_json();
    }
    auto const repository = real(where.repository_.string());
    if (!repository) {
      return git_failed_json();
    }
    auto const git = where.git_.empty() ? std::filesystem::path{"/usr/bin/git"} : where.git_;
    // Only the refs are read, in the repository itself: no worktree, no hook, no configuration of the user's.
    auto const env  = environment{{"PATH", std::string{fixed_path}},
                                  {"HOME", "/nonexistent"},
                                  {"LANG", "C"},
                                  {"LC_ALL", "C"},
                                  {"GIT_CONFIG_GLOBAL", "/dev/null"},
                                  {"GIT_CONFIG_NOSYSTEM", "1"},
                                  {"GIT_OPTIONAL_LOCKS", "0"},
                                  {"GIT_TERMINAL_PROMPT", "0"}};
    auto const argv = std::vector<std::string>{git.string(),
                                               "--no-optional-locks",
                                               "-c",
                                               "core.hooksPath=/dev/null",
                                               "-c",
                                               "core.fsmonitor=false",
                                               "-C",
                                               repository->string(),
                                               "for-each-ref",
                                               "--format=%(refname)",
                                               "refs/heads/" + std::string{branch}};
    // The pattern also matches the branches below a name of the same path (feat matches feat/chain), so the answer is the exact
    // line.
    auto const found = capture(where, argv, env, 65'536);
    if (!found || found->cut_ || found->code_ != 0) {
      return git_failed_json();
    }
    auto const wanted = "refs/heads/" + std::string{branch};
    for (auto const line : std::views::split(std::string_view{found->out_}, '\n')) {
      if (std::string_view{line.begin(), line.end()} == wanted) {
        return R"({"branch_exists":true})";
      }
    }
    return R"({"branch_exists":false})";
  } catch (...) {
    return git_failed_json();
  }
}

auto blob_id(request const& where, std::string_view bytes) -> std::optional<std::string> {
  try {
    auto       error  = std::error_code{};
    auto const status = std::filesystem::symlink_status(where.worktree_, error);
    if (error || !std::filesystem::is_directory(status) || std::filesystem::is_symlink(status)) {
      return std::nullopt;
    }
    if (!where.git_.empty() && !where.git_.is_absolute()) {
      return std::nullopt;
    }
    auto const scratch = scratch_directory{};
    if (scratch.path().empty()) {
      return std::nullopt;
    }
    auto const home = scratch.path() / "home";
    std::filesystem::create_directories(home, error);
    if (error) {
      return std::nullopt;
    }
    auto const place = locate(where, home);
    if (!place) {
      return std::nullopt;
    }
    auto tool = make_tool(where, home, place->admin_, place->worktree_);
    // Confined like every other git of the host: it reads the worktree, the git directory and the private file below, and
    // writes nothing.
    tool.confine_ =
        git_sandbox::confinement{.read_ = {place->worktree_, place->common_, scratch.path()}, .write_ = {}, .files_ = {}};
    // The bytes go to a private file, hashed as they are: no filter, no end-of-line conversion. git hashes in the
    // repository's own object format, so the id is the one the spec commit holds. Nothing is written to the repository.
    auto const file = scratch.path() / "blob";
    {
      auto out = std::ofstream{file, std::ios::binary};
      out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
      if (!out.good()) {
        return std::nullopt;
      }
    }
    auto const hashed = tool.run({"hash-object", "--no-filters", "--", file.string()}, tool.plain_, 1'024);
    if (!hashed || hashed->code_ != 0 || hashed->cut_) {
      return std::nullopt;
    }
    auto       id        = trimmed(hashed->out_);
    auto const lower_hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); };
    if (!(id.size() == 40 || id.size() == 64) || !std::ranges::all_of(id, lower_hex)) {
      return std::nullopt;
    }
    return id;
  } catch (...) {
    return std::nullopt;
  }
}

} // namespace centurion::capabilities::workspace_changes
