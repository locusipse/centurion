/// @file
/// @brief Changes a `config.toml` in place.
module;

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __APPLE__
#include <sys/acl.h>
#endif

#include <cerrno>

module centurion.config;

import std;

namespace centurion::config {

namespace {

constexpr auto wait_before_reporting = std::chrono::seconds{1};
constexpr auto wait_between_tries    = std::chrono::milliseconds{20};
// How often a file that changes under an edit is read again before the edit gives up.
constexpr auto reads = 5;
// What the name of a file being written ends with, before characters of its own, and how many of those there are: a name
// nobody types, since one that is still there after an hour is taken for a killed writer's and removed.
constexpr auto written_beside = std::string_view{".centurion-edit-"};
constexpr auto own_characters = std::size_t{10};
constexpr auto leftover_age   = std::chrono::hours{1};

auto system_message(int error) -> std::string {
  return std::error_code{error, std::generic_category()}.message();
}

/// Closes what it holds.
class descriptor {
  int _value;

public:
  explicit descriptor(int value) : _value{value} {
  }
  descriptor(descriptor const&)                    = delete;
  auto operator=(descriptor const&) -> descriptor& = delete;
  ~descriptor() {
    if (_value >= 0) {
      ::close(_value);
    }
  }
  [[nodiscard]] auto get() const -> int {
    return _value;
  }
};

/// Removes the file it names unless it was kept.
class leftover {
  std::string _path;

public:
  explicit leftover(std::string path) : _path{std::move(path)} {
  }
  leftover(leftover const&)                    = delete;
  auto operator=(leftover const&) -> leftover& = delete;
  ~leftover() {
    if (!_path.empty()) {
      ::unlink(_path.c_str());
    }
  }
  void keep() {
    _path.clear();
  }
};

/// One line: what is written, and how it ends.
struct line {
  std::string body_;
  std::string end_;
};

auto split(std::string_view text) -> std::vector<line> {
  auto lines = std::vector<line>{};
  while (!text.empty()) {
    auto const newline = text.find('\n');
    auto       length  = newline == std::string_view::npos ? text.size() : newline;
    auto const carried = newline != std::string_view::npos && length > 0 && text[length - 1] == '\r';
    lines.push_back({std::string{text.substr(0, length - (carried ? 1 : 0))},
                     newline == std::string_view::npos ? "" : (carried ? "\r\n" : "\n")});
    text.remove_prefix(newline == std::string_view::npos ? text.size() : newline + 1);
  }
  return lines;
}

// Every line ends as it did, a new one as the file's first does, and the last one only when the file's last one did.
auto join(std::vector<line> const& lines, std::string_view ending, bool closed) -> std::string {
  auto text = std::string{};
  for (auto index = std::size_t{0}; index < lines.size(); ++index) {
    text += lines[index].body_;
    if (index + 1 < lines.size() || closed) {
      text += lines[index].end_.empty() ? ending : std::string_view{lines[index].end_};
    }
  }
  return text;
}

enum class line_kind : std::uint8_t { blank, comment, header, key };

// No value goes past its line, so the first character says what a line is.
auto kind_of(std::string_view body) -> line_kind {
  auto const first = body.find_first_not_of(" \t\r");
  if (first == std::string_view::npos) {
    return line_kind::blank;
  }
  return body[first] == '#' ? line_kind::comment : body[first] == '[' ? line_kind::header : line_kind::key;
}

auto is_utf8(std::string_view text) -> bool {
  auto index = std::size_t{0};
  while (index < text.size()) {
    auto const first  = static_cast<unsigned char>(text[index]);
    auto const length = first < 0x80U              ? 1U
                        : (first & 0xE0U) == 0xC0U ? 2U
                        : (first & 0xF0U) == 0xE0U ? 3U
                        : (first & 0xF8U) == 0xF0U ? 4U
                                                   : 0U;
    if (length == 0 || index + length > text.size()) {
      return false;
    }
    auto code = std::uint32_t{length == 1 ? first : first & (0x7FU >> length)};
    for (auto next = 1U; next < length; ++next) {
      auto const byte = static_cast<unsigned char>(text[index + next]);
      if ((byte & 0xC0U) != 0x80U) {
        return false;
      }
      code = (code << 6U) | (byte & 0x3FU);
    }
    constexpr auto least = std::array<std::uint32_t, 5>{0, 0, 0x80, 0x800, 0x10000};
    if (code < least[length] || code > 0x10FFFFU || (code >= 0xD800U && code <= 0xDFFFU)) {
      return false;
    }
    index += length;
  }
  return true;
}

auto toml_string(std::string_view text) -> std::string {
  auto out = std::string{"\""};
  for (auto const c : text) {
    switch (c) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\b':
      out += "\\b";
      break;
    case '\t':
      out += "\\t";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\f':
      out += "\\f";
      break;
    case '\r':
      out += "\\r";
      break;
    default:
      if (static_cast<unsigned char>(c) < 0x20U || c == '\x7f') {
        out += std::format("\\u{:04X}", static_cast<unsigned>(static_cast<unsigned char>(c)));
      } else {
        out.push_back(c);
      }
    }
  }
  return out + "\"";
}

auto written_form(new_value const& value) -> std::string {
  if (auto const* text = std::get_if<std::string>(&value)) {
    return toml_string(*text);
  }
  if (auto const* number = std::get_if<std::int64_t>(&value)) {
    return std::to_string(*number);
  }
  return std::get<bool>(value) ? "true" : "false";
}

auto is_bare_name(std::string_view name) -> bool {
  return !name.empty() && std::ranges::all_of(name, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
  });
}

