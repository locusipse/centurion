/// @file
/// @brief The `git.publish` capability: prepares a publication and, after a person's approval, publishes it.
module;

#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

module centurion.capabilities.git_publish;

import std;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.store;
import centurion.supervisor;

namespace centurion::capabilities::git_publish {
namespace {

// The two variables that keep git and gh from asking a person anything; they are the names those programs read.
constexpr auto git_no_terminal_questions = std::string_view{"GIT_TERMINAL_PROMPT"};
constexpr auto gh_no_questions           = std::string_view{"GH_PROMPT_DISABLED"};

namespace cap   = engine::capability;
namespace json  = engine::json;
namespace async = engine::async;
namespace store = centurion::store;
namespace sup   = centurion::supervisor;
using namespace std::chrono_literals;

constexpr auto input_schema = std::string_view{
    R"({"type":"object","required":["operation"],"oneOf":[{"required":["operation","branch","title","body","step_key"],"additionalProperties":false,"properties":{"operation":{"const":"prepare"},"branch":{"type":"string","minLength":1,"maxLength":128},"title":{"type":"string","minLength":1,"maxLength":256},"body":{"type":"string","maxLength":16384},"step_key":{"type":"string","minLength":1,"maxLength":160,"pattern":"^[A-Za-z0-9._/-]+$"}}},{"required":["operation","publication_id","gate_key"],"additionalProperties":false,"properties":{"operation":{"const":"publish"},"publication_id":{"type":"string","pattern":"^[0-9a-f]{64}$"},"gate_key":{"type":"string","minLength":1,"maxLength":64}}}]})"};
constexpr auto result_schema = std::string_view{
    R"({"type":"object","additionalProperties":false,"required":["publication_id"],"properties":{"publication_id":{"type":"string","pattern":"^[0-9a-f]{64}$"},"block":{"type":"string","maxLength":30000},"head":{"type":"string","pattern":"^[0-9a-f]{40,64}$"},"pr_number":{"type":"integer","minimum":1},"node_id":{"type":"string"},"url":{"type":"string"},"branch":{"type":"string"},"outcome":{"enum":["opened","adopted","recorded"]}},"oneOf":[{"required":["block","head"]},{"required":["pr_number","node_id","url","head","branch","outcome"]}]})"};
constexpr auto limits_schema = std::string_view{
    R"({"type":"object","additionalProperties":false,"required":["repository","remote_url","github","base","branch_prefix","draft","git","gh","max_title_bytes","max_body_bytes"],"properties":{"repository":{"type":"string","maxLength":4096},"remote_url":{"type":"string","maxLength":512},"github":{"type":"object","additionalProperties":false,"required":["owner","name"],"properties":{"owner":{"type":"string","maxLength":100},"name":{"type":"string","maxLength":100}}},"base":{"type":"string","maxLength":128},"branch_prefix":{"type":"string","maxLength":64},"draft":{"const":true},"git":{"type":"string","maxLength":4096},"gh":{"type":"string","maxLength":4096},"max_title_bytes":{"type":"integer","minimum":1,"maximum":256},"max_body_bytes":{"type":"integer","minimum":1,"maximum":16384}}})"};

constexpr auto max_block_bytes  = store::max_publication_block_bytes;
constexpr auto max_output_bytes = std::size_t{1U << 20U};
constexpr auto command_deadline = 120s;
constexpr auto command_grace    = 2s;

/// A refusal, with the code a workflow sees.
struct refusal {
  std::string code_;
  std::string message_;
  bool        retryable_{false};
};

template <class T> using outcome_of = std::expected<T, refusal>;

auto refuse(std::string code, std::string message, bool retryable = false) -> std::unexpected<refusal> {
  return std::unexpected(refusal{std::move(code), std::move(message), retryable});
}

auto to_outcome(refusal const& problem) -> cap::call_outcome {
  return centurion::capability::refuse(problem.code_, problem.message_, problem.retryable_);
}

// ---------------------------------------------------------------------------
// Text

auto lowercase_hex(std::string_view text, std::size_t from, std::size_t to) -> bool {
  return text.size() >= from && text.size() <= to &&
         std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

auto alphanumeric(char c) -> bool {
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

/// One well-formed UTF-8 character at the start of @p text: its code point and its length, or none.
auto decode(std::string_view text) -> std::optional<std::pair<char32_t, std::size_t>> {
  if (text.empty()) {
    return std::nullopt;
  }
  auto const    lead   = static_cast<unsigned char>(text.front());
  std::size_t   length = 0;
  std::uint32_t point  = 0;
  if (lead < 0x80) {
    return std::pair{static_cast<char32_t>(lead), std::size_t{1}};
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
    return std::nullopt;
  }
  if (text.size() < length) {
    return std::nullopt;
  }
  for (std::size_t k = 1; k < length; ++k) {
    auto const next = static_cast<unsigned char>(text[k]);
    if ((next & 0xC0U) != 0x80U) {
      return std::nullopt;
    }
    point = (point << 6U) | (next & 0x3FU);
  }
  if ((length == 3 && point < 0x800) || (length == 4 && (point < 0x10000 || point > 0x10FFFF)) ||
      (point >= 0xD800 && point <= 0xDFFF)) {
    return std::nullopt;
  }
  return std::pair{static_cast<char32_t>(point), length};
}

auto bidi_control(char32_t point) -> bool {
  return point == 0x061C || point == 0x200E || point == 0x200F || (point >= 0x202A && point <= 0x202E) ||
         (point >= 0x2066 && point <= 0x2069);
}

/// A plain branch name: a letter or digit first, then letters, digits and `._/-`.
auto plain_branch(std::string_view name) -> bool {
  if (name.empty() || name.size() > 128 || !alphanumeric(name.front())) {
    return false;
  }
  auto const allowed = [](char c) { return alphanumeric(c) || c == '.' || c == '_' || c == '/' || c == '-'; };
  return std::ranges::all_of(name, allowed) && !name.contains("..") && !name.contains("//") && !name.contains("/.") &&
         !name.ends_with('/') && !name.ends_with('.') && !name.ends_with(".lock");
}

auto account_name(std::string_view name) -> bool {
  auto const allowed = [](char c) { return alphanumeric(c) || c == '.' || c == '_' || c == '-'; };
  return !name.empty() && name.size() <= 100 && std::ranges::all_of(name, allowed);
}

auto absolute_path(std::string_view text) -> bool {
  if (text.empty() || text.size() > 4096 || !text.starts_with('/') || text.contains('\0')) {
    return false;
  }
  auto const path = std::filesystem::path{std::string{text}};
  return path.lexically_normal() == path && !text.ends_with('/') && std::ranges::none_of(text, [](char c) {
           return static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) == 0x7f;
         });
}

/// The address forms a granted remote may take for `owner/name`.
auto names_repository(std::string_view url, std::string_view owner, std::string_view name) -> bool {
  for (auto const* prefix : {"git@github.com:", "https://github.com/", "ssh://git@github.com/"}) {
    auto const head = std::string_view{prefix};
    if (!url.starts_with(head)) {
      continue;
    }
    auto const rest  = url.substr(head.size());
    auto const plain = std::format("{}/{}", owner, name);
    return rest == plain || rest == std::format("{}.git", plain);
  }
  return false;
}

// ---------------------------------------------------------------------------
// The grant

auto fixed(std::string_view text) -> std::unexpected<std::string> {
  return std::unexpected{std::string{text}};
}

auto string_member(json::value const& object, std::string_view key) -> std::optional<std::string> {
  auto found = object.at_key(key).and_then([](json::value const& v) { return v.get<std::string>(); });
  return found ? std::optional<std::string>{std::move(*found)} : std::nullopt;
}

auto nested_string(json::value const& object, std::string_view outer, std::string_view inner) -> std::optional<std::string> {
  auto const found = object.at_key(outer);
  return found ? string_member(*found, inner) : std::nullopt;
}

auto member_count(json::value const& value) -> std::optional<std::size_t> {
  auto const object = value.get_object();
  return object ? std::optional<std::size_t>{object->size()} : std::nullopt;
}

// ---------------------------------------------------------------------------
// Running a program

/// An open directory, closed when it goes.
class directory {
  int _fd{-1};

public:
  directory() = default;
  explicit directory(int fd) : _fd(fd) {
  }
  directory(directory const&)                    = delete;
  auto operator=(directory const&) -> directory& = delete;
  directory(directory&& other) noexcept : _fd(std::exchange(other._fd, -1)) {
  }
  auto operator=(directory&& other) noexcept -> directory& {
    if (this != &other) {
      if (_fd >= 0) {
        ::close(_fd);
      }
      _fd = std::exchange(other._fd, -1);
    }
    return *this;
  }
  ~directory() {
    if (_fd >= 0) {
      ::close(_fd);
    }
  }
  [[nodiscard]] auto get() const noexcept -> int {
    return _fd;
  }
};

/// A temporary directory, removed when it goes, with a bare repository in it that borrows the repository's objects.
class scratch {
  std::filesystem::path _root;
  directory             _cwd;

public:
  scratch()                                  = default;
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;
  scratch(scratch&& other) noexcept : _root(std::exchange(other._root, {})), _cwd(std::move(other._cwd)) {
  }
  auto operator=(scratch&&) -> scratch& = delete;
  ~scratch() {
    if (!_root.empty()) {
      auto ignored = std::error_code{};
      std::filesystem::remove_all(_root, ignored);
    }
  }

  /// Makes the directory under @p temporary.
  static auto make(std::string const& temporary) -> outcome_of<scratch> {
    auto pattern = (std::filesystem::path{temporary} / "centurion-publish-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr) {
      return refuse("repository_unreadable", "a temporary directory could not be made", true);
    }
    auto made     = scratch{};
    made._root    = pattern;
    auto const fd = ::open(pattern.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
      return refuse("repository_unreadable", "the temporary directory could not be opened", true);
    }
    made._cwd = directory{fd};
    return made;
  }

  [[nodiscard]] auto root() const -> std::filesystem::path const& {
    return _root;
  }
  [[nodiscard]] auto repository() const -> std::filesystem::path {
    return _root / "repo.git";
  }
  [[nodiscard]] auto cwd() const -> int {
    return _cwd.get();
  }
};

/// What one program wrote and how it ended.
struct ran {
  std::optional<int> status_;
  bool               timed_out_{false};
  bool               stopped_{false};
  bool               unconfirmed_{false};
  bool               truncated_{false};
  bool               lossy_{false};
  std::string        out_;
  std::string        err_;

  [[nodiscard]] auto succeeded() const -> bool {
    return status_ && *status_ == 0 && !timed_out_ && !stopped_ && !truncated_ && !lossy_;
  }
};

auto first_line(std::string_view text, std::size_t most = 160) -> std::string {
  auto const end  = text.find('\n');
  auto       line = text.substr(0, end == std::string_view::npos ? text.size() : end);
  if (line.size() > most) {
    line = line.substr(0, most);
    while (!line.empty() && (static_cast<unsigned char>(line.back()) & 0xC0U) == 0x80U) {
      line.remove_suffix(1);
    }
  }
  return std::string{line};
}

auto unauthenticated(std::string_view text) -> bool {
  for (auto const* sign : {"Permission denied", "Authentication failed", "could not read Username", "terminal prompts disabled",
                           "Host key verification failed", "gh auth login", "HTTP 401", "authentication required"}) {
    if (text.contains(sign)) {
      return true;
    }
  }
  return false;
}

/// The programs and the closed environment they get.
class tools {
  limits const&                                        _grant;
  std::stop_token                                      _stop;
  std::optional<std::chrono::steady_clock::time_point> _deadline;
  std::string                                          _path;
  std::string                                          _home;
  std::string                                          _temporary;
  std::string                                          _lang;
  std::string                                          _agent;

  auto environment(bool for_git) const -> std::vector<sup::environment_entry> {
    auto entries = std::vector<sup::environment_entry>{{.name_ = "HOME", .value_ = _home},
                                                       {.name_ = "PATH", .value_ = _path},
                                                       {.name_ = "LANG", .value_ = _lang},
                                                       {.name_ = "TMPDIR", .value_ = _temporary}};
    if (for_git) {
      if (!_agent.empty()) {
        entries.push_back({.name_ = "SSH_AUTH_SOCK", .value_ = _agent});
      }
      entries.push_back({.name_ = std::string{git_no_terminal_questions}, .value_ = "0"});
    } else {
      entries.push_back({.name_ = std::string{gh_no_questions}, .value_ = "1"});
      entries.push_back({.name_ = "GH_HOST", .value_ = "github.com"});
      entries.push_back({.name_ = "GH_NO_UPDATE_NOTIFIER", .value_ = "1"});
      entries.push_back({.name_ = "NO_COLOR", .value_ = "1"});
    }
    return entries;
  }

  auto run(std::string const& program, std::vector<std::string> arguments, int cwd, bool for_git,
           std::optional<std::string> input) const -> outcome_of<ran> {
    if (_stop.stop_requested()) {
      return refuse("cancelled", "the call was cancelled before it started");
    }
    auto wanted = std::chrono::milliseconds{command_deadline};
    if (_deadline) {
      auto const left = std::chrono::ceil<std::chrono::milliseconds>(*_deadline - std::chrono::steady_clock::now());
      if (left <= 0ms) {
        return refuse("deadline_over", "the attempt's own deadline has passed", true);
      }
      wanted = std::min(wanted, left);
    }
    auto argv = std::vector<std::string>{for_git ? "git" : "gh"};
    std::ranges::move(arguments, std::back_inserter(argv));
    auto finished = sup::run(sup::request{.executable_   = std::filesystem::path{program},
                                          .argv_         = std::move(argv),
                                          .cwd_          = cwd,
                                          .environment_  = environment(for_git),
                                          .stdin_        = std::move(input),
                                          .deadline_     = wanted,
                                          .grace_        = std::chrono::milliseconds{command_grace},
                                          .output_limit_ = max_output_bytes,
                                          .stop_         = _stop,
                                          .secrets_      = {}});
    if (!finished) {
      return refuse(finished.error().code_ == sup::error_code::spawn_failed ? "spawn_failed" : "supervisor_error",
                    for_git ? "git could not be run" : "gh could not be run");
    }
    return ran{.status_      = finished->exit_status_,
               .timed_out_   = finished->timed_out_,
               .stopped_     = finished->stopped_,
               .unconfirmed_ = finished->group_ == sup::confirmation::unconfirmed,
               .truncated_   = finished->stdout_.truncated_,
               .lossy_       = finished->stdout_.lossy_,
               .out_         = std::move(finished->stdout_.text_),
               .err_         = std::move(finished->stderr_.text_)};
  }

public:
  tools(limits const& grant, std::stop_token stop, std::optional<std::chrono::steady_clock::time_point> deadline)
      : _grant(grant), _stop(std::move(stop)), _deadline(deadline) {
    auto const from = [](char const* name, std::string_view fallback) {
      auto const* value = std::getenv(name);
      return value != nullptr && *value != '\0' ? std::string{value} : std::string{fallback};
    };
    _home              = from("HOME", "/var/empty");
    _temporary         = from("TMPDIR", "/tmp");
    _lang              = from("LANG", "C.UTF-8");
    _agent             = from("SSH_AUTH_SOCK", "");
    auto const git_dir = std::filesystem::path{_grant.git_}.parent_path().string();
    auto const gh_dir  = std::filesystem::path{_grant.gh_}.parent_path().string();
    _path = git_dir == gh_dir ? std::format("{}:/usr/bin:/bin", git_dir) : std::format("{}:{}:/usr/bin:/bin", git_dir, gh_dir);
  }

  [[nodiscard]] auto temporary() const -> std::string const& {
    return _temporary;
  }

  /// Runs `git` with the options that keep configuration from running code, in the directory @p cwd.
  [[nodiscard]] auto git(std::vector<std::string> arguments, int cwd) const -> outcome_of<ran> {
    auto full = std::vector<std::string>{"-c",
                                         "core.hooksPath=/dev/null",
                                         "-c",
                                         "core.fsmonitor=false",
                                         "-c",
                                         "core.quotePath=false",
                                         "-c",
                                         "protocol.ext.allow=never",
                                         "--no-replace-objects"};
    std::ranges::move(arguments, std::back_inserter(full));
    return run(_grant.git_, std::move(full), cwd, true, std::nullopt);
  }

  /// Runs `gh`.
  [[nodiscard]] auto gh(std::vector<std::string> arguments, int cwd, std::optional<std::string> input = std::nullopt) const
      -> outcome_of<ran> {
    return run(_grant.gh_, std::move(arguments), cwd, false, std::move(input));
  }
};

/// Turns a command that did not succeed into a refusal. @p code is what a failed exit means for the step.
auto failure_of(ran const& done, std::string_view code, bool retryable_exit = false) -> refusal {
  if (done.stopped_) {
    return refusal{"cancelled", "the call was cancelled while the command ran", false};
  }
  if (done.unconfirmed_) {
    return refusal{"termination_unconfirmed", "a process of the command's group was still alive after SIGKILL", false};
  }
  if (done.timed_out_) {
    return refusal{std::string{code}, "the command did not finish in time", true};
  }
  if (done.truncated_ || done.lossy_) {
    return refusal{std::string{code}, "the command's output was too long or not text", false};
  }
  if (unauthenticated(done.err_)) {
    return refusal{code.starts_with("gh") || code == "pull_request_lookup" ? "gh_unauthenticated" : "git_unauthenticated",
                   first_line(done.err_), false};
  }
  return refusal{std::string{code}, first_line(done.err_), retryable_exit};
}

// ---------------------------------------------------------------------------
// The store

auto open_for(options const& settings, bool write) -> outcome_of<std::shared_ptr<store::database>> {
  if (!settings.file_ || settings.identity_.empty()) {
    return refuse("store_unavailable", "the host names no store for publications");
  }
  if (write) {
    auto opened = store::open_writer(*settings.file_, settings.identity_);
    if (!opened) {
      switch (opened.error().code()) {
      case store::error_code::store_mismatch:
        return refuse("store_mismatch", std::string{opened.error().message()});
      case store::error_code::version_skew:
      case store::error_code::migration_required:
        return refuse("store_unavailable", std::string{opened.error().message()});
      default:
        return refuse("store_unavailable", std::string{opened.error().message()}, true);
      }
    }
    return std::make_shared<store::database>(std::move(*opened));
  }
  auto opened = store::open_reader(*settings.file_, settings.identity_);
  if (!opened) {
    return refuse("store_unavailable", std::string{opened.error().message()},
                  opened.error().code() != store::error_code::version_skew);
  }
  if (!*opened) {
    return refuse("store_unavailable", "the store has no record yet");
  }
  if (!(*opened)->warning_.empty()) {
    return refuse("store_mismatch", (*opened)->warning_);
  }
  return std::make_shared<store::database>(std::move((*opened)->connection_));
}

auto from_store(store::error const& problem) -> refusal {
  switch (problem.code()) {
  case store::error_code::store_mismatch:
    return refusal{"store_mismatch", std::string{problem.message()}, false};
  case store::error_code::invalid_input:
    return refusal{"invalid_input", std::string{problem.message()}, false};
  case store::error_code::record_conflict:
    return refusal{"store_conflict", std::string{problem.message()}, false};
  default:
    return refusal{"store_unavailable", std::string{problem.message()}, true};
  }
}

// ---------------------------------------------------------------------------
// Inputs and results

struct prepare_input {
  std::string branch_;
  std::string title_;
  std::string body_;
  std::string step_key_;
};

struct publish_input {
  std::string publication_id_;
  std::string gate_key_;
};

using operation = std::variant<prepare_input, publish_input>;

auto read_operation(json::value const& input) -> outcome_of<operation> {
  auto const object = input.get_object();
  if (!object) {
    return refuse("invalid_input", "the input must be an object");
  }
  auto const name = string_member(input, "operation");
  if (!name) {
    return refuse("invalid_input", "operation must be prepare or publish");
  }
  auto const only = [&](std::initializer_list<std::string_view> keys) {
    if (object->size() != keys.size()) {
      return false;
    }
    for (auto const member : *object) {
      if (!std::ranges::contains(keys, std::string_view{member.key_})) {
        return false;
      }
    }
    return true;
  };
  if (*name == "prepare") {
    if (!only({"operation", "branch", "title", "body", "step_key"})) {
      return refuse("invalid_input", "prepare takes exactly branch, title, body and step_key");
    }
    auto branch = string_member(input, "branch");
    auto title  = string_member(input, "title");
    auto body   = string_member(input, "body");
    auto key    = string_member(input, "step_key");
    if (!branch || !title || !body || !key) {
      return refuse("invalid_input", "branch, title, body and step_key must be strings");
    }
    return prepare_input{std::move(*branch), std::move(*title), std::move(*body), std::move(*key)};
  }
  if (*name == "publish") {
    if (!only({"operation", "publication_id", "gate_key"})) {
      return refuse("invalid_input", "publish takes exactly publication_id and gate_key");
    }
    auto id  = string_member(input, "publication_id");
    auto key = string_member(input, "gate_key");
    if (!id || !key) {
      return refuse("invalid_input", "publication_id and gate_key must be strings");
    }
    if (!lowercase_hex(*id, 64, 64)) {
      return refuse("invalid_input", "publication_id must be 64 lowercase hex digits");
    }
    if (auto valid = store::validate_gate_key(*key); !valid) {
      return refuse("invalid_input", std::string{valid.error().message()});
    }
    return publish_input{std::move(*id), std::move(*key)};
  }
  return refuse("invalid_input", "operation must be prepare or publish");
}

auto result_of(std::string const& text) -> cap::call_outcome {
  auto value    = json::document::parse(text);
  auto recorded = json::document::parse(text);
  if (!value || !recorded) {
    return centurion::capability::refuse("store_unavailable", "the result could not be encoded");
  }
  return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
}

auto pull_result_text(std::string_view publication_id, store::publication_result const& pull, std::string_view outcome)
    -> std::string {
  return json::writer{}
      .begin_object()
      .key("publication_id")
      .value(publication_id)
      .key("pr_number")
      .value(pull.pr_number_)
      .key("node_id")
      .value(std::string_view{pull.node_id_})
      .key("url")
      .value(std::string_view{pull.url_})
      .key("head")
      .value(std::string_view{pull.head_})
      .key("branch")
      .value(std::string_view{pull.branch_})
      .key("outcome")
      .value(outcome)
      .end_object()
      .finish()
      .value_or("");
}

// ---------------------------------------------------------------------------
// Git

auto trimmed(std::string_view text) -> std::string {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
    text.remove_suffix(1);
  }
  return std::string{text};
}

auto lines_of(std::string_view text) -> std::vector<std::string> {
  auto lines = std::vector<std::string>{};
  while (!text.empty()) {
    auto const end = text.find('\n');
    lines.emplace_back(text.substr(0, end));
    text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
  }
  return lines;
}

/// The repository's git directory, which must be a directory of its own.
auto git_directory(limits const& grant) -> outcome_of<std::string> {
  auto const dot_git = std::filesystem::path{grant.repository_} / ".git";
  auto       status  = std::error_code{};
  if (!std::filesystem::is_directory(dot_git, status) || status) {
    return refuse("repository_unreadable", "the granted repository has no git directory of its own");
  }
  return dot_git.string();
}

/// Makes the temporary bare repository whose objects are the repository's, with no template, hooks or remotes.
auto make_scratch(tools const& run, std::string const& git_dir, limits const& grant) -> outcome_of<scratch> {
  auto made = scratch::make(run.temporary());
  if (!made) {
    return std::unexpected(std::move(made.error()));
  }
  auto init = run.git({"init", "--bare", "--quiet", "--template=", made->repository().string()}, made->cwd());
  if (!init) {
    return std::unexpected(std::move(init.error()));
  }
  if (!init->succeeded()) {
    return std::unexpected(failure_of(*init, "repository_unreadable"));
  }
  auto const alternates = made->repository() / "objects" / "info" / "alternates";
  auto       parent     = std::error_code{};
  std::filesystem::create_directories(alternates.parent_path(), parent);
  {
    auto file = std::ofstream{alternates, std::ios::binary};
    file << (std::filesystem::path{git_dir} / "objects").string() << '\n';
    if (!file) {
      return refuse("repository_unreadable", "the temporary repository could not be set up", true);
    }
  }
  (void)grant;
  return made;
}

/// Refuses a remote that git would rewrite, for a fetch or for a push.
auto check_url(tools const& run, scratch const& space, limits const& grant) -> outcome_of<void> {
  auto const git_dir  = std::format("--git-dir={}", space.repository().string());
  auto       resolved = run.git({git_dir, "ls-remote", "--get-url", grant.remote_url_}, space.cwd());
  if (!resolved) {
    return std::unexpected(std::move(resolved.error()));
  }
  if (!resolved->succeeded()) {
    return std::unexpected(failure_of(*resolved, "url_rewritten"));
  }
  if (trimmed(resolved->out_) != grant.remote_url_) {
    return refuse("url_rewritten", "git would rewrite the granted remote address");
  }
  // A remote named by the granted address, or one that holds it as its address or its push address, may send a push elsewhere:
  // git reads `remote.<name>.pushurl` when the push names a remote, and a remote may be named by the address itself.
  auto remotes = run.git({git_dir, "config", "--get-regexp", R"(^remote\..*\.(push)?url$)"}, space.cwd());
  if (!remotes) {
    return std::unexpected(std::move(remotes.error()));
  }
  if (!(remotes->status_ && *remotes->status_ == 1)) {
    if (!remotes->succeeded()) {
      return std::unexpected(failure_of(*remotes, "url_rewritten"));
    }
    for (auto const& line : lines_of(remotes->out_)) {
      auto const space_at = line.find(' ');
      auto const key      = std::string_view{line}.substr(0, space_at);
      auto const value    = space_at == std::string::npos ? std::string_view{} : std::string_view{line}.substr(space_at + 1);
      auto const suffix   = key.ends_with(".pushurl") ? std::string_view{".pushurl"} : std::string_view{".url"};
      auto const name =
          key.substr(std::string_view{"remote."}.size(), key.size() - std::string_view{"remote."}.size() - suffix.size());
      if (name == grant.remote_url_ || value == grant.remote_url_) {
        return refuse("url_rewritten", "a git configuration names a remote for the granted remote address");
      }
    }
  }
  auto rewrites = run.git({git_dir, "config", "--get-regexp", R"(^url\..*\.(push)?insteadof$)"}, space.cwd());
  if (!rewrites) {
    return std::unexpected(std::move(rewrites.error()));
  }
  if (rewrites->status_ && *rewrites->status_ == 1) {
    return {};
  }
  if (!rewrites->succeeded()) {
    return std::unexpected(failure_of(*rewrites, "url_rewritten"));
  }
  for (auto const& line : lines_of(rewrites->out_)) {
    for (auto const* key : {".pushinsteadof ", ".insteadof "}) {
      auto const at = line.find(key);
      if (at == std::string::npos) {
        continue;
      }
      auto const value = std::string_view{line}.substr(at + std::string_view{key}.size());
      if (!value.empty() && grant.remote_url_.starts_with(value)) {
        return refuse("url_rewritten", "a git configuration rewrites the granted remote address");
      }
      break;
    }
  }
  return {};
}

/// The commit a branch of the repository holds.
auto branch_head(tools const& run, std::string const& git_dir, scratch const& space, std::string_view branch)
    -> outcome_of<std::string> {
  auto found = run.git(
      {std::format("--git-dir={}", git_dir), "rev-parse", "--verify", "--quiet", std::format("refs/heads/{}^{{commit}}", branch)},
      space.cwd());
  if (!found) {
    return std::unexpected(std::move(found.error()));
  }
  if (found->status_ && *found->status_ == 1 && !found->timed_out_) {
    return refuse("head_missing", "the repository has no such branch");
  }
  if (!found->succeeded()) {
    return std::unexpected(failure_of(*found, "repository_unreadable"));
  }
  auto head = trimmed(found->out_);
  if (!lowercase_hex(head, 40, 40) && !lowercase_hex(head, 64, 64)) {
    return refuse("head_missing", "the branch does not name a commit");
  }
  return head;
}

struct changes {
  std::string              merge_base_;
  std::size_t              commits_{0};
  std::vector<std::string> paths_;
};

auto read_changes(tools const& run, scratch const& space, limits const& grant, std::string const& head) -> outcome_of<changes> {
  auto const git_dir = std::format("--git-dir={}", space.repository().string());
  auto       fetched = run.git({git_dir, "fetch", "--quiet", "--no-tags", "--no-write-fetch-head", grant.remote_url_,
                                std::format("refs/heads/{}:refs/centurion/base", grant.base_)},
                               space.cwd());
  if (!fetched) {
    return std::unexpected(std::move(fetched.error()));
  }
  if (!fetched->succeeded()) {
    return std::unexpected(failure_of(*fetched, "base_unreadable", true));
  }
  auto base = run.git({git_dir, "merge-base", "refs/centurion/base", head}, space.cwd());
  if (!base) {
    return std::unexpected(std::move(base.error()));
  }
  if (!base->succeeded()) {
    return refuse("base_unreadable", "the branch shares no commit with the base");
  }
  auto result        = changes{};
  result.merge_base_ = trimmed(base->out_);
  if (!lowercase_hex(result.merge_base_, 40, 40) && !lowercase_hex(result.merge_base_, 64, 64)) {
    return refuse("base_unreadable", "the merge base is not a commit");
  }
  auto const range = std::format("{}..{}", result.merge_base_, head);
  auto       count = run.git({git_dir, "rev-list", "--count", range}, space.cwd());
  if (!count) {
    return std::unexpected(std::move(count.error()));
  }
  if (!count->succeeded()) {
    return std::unexpected(failure_of(*count, "repository_unreadable"));
  }
  auto const counted = trimmed(count->out_);
  auto       commits = std::size_t{};
  if (std::from_chars(counted.data(), counted.data() + counted.size(), commits).ec != std::errc{}) {
    return refuse("repository_unreadable", "git did not count the commits");
  }
  if (commits == 0) {
    return refuse("no_commits", "the branch holds no commit beyond the base");
  }
  if (commits > max_commits) {
    return refuse("too_many_commits", std::format("the branch holds more than {} commits beyond the base", max_commits));
  }
  result.commits_ = commits;

  auto const listed = [&](std::vector<std::string> arguments) -> outcome_of<std::vector<std::string>> {
    arguments.insert(arguments.begin(), git_dir);
    auto done = run.git(std::move(arguments), space.cwd());
    if (!done) {
      return std::unexpected(std::move(done.error()));
    }
    if (done->truncated_) {
      return refuse("too_many_paths", std::format("more than {} paths changed", max_paths));
    }
    if (!done->succeeded()) {
      return std::unexpected(failure_of(*done, "repository_unreadable"));
    }
    return lines_of(done->out_);
  };
  auto net = listed({"diff", "--no-renames", "--no-ext-diff", "--no-textconv", "--name-only", result.merge_base_, head});
  if (!net) {
    return std::unexpected(std::move(net.error()));
  }
  for (auto const& name : *net) {
    if (name.empty()) {
      continue;
    }
    if (name.size() > max_path_bytes || name.front() == '"') {
      return refuse(
          "path_not_listable",
          std::format("a changed path is longer than {} bytes or holds a character a gate shows differently", max_path_bytes));
    }
  }
  std::erase(*net, std::string{});
  if (net->size() > max_paths) {
    return refuse("too_many_paths",
                  std::format("more than {} paths changed since the base: a gate lists at most that many", max_paths));
  }
  auto touched = listed({"log", "--no-renames", "--no-ext-diff", "--no-textconv", "--name-only", "--format=", range});
  if (!touched) {
    return std::unexpected(std::move(touched.error()));
  }
  auto const kept = std::set<std::string>{net->begin(), net->end()};
  for (auto const& name : *touched) {
    if (!name.empty() && !kept.contains(name)) {
      return refuse("path_dropped", std::format("a commit changed {}, which the branch's net change no longer names: it would "
                                                "stay in the branch's history and in no gate",
                                                name.substr(0, 120)));
    }
  }
  result.paths_ = std::move(*net);
  return result;
}

auto publication_id_of(std::string_view root_run_id, prepare_input const& in, limits const& grant, std::string_view merge_base,
                       std::string_view head) -> std::string {
  auto text = std::string{};
  for (auto const part : {root_run_id, std::string_view{in.step_key_}, std::string_view{grant.owner_},
                          std::string_view{grant.name_}, std::string_view{grant.base_}, merge_base, std::string_view{in.branch_},
                          head, std::string_view{in.title_}, std::string_view{in.body_}}) {
    text += std::format("{}:", part.size());
    text += part;
    text += '\n';
  }
  return engine::crypto::sha256_hex(text);
}

} // namespace

// ---------------------------------------------------------------------------
// The contract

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
  if (limits_json.empty() || limits_json.size() > 4'096) {
    return fixed("limits are empty or too large");
  }
  auto const document = json::document::parse(limits_json);
  if (!document) {
    return fixed("limits are not one JSON object");
  }
  auto const     root   = document->root();
  auto const     object = root.get_object();
  constexpr auto keys   = std::array<std::string_view, 10>{
      "repository", "remote_url", "github", "base", "branch_prefix", "draft", "git", "gh", "max_title_bytes", "max_body_bytes"};
  if (!object || object->size() != keys.size()) {
    return fixed("limits must have exactly repository, remote_url, github, base, branch_prefix, draft, git, gh, max_title_bytes "
                 "and max_body_bytes");
  }
  for (auto const member : *object) {
    if (!std::ranges::contains(keys, std::string_view{member.key_})) {
      return fixed("limits must have exactly repository, remote_url, github, base, branch_prefix, draft, git, gh, "
                   "max_title_bytes and max_body_bytes");
    }
  }
  auto       granted    = limits{};
  auto const repository = string_member(root, "repository");
  auto const remote     = string_member(root, "remote_url");
  auto const base       = string_member(root, "base");
  auto const prefix     = string_member(root, "branch_prefix");
  auto const git        = string_member(root, "git");
  auto const gh         = string_member(root, "gh");
  if (!repository || !absolute_path(*repository)) {
    return fixed("repository must be an absolute, normalized path");
  }
  if (!git || !absolute_path(*git) || !gh || !absolute_path(*gh)) {
    return fixed("git and gh must be absolute, normalized paths");
  }
  auto const github = root.at_key("github");
  auto const owner  = github ? string_member(*github, "owner") : std::nullopt;
  auto const name   = github ? string_member(*github, "name") : std::nullopt;
  auto const inner  = github ? member_count(*github) : std::nullopt;
  if (!owner || !name || !inner || *inner != 2 || !account_name(*owner) || !account_name(*name)) {
    return fixed("github must be exactly owner and name of a GitHub repository");
  }
  if (!remote || !names_repository(*remote, *owner, *name)) {
    return fixed("remote_url must name the granted GitHub repository on github.com");
  }
  if (!base || !plain_branch(*base)) {
    return fixed("base must be a plain branch name");
  }
  if (!prefix || prefix->size() < 2 || !prefix->ends_with('/') || !plain_branch(prefix->substr(0, prefix->size() - 1))) {
    return fixed("branch_prefix must be a plain branch name followed by /");
  }
  if (base->starts_with(*prefix)) {
    return fixed("base must not lie under branch_prefix: a published branch may never be the base");
  }
  auto const draft = root.at_key("draft").and_then([](json::value const& v) { return v.get<bool>(); });
  if (!draft || !*draft) {
    return fixed("draft must be true: a pull request opens as a draft");
  }
  auto const title = root.at_key("max_title_bytes").and_then([](json::value const& v) { return v.get<std::int64_t>(); });
  auto const body  = root.at_key("max_body_bytes").and_then([](json::value const& v) { return v.get<std::int64_t>(); });
  if (!title || *title < 1 || *title > 256 || !body || *body < 1 || *body > 16'384) {
    return fixed("max_title_bytes must be 1 to 256 and max_body_bytes 1 to 16384");
  }
  granted.repository_      = *repository;
  granted.remote_url_      = *remote;
  granted.owner_           = *owner;
  granted.name_            = *name;
  granted.base_            = *base;
  granted.branch_prefix_   = *prefix;
  granted.git_             = *git;
  granted.gh_              = *gh;
  granted.max_title_bytes_ = static_cast<std::uint32_t>(*title);
  granted.max_body_bytes_  = static_cast<std::uint32_t>(*body);
  return granted;
}

