/// @file
/// @brief Implements the lease files and the labels.
module;

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

module centurion.pool_lease;

import std;

namespace centurion::pool_lease {

namespace {

namespace fs = std::filesystem;

constexpr auto suffix          = std::string_view{".lease"};
constexpr auto max_lease_bytes = std::size_t{8192};
constexpr auto ellipsis        = std::string_view{"…"};

// Removes the lease files nobody keeps: a holder that was killed leaves its file behind.
auto sweep(fs::path const& directory) -> void {
  auto error = std::error_code{};
  for (auto entry = fs::directory_iterator{directory, error}; !error && entry != fs::end(entry); entry.increment(error)) {
    if (entry->path().extension() != suffix) {
      continue;
    }
    auto const descriptor = ::open(entry->path().c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
      continue;
    }
    // Shared, so that a reader of a dead lease is not led to think it kept while it is being removed.
    if (::flock(descriptor, LOCK_SH | LOCK_NB) == 0) {
      static_cast<void>(::unlink(entry->path().c_str()));
    }
    ::close(descriptor);
  }
}

auto lower(std::string_view text) -> std::string {
  auto out = std::string{text};
  for (auto& c : out) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return out;
}

auto alphanumeric(char c) -> bool {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

// Whether a word holds a key or token recognisable by its own shape.
auto token_in(std::string_view word) -> bool {
  for (auto const prefix :
       {"ghp_", "gho_", "ghs_", "ghu_", "ghr_", "github_pat_", "sk-", "xoxb-", "xoxp-", "AKIA", "AIza", "eyJ"}) {
    for (auto at = word.find(prefix); at != std::string_view::npos; at = word.find(prefix, at + 1)) {
      if (word.size() - at >= std::string_view{prefix}.size() + 8 && (at == 0 || !alphanumeric(word[at - 1]))) {
        return true;
      }
    }
  }
  // A long run of characters with letters and digits is taken for one too.
  auto length = std::size_t{0};
  auto digits = false;
  auto other  = false;
  for (auto const c : word) {
    if (alphanumeric(c) || c == '+' || c == '_' || c == '=' || c == '-') {
      ++length;
      digits = digits || (c >= '0' && c <= '9');
      other  = other || !(c >= '0' && c <= '9');
      if (length >= 32 && digits && other) {
        return true;
      }
    } else {
      length = 0;
      digits = false;
      other  = false;
    }
  }
  return false;
}

// Whether an argument holds a secret, or names one that it or a later argument may hold.
auto suspicious(std::string_view word) -> bool {
  auto const text = lower(word);
  for (auto const* part : {"token", "secret", "pass", "pwd", "auth", "apikey", "api_key", "api-key", "access_key", "access-key",
                           "_key", "-key", "key=", "credential", "bearer", "cookie"}) {
    if (text.contains(part)) {
      return true;
    }
  }
  // A user and password in an address.
  if (auto const scheme = word.find("://"); scheme != std::string_view::npos) {
    auto const end = word.find_first_of("/?# ", scheme + 3);
    if (word.substr(0, end).find('@', scheme + 3) != std::string_view::npos) {
      return true;
    }
  }
  return token_in(word);
}

// Whether `-u` or `--user` is given a password with the user's name, in the argument or the one after it.
auto gives_user_password(std::span<std::string const> words) -> bool {
  for (auto index = std::size_t{1}; index < words.size(); ++index) {
    auto const word = std::string_view{words[index]};
    if (word == "-u" || word == "--user") {
      if (index + 1 < words.size() && words[index + 1].contains(':')) {
        return true;
      }
    } else if ((word.starts_with("-u") || word.starts_with("--user=")) && word.contains(':')) {
      return true;
    }
  }
  return false;
}

// @p text with control characters as spaces and each byte that is not part of a UTF-8 character as `?`.
auto printable(std::string_view text) -> std::string {
  auto out   = std::string{};
  auto index = std::size_t{0};
  while (index < text.size()) {
    auto const lead  = static_cast<unsigned char>(text[index]);
    auto const size  = lead < 0x80U                     ? 1U
                       : lead >= 0xC2U && lead <= 0xDFU ? 2U
                       : lead >= 0xE0U && lead <= 0xEFU ? 3U
                       : lead >= 0xF0U && lead <= 0xF4U ? 4U
                                                        : 0U;
    auto       whole = size != 0 && index + size <= text.size();
    for (auto next = std::size_t{1}; whole && next < size; ++next) {
      whole = (static_cast<unsigned char>(text[index + next]) & 0xC0U) == 0x80U;
    }
    if (whole && size > 1) {
      // No overlong form, no surrogate and nothing past U+10FFFF.
      auto const second = static_cast<unsigned char>(text[index + 1]);
      whole = !(lead == 0xE0U && second < 0xA0U) && !(lead == 0xEDU && second > 0x9FU) && !(lead == 0xF0U && second < 0x90U) &&
              !(lead == 0xF4U && second > 0x8FU);
    }
    if (!whole) {
      out += '?';
      ++index;
      continue;
    }
    if (size == 1) {
      out += lead < 0x20U || lead == 0x7FU ? ' ' : text[index];
    } else {
      out += text.substr(index, size);
    }
    index += size;
  }
  return out;
}

// Whether @p directory is a directory of this user's that no other can read or write, and not a link to one; made when
// it is absent.
auto private_directory(std::filesystem::path const& directory) -> bool {
  if (::mkdir(directory.c_str(), 0700) != 0 && errno != EEXIST) {
    return false;
  }
  struct stat info{};
  return ::lstat(directory.c_str(), &info) == 0 && S_ISDIR(info.st_mode) && info.st_uid == ::geteuid() &&
         (info.st_mode & 077) == 0;
}

// What a lease file says.
auto text_of(record const& what) -> std::string {
  auto text = std::format("database {}\n", what.database_);
  for (auto const& each : what.holdings_) {
    text += std::format("pool {} {}\n", each.pool_, each.slots_);
  }
  if (!what.parent_.empty()) {
    text += std::format("parent {}\n", what.parent_);
  }
  return text;
}

// The option that gives an interpreter its command as a string, when @p words run one: the index of the interpreter and
// the option as it is shown.
auto command_string(std::span<std::string const> words) -> std::optional<std::pair<std::size_t, std::string>> {
  for (auto at = std::size_t{0}; at < words.size(); ++at) {
    auto const name   = std::filesystem::path{words[at]}.filename().string();
    auto const shell  = name == "sh" || name == "bash" || name == "zsh" || name == "dash" || name == "ksh" || name == "fish";
    auto const python = name.starts_with("python");
    auto const script = name == "perl" || name == "ruby" || name == "node";
    if (!shell && !python && !script) {
      continue;
    }
    for (auto next = at + 1; next < words.size(); ++next) {
      auto const word = std::string_view{words[next]};
      if (word == "--eval" || word == "--print" || word.starts_with("--eval=") || word.starts_with("--print=")) {
        return std::pair{at, std::string{word.substr(0, word.find('='))}};
      }
      if (!word.starts_with('-') || word.starts_with("--")) {
        if (word.starts_with("--")) {
          continue;
        }
        break; // the script or module it runs: what follows are that program's own words
      }
      auto const letter = shell || python ? word.find('c') : word.find_first_of(name == "node" ? "ep" : "eE");
      if (letter != std::string_view::npos) {
        // Only the option: what is attached to it may be the command itself.
        return std::pair{at, word.size() <= 4 ? std::string{word} : std::format("-{}", word[letter])};
      }
      if (python && word == "-m") {
        break;
      }
    }
  }
  return std::nullopt;
}

// Whether a word is a short option with a value attached that may be a password, as `-phunter2` is. Numbers, build
// options and a few letters of flags are plainly harmless.
auto attached_value(std::string_view word) -> bool {
  if (word.size() <= 2 || word[0] != '-' || word[1] == '-') {
    return false;
  }
  auto const letter = word[1];
  if (std::string_view{"jOWILlv"}.contains(letter)) {
    return false;
  }
  if (letter == 'p' || letter == 'P' || letter == 'u') {
    return true;
  }
  auto const rest = word.substr(2);
  return word.size() > 3 && !std::ranges::all_of(rest, [](char c) { return c >= '0' && c <= '9'; });
}

// Whether an argument, or a word inside it, is such an option.
auto holds_attached_value(std::string_view argument) -> bool {
  for (auto const part : std::views::split(argument, ' ')) {
    if (attached_value(std::string_view{part})) {
      return true;
    }
  }
  return false;
}

// Writes and locks a new lease file in @p directory; its descriptor and path.
auto write_in(std::filesystem::path const& directory, std::string_view text)
    -> std::expected<std::pair<int, std::filesystem::path>, std::string> {
  sweep(directory);
  auto       random = std::random_device{};
  auto const name   = std::format("{:08x}{:08x}{:08x}", random(), random(), random());
  // Written and locked under another name first, so that no sweep sees it before it is kept.
  auto const writing    = directory / (name + ".new");
  auto const kept       = directory / (name + std::string{suffix});
  auto const descriptor = ::open(writing.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (descriptor < 0) {
    return std::unexpected(std::string{std::strerror(errno)});
  }
  if (::flock(descriptor, LOCK_EX | LOCK_NB) != 0 ||
      ::write(descriptor, text.data(), text.size()) != static_cast<::ssize_t>(text.size()) ||
      std::rename(writing.c_str(), kept.c_str()) != 0) {
    auto why = std::string{std::strerror(errno)};
    static_cast<void>(::unlink(writing.c_str()));
    ::close(descriptor);
    return std::unexpected(std::move(why));
  }
  return std::pair{descriptor, kept};
}

} // namespace

lease::lease(int descriptor, std::filesystem::path path, record what) noexcept
    : _descriptor(descriptor), _path(std::move(path)), _record(std::move(what)) {
}

lease::lease(lease&& other) noexcept
    : _descriptor(std::exchange(other._descriptor, -1)), _path(std::move(other._path)), _record(std::move(other._record)) {
}

lease::~lease() {
  end();
}

auto lease::end() noexcept -> void {
  if (_descriptor >= 0) {
    static_cast<void>(::unlink(_path.c_str()));
    ::close(_descriptor);
    _descriptor = -1;
  }
}

auto lease::path() const noexcept -> std::filesystem::path const& {
  return _path;
}

auto lease::drop_slots() noexcept -> void {
  if (_descriptor < 0) {
    return;
  }
  _record.holdings_.clear();
  auto const text = text_of(_record);
  // Replaced whole under its own name, locked before it takes it, so no reader sees half of one.
  auto const writing    = std::filesystem::path{_path.string() + ".new"};
  auto const descriptor = ::open(writing.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (descriptor >= 0 && ::flock(descriptor, LOCK_EX | LOCK_NB) == 0 &&
      ::write(descriptor, text.data(), text.size()) == static_cast<::ssize_t>(text.size()) &&
      std::rename(writing.c_str(), _path.c_str()) == 0) {
    ::close(_descriptor);
    _descriptor = descriptor;
    return;
  }
  if (descriptor >= 0) {
    static_cast<void>(::unlink(writing.c_str()));
    ::close(descriptor);
  }
  end();
}

auto lease::make(record const& what) -> std::expected<lease, std::string> {
  auto const text   = text_of(what);
  auto const beside = fs::path{what.database_ + ".leases"};
  auto       made   = std::expected<std::pair<int, fs::path>, std::string>{std::unexpect, "not a directory"};
  if (::mkdir(beside.c_str(), 0700) == 0 || errno == EEXIST) {
    made = write_in(beside, text);
  }
  if (!made) {
    auto const* named = std::getenv("TMPDIR");
    auto const  temporary =
        fs::path{named != nullptr && named[0] == '/' ? named : "/tmp"} / std::format("centurion-pool-leases-{}", ::geteuid());
    auto instead = private_directory(temporary)
                       ? write_in(temporary, text)
                       : std::expected<std::pair<int, fs::path>, std::string>{std::unexpect, "not a private directory"};
    if (!instead) {
      return std::unexpected(std::format("cannot write a pool lease in {} ({}) or {} ({})", beside.string(), made.error(),
                                         temporary.string(), instead.error()));
    }
    made = std::move(instead);
  }
  return lease{made->first, std::move(made->second), what};
}

auto read(std::filesystem::path const& path) -> std::optional<record> {
  if (path.extension() != suffix) {
    return std::nullopt;
  }
  auto const descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (descriptor < 0) {
    return std::nullopt;
  }
  struct stat info{};
  auto        text = std::string(max_lease_bytes, '\0');
  auto        size = ::ssize_t{-1};
  // A lock that can be taken means nobody keeps the file.
  if (::fstat(descriptor, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == ::geteuid() && info.st_nlink == 1 &&
      (info.st_mode & 022) == 0 && ::flock(descriptor, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK) {
    size = ::read(descriptor, text.data(), text.size());
  }
  ::close(descriptor);
  if (size <= 0) {
    return std::nullopt;
  }
  text.resize(static_cast<std::size_t>(size));
  auto out = record{};
  for (auto const part : std::views::split(std::string_view{text}, '\n')) {
    auto const line = std::string_view{part};
    if (line.starts_with("database ")) {
      out.database_ = line.substr(9);
    } else if (line.starts_with("parent ")) {
      out.parent_ = line.substr(7);
    } else if (line.starts_with("pool ")) {
      auto const rest  = line.substr(5);
      auto const space = rest.find(' ');
      auto       slots = std::uint32_t{};
      if (space == std::string_view::npos ||
          std::from_chars(rest.data() + space + 1, rest.data() + rest.size(), slots).ec != std::errc{}) {
        return std::nullopt;
      }
      out.holdings_.push_back({.pool_ = std::string{rest.substr(0, space)}, .slots_ = slots});
    }
  }
  if (out.database_.empty()) {
    return std::nullopt;
  }
  return out;
}

auto holdings(std::filesystem::path const& path, std::function<bool(std::string_view)> const& of_database)
    -> std::vector<holding> {
  auto out  = std::vector<holding>{};
  auto seen = std::vector<std::string>{};
  auto next = path.string();
  while (!next.empty() && seen.size() < max_depth && !std::ranges::contains(seen, next)) {
    seen.push_back(next);
    auto const found = read(next);
    if (!found) {
      break;
    }
    if (of_database(found->database_)) {
      out.insert(out.end(), found->holdings_.begin(), found->holdings_.end());
    }
    next = found->parent_;
  }
  return out;
}

auto label_of(std::span<std::string const> words) -> std::string {
  if (words.empty()) {
    return {};
  }
  auto       out     = std::string{};
  auto const program = [&] {
    auto name = std::filesystem::path{words.front()}.filename().string();
    return token_in(name) || name.contains('=') ? std::string{ellipsis} : printable(name);
  };
  if (auto const code = command_string(words)) {
    // A command in a string can hold anything: only who runs it is shown.
    out = program();
    out += code->first == 0 ? std::format(" {} {}", code->second, ellipsis) : std::format(" {}", ellipsis);
  } else if (std::ranges::any_of(words, [](std::string const& word) { return suspicious(word); }) || gives_user_password(words)) {
    // Which part is the secret cannot be told for every form a command line has: the program's name alone is shown.
    out = program();
    if (words.size() > 1 && out != ellipsis) {
      out += ' ';
      out += ellipsis;
    }
  } else {
    for (auto const& word : words) {
      if (!out.empty()) {
        out += ' ';
      }
      out += holds_attached_value(word) ? std::string{ellipsis} : printable(word);
    }
  }
  if (out.size() > max_label_bytes) {
    // Cut at the start of a UTF-8 character.
    auto end = max_label_bytes - ellipsis.size();
    while (end > 0 && (static_cast<unsigned char>(out[end]) & 0xC0U) == 0x80U) {
      --end;
    }
    out.resize(end);
    out += ellipsis;
  }
  return out;
}

} // namespace centurion::pool_lease
