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
    if (::flock(descriptor, LOCK_EX | LOCK_NB) == 0) {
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

// Whether a name, of a variable, a flag or a header, says its value is a secret.
auto secret_name(std::string_view name) -> bool {
  auto const text = lower(name);
  return std::ranges::any_of(std::array<std::string_view, 12>{"token", "secret", "passw", "passwd", "apikey", "api_key",
                                                              "api-key", "access_key", "access-key", "private", "credential",
                                                              "authorization"},
                             [&](std::string_view part) { return text.contains(part); }) ||
         text.ends_with("_key") || text.ends_with("-key");
}

// Whether a word is a key or token by its own shape.
auto secret_word(std::string_view word) -> bool {
  return std::ranges::any_of(std::array<std::string_view, 12>{"ghp_", "gho_", "ghs_", "ghu_", "ghr_", "github_pat_", "sk-",
                                                              "xoxb-", "xoxp-", "AKIA", "AIza", "eyJ"},
                             [&](std::string_view prefix) {
                               auto const at = word.find(prefix);
                               return at != std::string_view::npos && word.size() - at >= prefix.size() + 8 &&
                                      (at == 0 || std::string_view{"'\"=:,("}.contains(word[at - 1]));
                             });
}

// One word with what looks secret replaced. @p hide_next is set when the word after it is the secret.
auto redacted(std::string_view word, bool& hide_next) -> std::string {
  auto const hidden = std::exchange(hide_next, false);
  if (hidden) {
    // `Authorization: Bearer x`: the scheme is followed by the secret.
    auto const scheme = lower(word);
    hide_next         = scheme.ends_with("bearer") || scheme.ends_with("basic");
    return std::string{ellipsis};
  }
  if (secret_word(word)) {
    return std::string{ellipsis};
  }
  if (auto const scheme = word.find("://"); scheme != std::string_view::npos) {
    auto const host = word.find_first_of("/?#", scheme + 3);
    auto const at   = word.substr(0, host).rfind('@');
    if (at != std::string_view::npos && at > scheme) {
      return std::format("{}{}{}", word.substr(0, scheme + 3), ellipsis, word.substr(at));
    }
  }
  if (auto const equals = word.find('='); equals != std::string_view::npos && secret_name(word.substr(0, equals))) {
    return std::format("{}={}", word.substr(0, equals), ellipsis);
  }
  if (word.ends_with(':') && secret_name(word)) {
    hide_next = true;
    return std::string{word};
  }
  if (auto const colon = word.find(':'); colon != std::string_view::npos && secret_name(word.substr(0, colon))) {
    return std::format("{}:{}", word.substr(0, colon), ellipsis);
  }
  if (lower(word) == "bearer" || (word.starts_with('-') && !word.contains('=') && secret_name(word))) {
    hide_next = true;
  }
  return std::string{word};
}

} // namespace

lease::lease(int descriptor, std::filesystem::path path) noexcept : _descriptor(descriptor), _path(std::move(path)) {
}

lease::lease(lease&& other) noexcept : _descriptor(std::exchange(other._descriptor, -1)), _path(std::move(other._path)) {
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

auto lease::make(record const& what) -> std::expected<lease, std::string> {
  auto const directory = fs::path{what.database_ + ".leases"};
  auto const failed    = [&](std::string_view why) {
    return std::unexpected(std::format("cannot write a pool lease in {}: {}", directory.string(), why));
  };
  if (::mkdir(directory.c_str(), 0700) != 0 && errno != EEXIST) {
    return failed(std::strerror(errno));
  }
  sweep(directory);
  auto text = std::format("database {}\n", what.database_);
  for (auto const& each : what.holdings_) {
    text += std::format("pool {} {}\n", each.pool_, each.slots_);
  }
  auto       random = std::random_device{};
  auto const name   = std::format("{:08x}{:08x}{:08x}", random(), random(), random());
  // Written and locked under another name first, so that no sweep sees it before it is kept.
  auto const writing    = directory / (name + ".new");
  auto const kept       = directory / (name + std::string{suffix});
  auto const descriptor = ::open(writing.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (descriptor < 0) {
    return failed(std::strerror(errno));
  }
  auto made = lease{descriptor, writing};
  if (::flock(descriptor, LOCK_EX | LOCK_NB) != 0 ||
      ::write(descriptor, text.data(), text.size()) != static_cast<::ssize_t>(text.size()) ||
      std::rename(writing.c_str(), kept.c_str()) != 0) {
    return failed(std::strerror(errno));
  }
  made._path = kept;
  return made;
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
  if (::fstat(descriptor, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == ::geteuid() &&
      ::flock(descriptor, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK) {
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

auto label_of(std::span<std::string const> words) -> std::string {
  auto joined = std::string{};
  for (auto const& word : words) {
    if (!joined.empty()) {
      joined += ' ';
    }
    for (auto const c : word) {
      joined += static_cast<unsigned char>(c) < 0x20U || c == 0x7F ? ' ' : c;
    }
  }
  // Read word by word, so that what a shell's `-c` string holds is looked at too.
  auto out       = std::string{};
  auto hide_next = false;
  for (auto const part : std::views::split(std::string_view{joined}, ' ')) {
    auto const word = std::string_view{part};
    if (word.empty()) {
      continue;
    }
    if (!out.empty()) {
      out += ' ';
    }
    out += redacted(word, hide_next);
    if (out.size() > max_label_bytes) {
      break;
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