auto refusal(change const& wanted) -> std::optional<std::string> {
  if (!is_bare_name(wanted.table_.bare_) || (wanted.kind_ != change_kind::remove_table && !is_bare_name(wanted.key_))) {
    return "a table's and a key's name is letters, digits, '_' and '-'; nothing was changed";
  }
  auto const* text = std::get_if<std::string>(&wanted.value_);
  if (wanted.table_.quoted_ && wanted.table_.quoted_->empty()) {
    return "a table's quoted name is empty; nothing was changed";
  }
  if (!is_utf8(wanted.table_.quoted_.value_or("")) || (wanted.kind_ == change_kind::set && text != nullptr && !is_utf8(*text))) {
    return "what is to be written is not UTF-8 text; nothing was changed";
  }
  return std::nullopt;
}

// Makes one change to the lines. @p now is what they hold.
void make(std::vector<line>& lines, document const& now, change const& wanted) {
  auto const  quoted = wanted.table_.quoted_.value_or("");
  auto const  name   = quoted.empty() ? wanted.table_.bare_ : wanted.table_.bare_ + "." + quoted;
  auto const* there  = now.find(name, wanted.key_);
  auto const  header = now.header_line(name); // 1-based, so it is also the index of the line after the header
  auto const  at     = [&](std::size_t index) { return lines.begin() + static_cast<std::ptrdiff_t>(index); };
  switch (wanted.kind_) {
  case change_kind::set: {
    if (there != nullptr) {
      lines[there->line_ - 1].body_.replace(there->column_, there->size_, written_form(wanted.value_));
      return;
    }
    auto added = line{wanted.key_ + " = " + written_form(wanted.value_), {}};
    if (header != 0) {
      auto after = header;
      for (auto index = header; index < lines.size() && kind_of(lines[index].body_) != line_kind::header; ++index) {
        if (kind_of(lines[index].body_) == line_kind::key) {
          after = index + 1;
        }
      }
      lines.insert(at(after), std::move(added));
      return;
    }
    if (!lines.empty() && kind_of(lines.back().body_) != line_kind::blank) {
      lines.push_back({});
    }
    auto const title = quoted.empty() ? wanted.table_.bare_ : wanted.table_.bare_ + "." + toml_string(quoted);
    lines.push_back({"[" + title + "]", {}});
    lines.push_back(std::move(added));
    return;
  }
  case change_kind::unset:
    if (there != nullptr) {
      lines.erase(at(there->line_ - 1));
    }
    return;
  case change_kind::remove_table: {
    if (header == 0) {
      return;
    }
    auto const first = header - 1;
    for (auto index = header; index < lines.size() && kind_of(lines[index].body_) != line_kind::header;) {
      if (kind_of(lines[index].body_) == line_kind::key) {
        lines.erase(at(index));
      } else {
        ++index;
      }
    }
    lines.erase(at(first));
    // The blank line that set the table apart goes too, where it would now be doubled or end the file.
    if (first > 0 && kind_of(lines[first - 1].body_) == line_kind::blank &&
        (first == lines.size() || kind_of(lines[first].body_) == line_kind::blank)) {
      lines.erase(at(first - 1));
    }
    return;
  }
  }
}