auto text_refusal(std::string_view text) -> std::optional<std::string_view> {
  auto rest = text;
  while (!rest.empty()) {
    auto const character = decode(rest);
    if (!character) {
      return "text_invalid";
    }
    auto const [point, length] = *character;
    if (point == 0 || (point < 0x20 && point != U'\n' && point != U'\t') || point == 0x7f || (point >= 0x80 && point <= 0x9f) ||
        bidi_control(point)) {
      return "text_invalid";
    }
    if (point == U'@' && rest.size() > 1) {
      auto const next = rest[1];
      if (alphanumeric(next) || next == '_' || next == '-') {
        return "mention_in_text";
      }
    }
    rest.remove_prefix(length);
  }
  return std::nullopt;
}

auto render_block(block_input const& shown) -> std::string {
  auto block = std::format("Publish to GitHub: {}/{}\nBase: {}\nBranch: {}\nHead: {}\nCommits: {}\nPaths ({}):\n", shown.owner_,
                           shown.repo_, shown.base_, shown.branch_, shown.head_, shown.commits_, shown.paths_.size());
  for (auto const path : shown.paths_) {
    block += std::format("  {}\n", path);
  }
  block += std::format("Title: {}\nBody:\n", shown.title_);
  auto body = shown.body_;
  while (!body.empty()) {
    auto const end  = body.find('\n');
    auto const line = body.substr(0, end);
    block += line.empty() ? std::string{"|\n"} : std::format("| {}\n", line);
    body = end == std::string_view::npos ? std::string_view{} : body.substr(end + 1);
  }
  return block;
}

