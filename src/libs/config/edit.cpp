/// @file
/// @brief Changes a `config.toml` in place.
module;

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>

module centurion.config;

import std;

namespace centurion::config {

namespace {

constexpr auto wait_before_reporting = std::chrono::seconds{1};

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

// Waits for the folder's lock, and says so when the wait is long.
auto lock(int folder, std::filesystem::path const& name, report_wait const& waiting) -> std::expected<void, int> {
  if (::flock(folder, LOCK_EX | LOCK_NB) == 0) {
    return {};
  }
  auto mutex    = std::mutex{};
  auto woken    = std::condition_variable_any{};
  auto reporter = std::jthread{[&](std::stop_token stop) {
    auto held = std::unique_lock{mutex};
    woken.wait_for(held, stop, wait_before_reporting, [] { return false; });
    if (!stop.stop_requested() && waiting) {
      waiting(std::format("waiting for another program to finish writing in {}", name.string()));
    }
  }};
  while (::flock(folder, LOCK_EX) != 0) {
    if (errno != EINTR) {
      return std::unexpected(errno);
    }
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

// Writes @p text beside @p target and renames it over it.
auto replace(std::filesystem::path const& target, std::string_view text, std::optional<struct ::stat> const& old)
    -> std::expected<void, std::string> {
  auto       name = (target.parent_path() / ("." + target.filename().string() + ".XXXXXX")).string();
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
  if (::fsync(file.get()) != 0 || ::rename(name.c_str(), target.c_str()) != 0) {
    return std::unexpected(system_message(errno));
  }
  beside.keep();
  return {};
}

} // namespace

auto edit(std::filesystem::path const& path, decide_changes const& decide, report_wait const& waiting,
          std::chrono::milliseconds) -> std::expected<edit_result, std::string> {
  auto const named  = [&](std::string_view what) { return std::unexpected(std::format("{}: {}", path.string(), what)); };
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
  if (auto const taken = lock(held.get(), folder, waiting); !taken) {
    return named(std::format("its folder cannot be locked: {}", system_message(taken.error())));
  }
  auto const before = load(*target);
  if (!before) {
    return named(before.error());
  }
  auto const after = changed(before->text_, path, decide);
  if (!after) {
    return std::unexpected(after.error());
  }
  if (*after == before->text_) {
    return edit_result::unchanged;
  }
  if (before->status_ && (before->status_->st_mode & S_IWUSR) == 0) {
    return named("read-only, so it was not changed");
  }
  if (auto const done = replace(*target, *after, before->status_); !done) {
    return named(done.error());
  }
  // The new file is in place; this only makes the rename last through a crash.
  ::fsync(held.get());
  return edit_result::written;
}

} // namespace centurion::config