// What the file holds after the changes; @p before when they differ in nothing.
auto changed(std::string const& before, std::filesystem::path const& path, decide_changes const& decide)
    -> std::expected<std::string, std::string> {
  auto parsed = parse(before, path.string());
  if (!parsed) {
    return std::unexpected(std::move(parsed.error()));
  }
  auto const changes = decide(*parsed);
  if (!changes) {
    return std::unexpected(changes.error());
  }
  auto const newline = before.find('\n');
  auto const ending =
      std::string_view{newline != std::string::npos && newline > 0 && before[newline - 1] == '\r' ? "\r\n" : "\n"};
  auto const closed = before.empty() || before.ends_with('\n');
  auto       text   = before;
  for (auto const& wanted : *changes) {
    if (auto const why = refusal(wanted)) {
      return std::unexpected(std::format("{}: {}", path.string(), *why));
    }
    auto lines = split(text);
    make(lines, *parsed, wanted);
    text   = join(lines, ending, closed);
    parsed = parse(text, path.string());
    if (!parsed) {
      return std::unexpected(std::format("{}; nothing was changed", parsed.error()));
    }
  }
  return text;
}

// The file @p path names: itself, or where its link leads. A write through a link that leads nowhere would put a plain
// file in the link's place.
auto target_of(std::filesystem::path const& path) -> std::expected<std::filesystem::path, std::string> {
  auto       status = std::error_code{};
  auto const link   = std::filesystem::is_symlink(std::filesystem::symlink_status(path, status));
  auto       target = std::filesystem::canonical(path, status);
  if (!status) {
    return target;
  }
  if (link) {
    return std::unexpected(std::format("{}: a link that leads nowhere; mend it by hand", path.string()));
  }
  if (status == std::errc::no_such_file_or_directory) {
    return std::filesystem::absolute(path);
  }
  return std::unexpected(std::format("{}: {}", path.string(), status.message()));
}

// Waits for the folder's lock for at most @p limit, and says so when the wait is long. The error is 0 at the limit.
auto lock(int folder, std::filesystem::path const& name, report_wait const& waiting, std::chrono::milliseconds limit)
    -> std::expected<void, int> {
  auto const began = std::chrono::steady_clock::now();
  auto       said  = false;
  while (::flock(folder, LOCK_EX | LOCK_NB) != 0) {
    if (errno != EWOULDBLOCK && errno != EINTR) {
      return std::unexpected(errno);
    }
    auto const waited = std::chrono::steady_clock::now() - began;
    if (waited >= limit) {
      return std::unexpected(0);
    }
    if (!said && waited >= wait_before_reporting && waiting) {
      said = true;
      waiting(std::format("waiting for another program to finish writing in {}", name.string()));
    }
    std::this_thread::sleep_for(wait_between_tries);
  }
  return {};
}

/// A file as it was read: its bytes, and what a file that takes its place keeps.
struct found {
  std::string                  text_;
  std::optional<struct ::stat> status_; ///< Absent when there is no file.
};

auto load(std::filesystem::path const& target) -> std::expected<found, std::string> {
  auto const file = descriptor{::open(target.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW)};
  if (file.get() < 0) {
    if (errno == ENOENT) {
      return found{};
    }
    return std::unexpected(system_message(errno));
  }
  struct ::stat status{};
  if (::fstat(file.get(), &status) != 0) {
    return std::unexpected(system_message(errno));
  }
  if (!S_ISREG(status.st_mode)) {
    return std::unexpected("not a file");
  }
  auto out    = found{.text_ = {}, .status_ = status};
  auto buffer = std::array<char, 4096>{};
  for (;;) {
    auto const got = ::read(file.get(), buffer.data(), buffer.size());
    if (got == 0) {
      return out;
    }
    if (got < 0 && errno != EINTR) {
      return std::unexpected(system_message(errno));
    }
    if (got > 0) {
      out.text_.append(buffer.data(), static_cast<std::size_t>(got));
    }
  }
}