namespace {

class publisher {
  cap::capability_descriptor _descriptor{.name_                 = std::string{capability_name},
                                         .version_              = 1,
                                         .input_schema_digest_  = input_schema_sha256(),
                                         .output_schema_digest_ = result_schema_sha256(),
                                         .limits_schema_digest_ = limits_schema_sha256(),
                                         .default_              = cap::call_default::run_again,
                                         .implementation_       = std::string{implementation}};
  options                    _settings;

  auto prepare(cap::capability_context const& context, prepare_input const& in, limits const& grant) const
      -> outcome_of<std::string> {
    if (!in.branch_.starts_with(grant.branch_prefix_) || in.branch_.size() == grant.branch_prefix_.size()) {
      if (!plain_branch(in.branch_)) {
        return refuse("branch_invalid", "the branch must be a plain branch name");
      }
      return refuse("branch_not_prefixed", "the branch must start with the granted prefix and name a branch under it");
    }
    if (!plain_branch(in.branch_)) {
      return refuse("branch_invalid", "the branch must be a plain branch name");
    }
    if (in.branch_ == grant.base_) {
      return refuse("branch_is_base", "the branch is the base");
    }
    if (in.title_.empty() || in.title_.size() > grant.max_title_bytes_ || in.title_.contains('\n') || in.title_.contains('\t') ||
        in.title_.find_first_not_of(' ') == std::string::npos) {
      return refuse("title_invalid", std::format("the title must be one line of 1 to {} bytes", grant.max_title_bytes_));
    }
    if (in.body_.size() > grant.max_body_bytes_) {
      return refuse("body_too_large", std::format("the body is longer than {} bytes", grant.max_body_bytes_));
    }
    for (auto const* text : {&in.title_, &in.body_}) {
      if (auto const code = text_refusal(*text)) {
        return refuse(std::string{*code}, *code == "mention_in_text" ? "the text holds an @ that GitHub would read as a mention"
                                                                     : "the text holds a character that may not be published");
      }
    }
    auto const git_dir = git_directory(grant);
    if (!git_dir) {
      return std::unexpected(git_dir.error());
    }
    auto const run   = tools{grant, context.cancellation_, context.deadline_};
    auto       space = make_scratch(run, *git_dir, grant);
    if (!space) {
      return std::unexpected(std::move(space.error()));
    }
    auto head = branch_head(run, *git_dir, *space, in.branch_);
    if (!head) {
      return std::unexpected(std::move(head.error()));
    }
    if (auto fine = check_url(run, *space, grant); !fine) {
      return std::unexpected(std::move(fine.error()));
    }
    auto seen = read_changes(run, *space, grant, *head);
    if (!seen) {
      return std::unexpected(std::move(seen.error()));
    }
    auto paths = std::vector<std::string_view>{seen->paths_.begin(), seen->paths_.end()};
    auto block = render_block(block_input{.owner_   = grant.owner_,
                                          .repo_    = grant.name_,
                                          .base_    = grant.base_,
                                          .branch_  = in.branch_,
                                          .head_    = *head,
                                          .commits_ = seen->commits_,
                                          .paths_   = std::move(paths),
                                          .title_   = in.title_,
                                          .body_    = in.body_});
    if (block.size() > max_block_bytes) {
      return refuse("body_too_large", "the text a gate must show is too long");
    }
    auto const id     = publication_id_of(context.root_run_id_, in, grant, seen->merge_base_, *head);
    auto const record = store::publication{.publication_id_ = id,
                                           .step_key_       = in.step_key_,
                                           .owner_          = grant.owner_,
                                           .repo_           = grant.name_,
                                           .base_           = grant.base_,
                                           .merge_base_     = seen->merge_base_,
                                           .branch_         = in.branch_,
                                           .head_           = *head,
                                           .commit_count_   = static_cast<std::int64_t>(seen->commits_),
                                           .title_          = in.title_,
                                           .body_           = in.body_,
                                           .block_          = block};
    auto       target = open_for(_settings, true);
    if (!target) {
      return std::unexpected(std::move(target.error()));
    }
    if (auto written = store::put_publication(**target, context.root_run_id_, record); !written) {
      return std::unexpected(from_store(written.error()));
    }
    return json::writer{}
        .begin_object()
        .key("publication_id")
        .value(std::string_view{id})
        .key("block")
        .value(std::string_view{block})
        .key("head")
        .value(std::string_view{*head})
        .end_object()
        .finish()
        .value_or("");
  }

