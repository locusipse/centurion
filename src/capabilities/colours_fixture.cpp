/// @file
/// @brief Checks the disposable Colours project with bounded descriptor-relative reads.
module;

#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

module centurion.capabilities.colours_fixture;

import std;

namespace centurion::capabilities::colours_fixture {
namespace {

constexpr auto notes_name = "NOTES.md";
constexpr auto count_name = "COLOURS.md";
constexpr auto git_name   = ".git";

struct directory_closer {
  auto operator()(DIR* directory) const noexcept -> void {
    ::closedir(directory);
  }
};

class file_descriptor {
  int _descriptor;

public:
  explicit file_descriptor(int descriptor) : _descriptor(descriptor) {
  }
  file_descriptor(file_descriptor const&)                    = delete;
  auto operator=(file_descriptor const&) -> file_descriptor& = delete;
  ~file_descriptor() {
    if (_descriptor >= 0) {
      ::close(_descriptor);
    }
  }
  auto get() const -> int {
    return _descriptor;
  }
};

auto notes_content(notes expected) -> std::optional<std::string_view> {
  switch (expected) {
  case notes::absent:
    return std::nullopt;
  case notes::empty:
    return "";
  case notes::red:
    return "red\n";
  case notes::red_blue:
    return "red\nblue\n";
  case notes::green:
    return "green\n";
  }
  std::unreachable();
}

auto single_link_regular(struct stat const& entry) -> bool {
  return S_ISREG(entry.st_mode) && entry.st_nlink == 1;
}

auto check_file(int root, char const* filename, std::string_view expected) -> std::expected<void, std::string> {
  struct stat entry = {};
  if (::fstatat(root, filename, &entry, AT_SYMLINK_NOFOLLOW) != 0 || !single_link_regular(entry)) {
    return std::unexpected(std::string(filename) + " must be a regular file with one link");
  }

  auto const  file   = file_descriptor(::openat(root, filename, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  struct stat opened = {};
  if (file.get() < 0 || ::fstat(file.get(), &opened) != 0 || !single_link_regular(opened) || opened.st_dev != entry.st_dev ||
      opened.st_ino != entry.st_ino) {
    return std::unexpected(std::string(filename) + " could not be opened for verification");
  }
  if (opened.st_size != static_cast<off_t>(expected.size())) {
    return std::unexpected(std::string(filename) + " has unexpected contents");
  }

  // Read at most the longest contract value plus one byte to detect trailing data.
  auto buffer = std::array<char, std::string_view("red\nblue\n").size() + 1>{};
  auto size   = std::size_t{0};
  while (size < expected.size() + 1) {
    auto const received = ::read(file.get(), buffer.data() + size, expected.size() + 1 - size);
    if (received < 0) {
      if (errno == EINTR) {
        continue;
      }
      return std::unexpected(std::string(filename) + " could not be read for verification");
    }
    if (received == 0) {
      break;
    }
    size += static_cast<std::size_t>(received);
  }
  if (std::string_view(buffer.data(), size) != expected) {
    return std::unexpected(std::string(filename) + " has unexpected contents");
  }
  return {};
}

} // namespace

auto verify(std::filesystem::path const& root, notes expected_notes, count expected_count, bool allow_git_directory)
    -> std::expected<void, std::string> {
  // Strip a trailing slash before open so O_NOFOLLOW still applies to the fixture directory itself.
  auto const path     = root.has_filename() ? root : root.parent_path();
  auto const filename = path.filename();
  if (!path.is_absolute() || filename.empty() || filename == "." || filename == ".." ||
      path.native().find('\0') != std::string::npos) {
    return std::unexpected("the Colours fixture root must be an absolute directory path");
  }
  auto const opened_root = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (opened_root < 0) {
    return std::unexpected("the Colours fixture root could not be opened as a directory");
  }
  auto const directory = std::unique_ptr<DIR, directory_closer>(::fdopendir(opened_root));
  if (!directory) {
    ::close(opened_root);
    return std::unexpected("the Colours fixture root could not be enumerated");
  }

  auto const root_fd      = ::dirfd(directory.get());
  auto const wanted_notes = notes_content(expected_notes);
  auto const wanted_count = expected_count == count::written;
  auto       have_notes   = false;
  auto       have_count   = false;
  for (;;) {
    errno             = 0;
    auto const* entry = ::readdir(directory.get());
    if (!entry) {
      if (errno != 0) {
        return std::unexpected("the Colours fixture root could not be enumerated");
      }
      break;
    }
    auto const name = std::string_view(entry->d_name);
    if (name == "." || name == "..") {
      continue;
    }
    if (name == notes_name && wanted_notes) {
      have_notes = true;
    } else if (name == count_name && wanted_count) {
      have_count = true;
    } else if (name == git_name && allow_git_directory) {
      struct stat git = {};
      if (::fstatat(root_fd, git_name, &git, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(git.st_mode)) {
        return std::unexpected("the allowed .git metadata must be a directory");
      }
    } else {
      return std::unexpected("the Colours fixture contains an unexpected project entry");
    }
  }

  if (wanted_notes.has_value() != have_notes || wanted_count != have_count) {
    return std::unexpected("the Colours fixture is missing an expected project entry");
  }
  if (wanted_notes) {
    if (auto checked = check_file(root_fd, notes_name, *wanted_notes); !checked) {
      return checked;
    }
  }
  if (wanted_count) {
    return check_file(root_fd, count_name, "2\n");
  }
  return {};
}

} // namespace centurion::capabilities::colours_fixture