// Whether the file, the link that leads to it and the folder that is locked are still what was read and locked. The
// file is compared by what it holds, not by its times.
auto unchanged_since(std::filesystem::path const& path, std::filesystem::path const& target, int folder, found const& before)
    -> bool {
  auto const    now = target_of(path);
  struct ::stat locked{};
  struct ::stat named{};
  if (!now || *now != target || ::fstat(folder, &locked) != 0 || ::stat(target.parent_path().c_str(), &named) != 0 ||
      locked.st_dev != named.st_dev || locked.st_ino != named.st_ino) {
    return false;
  }
  auto const again = load(target);
  if (!again || again->status_.has_value() != before.status_.has_value() || again->text_ != before.text_) {
    return false;
  }
  // The new file takes the old one's mode, owner and group, so a change of them is a change too.
  return !before.status_ || (again->status_->st_mode == before.status_->st_mode && again->status_->st_uid == before.status_->st_uid &&
                             again->status_->st_gid == before.status_->st_gid);
}

// Removes the files that killed writers of @p target left beside it. Only a writer that holds the lock makes them, so
// under the lock none is in use; the age spares one that a writer without the lock might have made.
void remove_leftovers(std::filesystem::path const& target) {
  auto const prefix = "." + target.filename().string() + std::string{written_beside};
  auto const oldest = std::filesystem::file_time_type::clock::now() - leftover_age;
  auto       status = std::error_code{};
  for (auto next = std::filesystem::directory_iterator{target.parent_path(), status};
       !status && next != std::filesystem::directory_iterator{}; next.increment(status)) {
    auto const name = next->path().filename().string();
    auto       each = std::error_code{};
    // `mkostemp` puts letters and digits there.
    auto const made = name.size() == prefix.size() + own_characters && name.starts_with(prefix) &&
                      std::ranges::all_of(std::string_view{name}.substr(prefix.size()), [](char c) {
                        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
                      });
    if (made &&
        std::filesystem::is_regular_file(next->symlink_status(each)) && next->last_write_time(each) < oldest && !each) {
      std::filesystem::remove(next->path(), each);
    }
  }
}

// Gives the new file the old one's access list, where the system has such lists beside the mode.
auto keep_access_list([[maybe_unused]] std::filesystem::path const& from, [[maybe_unused]] int to) -> bool {
#ifdef __APPLE__
  auto* const list = ::acl_get_file(from.c_str(), ACL_TYPE_EXTENDED);
  if (list == nullptr) {
    return errno == ENOENT;
  }
  auto const kept = ::acl_set_fd_np(to, list, ACL_TYPE_EXTENDED) == 0;
  ::acl_free(list);
  return kept;
#else
  return true;
#endif
}

// Writes @p text beside @p target and, when @p still says that nothing moved, puts it in the target's place. False when
// something did, and nothing was put anywhere.
auto replace(std::filesystem::path const& target, std::string_view text, std::optional<struct ::stat> const& old,
             std::function<bool()> const& still) -> std::expected<bool, std::string> {
  auto       name = (target.parent_path() / ("." + target.filename().string() + std::string{written_beside} + std::string(own_characters, 'X'))).string();
  auto const file = descriptor{::mkostemp(name.data(), O_CLOEXEC)};
  if (file.get() < 0) {
    return std::unexpected(std::format("cannot write beside it: {}", system_message(errno)));
  }
  auto beside = leftover{name};
  if (old) {
    struct ::stat made{};
    if (::fstat(file.get(), &made) != 0) {
      return std::unexpected(system_message(errno));
    }
    if ((made.st_uid != old->st_uid || made.st_gid != old->st_gid) && ::fchown(file.get(), old->st_uid, old->st_gid) != 0) {
      return std::unexpected(std::format("its owner and group cannot be kept: {}", system_message(errno)));
    }
  }
  if (::fchmod(file.get(), old ? old->st_mode & 07777 : 0600) != 0) {
    return std::unexpected(system_message(errno));
  }
  while (!text.empty()) {
    auto const put = ::write(file.get(), text.data(), text.size());
    if (put < 0 && errno != EINTR) {
      return std::unexpected(system_message(errno));
    }
    if (put > 0) {
      text.remove_prefix(static_cast<std::size_t>(put));
    }
  }
  if (old && !keep_access_list(target, file.get())) {
    return std::unexpected(std::format("its access list cannot be kept: {}", system_message(errno)));
  }
  if (::fsync(file.get()) != 0) {
    return std::unexpected(system_message(errno));
  }
  // A program that takes no lock may still save between this look and the call after it; nothing closes that window.
  if (!still()) {
    return false;
  }
  if (!old) {
    // A link fails where a file is already there, which a rename would overwrite.
    if (::link(name.c_str(), target.c_str()) == 0) {
      return true;
    }
    if (errno == EEXIST) {
      return false;
    }
    // A file system without hard links.
    if (errno != ENOTSUP && errno != EPERM) {
      return std::unexpected(system_message(errno));
    }
  }
  if (::rename(name.c_str(), target.c_str()) != 0) {
    return std::unexpected(system_message(errno));
  }
  beside.keep();
  return true;
}

} // namespace