  auto publish(cap::capability_context const& context, publish_input const& in, limits const& grant) const
      -> outcome_of<std::string> {
    auto source = open_for(_settings, false);
    if (!source) {
      return std::unexpected(std::move(source.error()));
    }
    auto const approved =
        store::publication_approval(**source, context.root_run_id_, context.run_id_, in.gate_key_, in.publication_id_);
    if (!approved) {
      return std::unexpected(from_store(approved.error()));
    }
    switch (*approved) {
    case store::approval::approved:
      break;
    case store::approval::publication_unknown:
    case store::approval::gate_shows_another:
      return refuse("publication_mismatch", "the gate does not show this publication");
    case store::approval::gate_unknown:
    case store::approval::not_settled:
    case store::approval::not_approved:
      return refuse("not_approved", "no person approved this publication at its gate");
    }
    auto earlier = store::get_publication_result(**source, context.root_run_id_, in.publication_id_);
    if (!earlier) {
      return std::unexpected(from_store(earlier.error()));
    }
    if (*earlier) {
      return pull_result_text(in.publication_id_, **earlier, "recorded");
    }
    auto found = store::get_publication(**source, context.root_run_id_, in.publication_id_);
    if (!found) {
      return std::unexpected(from_store(found.error()));
    }
    if (!*found) {
      return refuse("publication_mismatch", "the publication is not recorded");
    }
    auto const& what = (*found)->content_;
    if (what.owner_ != grant.owner_ || what.repo_ != grant.name_ || what.base_ != grant.base_ ||
        !what.branch_.starts_with(grant.branch_prefix_)) {
      return refuse("publication_mismatch", "the publication does not belong to the granted repository");
    }

    auto const git_dir = git_directory(grant);
    if (!git_dir) {
      return std::unexpected(git_dir.error());
    }
    auto const run   = tools{grant, context.cancellation_, context.deadline_};
    auto       space = make_scratch(run, *git_dir, grant);
    if (!space) {
      return std::unexpected(std::move(space.error()));
    }
    auto const here = std::format("--git-dir={}", space->repository().string());
    if (auto fine = check_url(run, *space, grant); !fine) {
      return std::unexpected(std::move(fine.error()));
    }
    auto exists = run.git({here, "cat-file", "-e", std::format("{}^{{commit}}", what.head_)}, space->cwd());
    if (!exists) {
      return std::unexpected(std::move(exists.error()));
    }
    if (!exists->succeeded()) {
      return refuse("head_missing", "the approved commit is no longer in the repository");
    }

    // The branch on the remote: absent, at the approved head, or somewhere else.
    auto const ref   = std::format("refs/heads/{}", what.branch_);
    auto       asked = run.git({here, "ls-remote", "--refs", grant.remote_url_, ref}, space->cwd());
    if (!asked) {
      return std::unexpected(std::move(asked.error()));
    }
    if (!asked->succeeded()) {
      return std::unexpected(failure_of(*asked, "push_failed", true));
    }
    auto remote_head = std::optional<std::string>{};
    for (auto const& line : lines_of(asked->out_)) {
      auto const tab = line.find('\t');
      if (tab != std::string::npos && line.substr(tab + 1) == ref) {
        remote_head = line.substr(0, tab);
      }
    }
    if (remote_head && *remote_head != what.head_) {
      return refuse("remote_branch_diverged", "the branch exists on the remote at another commit than the approved one");
    }
    if (!remote_head) {
      if (_settings.probe_) {
        _settings.probe_->pushes_.fetch_add(1);
      }
      auto pushed = run.git(
          {here, "push", "--porcelain", "--no-verify", grant.remote_url_, std::format("{}:{}", what.head_, ref)}, space->cwd());
      if (!pushed) {
        return std::unexpected(std::move(pushed.error()));
      }
      if (!pushed->succeeded()) {
        if (pushed->status_ && *pushed->status_ == 1 && !pushed->timed_out_ && pushed->out_.contains("\n!")) {
          return refuse("push_rejected", "the remote rejected the push");
        }
        return std::unexpected(failure_of(*pushed, "push_failed", true));
      }
    }

    // The pull request: none yet, the one an earlier attempt opened, or something else.
    auto const listing =
        std::format("repos/{}/{}/pulls?head={}:{}&state=all&per_page=100", grant.owner_, grant.name_, grant.owner_, what.branch_);
    auto listed = run.gh({"api", listing}, space->cwd());
    if (!listed) {
      return std::unexpected(std::move(listed.error()));
    }
    if (!listed->succeeded()) {
      return std::unexpected(failure_of(*listed, "gh_failed", true));
    }
    auto const pulls = json::document::parse(listed->out_);
    if (!pulls) {
      return refuse("gh_failed", "gh did not answer with a list of pull requests", true);
    }
    auto const items = pulls->root().get_array();
    if (!items) {
      return refuse("gh_failed", "gh did not answer with a list of pull requests", true);
    }
    auto matching = std::vector<json::value>{};
    for (auto const item : *items) {
      auto const branch = nested_string(item, "head", "ref");
      if (branch && *branch == what.branch_) {
        matching.push_back(item);
      }
    }
    auto pull    = store::publication_result{};
    pull.head_   = what.head_;
    pull.branch_ = what.branch_;
    auto outcome = std::string_view{};
    if (matching.empty()) {
      if (_settings.probe_) {
        _settings.probe_->creates_.fetch_add(1);
      }
      auto body    = json::writer{}
                         .begin_object()
                         .key("title")
                         .value(std::string_view{what.title_})
                         .key("body")
                         .value(std::string_view{what.body_})
                         .key("head")
                         .value(std::string_view{what.branch_})
                         .key("base")
                         .value(std::string_view{what.base_})
                         .key("draft")
                         .value(true)
                         .end_object()
                         .finish()
                         .value_or("");
      auto created = run.gh({"api", "-X", "POST", std::format("repos/{}/{}/pulls", grant.owner_, grant.name_), "--input", "-"},
                            space->cwd(), std::move(body));
      if (!created) {
        return std::unexpected(std::move(created.error()));
      }
      if (!created->succeeded()) {
        auto problem = failure_of(*created, "gh_failed", true);
        if (problem.retryable_ && (created->err_.contains("HTTP 4") || created->err_.contains("Validation Failed"))) {
          problem.retryable_ = false;
        }
        return std::unexpected(std::move(problem));
      }
      auto const answer = json::document::parse(created->out_);
      if (!answer) {
        return refuse("gh_failed", "gh did not answer with the pull request it created", true);
      }
      auto const number = answer->root().at_key("number").and_then([](json::value const& v) { return v.get<std::int64_t>(); });
      auto const node   = string_member(answer->root(), "node_id");
      auto const url    = string_member(answer->root(), "html_url");
      if (!number || !node || !url) {
        return refuse("gh_failed", "gh did not answer with the number, node id and address of the pull request", true);
      }
      pull.pr_number_ = *number;
      pull.node_id_   = *node;
      pull.url_       = *url;
      outcome         = "opened";
    } else {
      auto const& one    = matching.front();
      auto const  state  = string_member(one, "state");
      auto const  draft  = one.at_key("draft").and_then([](json::value const& v) { return v.get<bool>(); });
      auto const  base   = nested_string(one, "base", "ref");
      auto const  sha    = nested_string(one, "head", "sha");
      auto const  number = one.at_key("number").and_then([](json::value const& v) { return v.get<std::int64_t>(); });
      auto const  node   = string_member(one, "node_id");
      auto const  url    = string_member(one, "html_url");
      // Only the pull request this publication would have opened: the same title and body as the approved ones. A missing body
      // is an empty one.
      auto const title = string_member(one, "title");
      auto const text  = string_member(one, "body");
      auto const same  = title && *title == what.title_ && (text ? *text : std::string{}) == what.body_;
      if (matching.size() != 1 || !same || !state || *state != "open" || !draft || !*draft || !base || *base != what.base_ ||
          !sha || *sha != what.head_ || !number || !node || !url) {
        return refuse("pull_request_exists", "GitHub already has a pull request from this branch that is not the one to adopt");
      }
      pull.pr_number_ = *number;
      pull.node_id_   = *node;
      pull.url_       = *url;
      outcome         = "adopted";
    }
    pull.outcome_ = std::string{outcome};
    auto target   = open_for(_settings, true);
    if (!target) {
      return std::unexpected(std::move(target.error()));
    }
    if (auto written = store::put_publication_result(**target, context.root_run_id_, in.publication_id_, pull); !written) {
      return std::unexpected(from_store(written.error()));
    }
    return pull_result_text(in.publication_id_, pull, outcome);
  }

public:
  static constexpr auto admission_policy =
      capability::admission::installed_bundles_only("publish_admission_refused", "only an installed bundle may publish a branch");
  static constexpr auto bad_grant_code = std::string_view{"invalid_grant"};
  static constexpr auto pool           = capability::pool_size{.workers_ = 2, .capacity_ = 8};
  using limits                         = git_publish::limits;