auto edit(std::filesystem::path const& path, decide_changes const& decide, report_wait const& waiting,
          std::chrono::milliseconds limit) -> std::expected<edit_result, std::string> {
  auto const named    = [&](std::string_view what) { return std::unexpected(std::format("{}: {}", path.string(), what)); };
  auto const deadline = std::chrono::steady_clock::now() + limit;
  auto       said     = false;
  auto const say      = [&](std::string_view message) {
    if (!std::exchange(said, true) && waiting) {
      waiting(message);
    }
  };
  for (auto attempt = 0; attempt < reads; ++attempt) {
    auto const target = target_of(path);
    if (!target) {
      return std::unexpected(target.error());
    }
    auto const folder = target->parent_path();
    auto       status = std::error_code{};
    if (!std::filesystem::exists(folder, status)) {
      // Make no folder for an edit that would write nothing.
      auto const first = changed({}, path, decide);
      if (!first) {
        return std::unexpected(first.error());
      }
      if (first->empty()) {
        return edit_result::unchanged;
      }
      std::filesystem::create_directories(folder, status);
      if (status) {
        return named(status.message());
      }
    }
    auto const held = descriptor{::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    if (held.get() < 0) {
      return named(system_message(errno));
    }
    auto const left = std::max(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()),
                               std::chrono::milliseconds{0});
    if (auto const taken = lock(held.get(), folder, say, left); !taken) {
      if (taken.error() != 0) {
        return named(std::format("its folder cannot be locked: {}", system_message(taken.error())));
      }
      auto const waited = limit % std::chrono::seconds{1} == std::chrono::milliseconds{0}
                              ? std::format("{}", std::chrono::duration_cast<std::chrono::seconds>(limit))
                              : std::format("{}", limit);
      return named(std::format("another program that writes in {} still holds its lock after {}; nothing was changed. Try "
                               "again when it has ended",
                               folder.string(), waited));
    }
    auto const before = load(*target);
    if (!before) {
      return named(before.error());
    }
    // The link or the folder may have moved during the wait.
    auto const still = [&] { return unchanged_since(path, *target, held.get(), *before); };
    if (!still()) {
      continue;
    }
    remove_leftovers(*target);
    auto const after = changed(before->text_, path, decide);
    if (!after) {
      return std::unexpected(after.error());
    }
    if (*after == before->text_) {
      if (still()) {
        return edit_result::unchanged;
      }
      continue;
    }
    // The mode says read-only for every user; `access` also reads what an access list denies.
    if (before->status_) {
      if ((before->status_->st_mode & S_IWUSR) == 0) {
        return named("read-only, so it was not changed");
      }
      if (::access(target->c_str(), W_OK) != 0) {
        if (errno == ENOENT) {
          continue; // removed meanwhile: read again
        }
        return named("read-only, so it was not changed");
      }
    }
    auto const done = replace(*target, *after, before->status_, still);
    if (!done) {
      return named(done.error());
    }
    if (*done) {
      // The new file is in place; this only makes the rename last through a crash.
      ::fsync(held.get());
      return edit_result::written;
    }
  }
  return named("it kept changing while it was being edited, so nothing was changed; try again");
}

} // namespace centurion::config