  static auto parse_limits(std::string_view text) -> std::expected<limits, std::string> {
    return validate_limits(text);
  }

  /// A start also checks that the programs and the repository exist.
  static auto verify_grant(limits const& granted) -> std::expected<void, std::string> {
    auto status = std::error_code{};
    for (auto const* program : {&granted.git_, &granted.gh_}) {
      if (!std::filesystem::is_regular_file(*program, status) || ::access(program->c_str(), X_OK) != 0) {
        return fixed("git and gh must be executable files");
      }
    }
    if (!std::filesystem::is_directory(std::filesystem::path{granted.repository_} / ".git", status)) {
      return fixed("repository must be a git repository with a git directory of its own");
    }
    return {};
  }

  explicit publisher(options settings) : _settings(std::move(settings)) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& {
    return _descriptor;
  }

  auto run(cap::capability_context context, json::value input, limits const& granted, capability::lazy_pool& workers)
      -> async::task<cap::call_outcome> {
    auto const requested = read_operation(input);
    if (!requested) {
      co_return to_outcome(requested.error());
    }
    co_await async::resume_on(workers.get());
    auto const done = std::visit(
        [&](auto const& in) -> outcome_of<std::string> {
          if constexpr (std::is_same_v<std::decay_t<decltype(in)>, prepare_input>) {
            return prepare(context, in, granted);
          } else {
            return publish(context, in, granted);
          }
        },
        *requested);
    if (!done) {
      co_return to_outcome(done.error());
    }
    co_return result_of(*done);
  }
};

} // namespace

auto make(options settings) -> std::shared_ptr<capability::declared_capability> {
  return capability::make<publisher>(std::move(settings));
}
/// @endcond

} // namespace centurion::capabilities::git_publish
