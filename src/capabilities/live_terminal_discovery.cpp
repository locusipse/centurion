/// @file
/// @brief Queries the same-user read service of each selected runtime.
module;

#include <sys/stat.h>
#include <unistd.h>

module centurion.capabilities.live_terminal_discovery;

import std;
import centurion.engine.json;
import centurion.capabilities.live_terminal_socket;

namespace centurion::capabilities::live_terminal_discovery {
namespace {

namespace json   = engine::json;
namespace socket = live_terminal_socket;
using listings   = std::expected<std::vector<located_terminal>, std::string>;

constexpr auto        owner_required = "the terminal directory must be owned by this user and protected from other writers";
constexpr std::size_t max_sockets    = 64;
constexpr std::size_t max_entries    = 4096;
constexpr std::size_t max_parallel   = 8;

auto owned(std::filesystem::path const& path) -> std::optional<struct stat> {
  struct stat info{};
  if (path.is_absolute() && !path.native().contains('\0') && ::lstat(path.c_str(), &info) == 0 && info.st_uid == ::geteuid()) {
    return info;
  }
  return std::nullopt;
}

auto field(json::value object, std::string_view name) -> std::expected<std::string, json::error> {
  return object.at_key(name).and_then([](json::value value) { return value.get<std::string>(); });
}

auto read(std::filesystem::path const& path) -> listings {
  auto const raw = socket::call(path, "terminal.list", "{}");
  if (!raw) {
    return std::unexpected(raw.error());
  }
  auto const parsed = json::document::parse(*raw);
  if (!parsed) {
    return std::unexpected("invalid terminal list");
  }
  auto const terminals = parsed->at_key("terminals").and_then([](json::value value) { return value.get_array(); });
  if (!terminals || terminals->size() > 256) {
    return std::unexpected("invalid terminal list");
  }
  auto result = std::vector<located_terminal>{};
  for (auto row : *terminals) {
    auto id       = field(row, "session_id");
    auto run      = field(row, "run_id");
    auto activity = field(row, "activity_id");
    auto attempt  = field(row, "attempt_id");
    auto valid    = [](auto const& value) { return value && !value->empty() && value->size() <= 128; };
    if (!valid(id) || !valid(run) || !valid(activity) || !valid(attempt)) {
      return std::unexpected("invalid terminal list");
    }
    result.push_back(
        {.terminal_ = {.session_ = std::move(*id), .owner_ = {std::move(*run), std::move(*activity), std::move(*attempt)}},
         .socket_   = path});
  }
  return result;
}

auto endpoints(std::filesystem::path const& target) -> std::expected<std::vector<std::filesystem::path>, std::string> {
  auto error   = std::error_code{};
  auto iter    = std::filesystem::directory_iterator(target, error);
  auto visited = std::size_t{};
  auto result  = std::vector<std::filesystem::path>{};
  while (!error && iter != std::filesystem::directory_iterator{}) {
    if (++visited > max_entries) {
      return std::unexpected("the terminal directory exceeds the discovery limit");
    }
    auto const run = owned(iter->path());
    if (run && S_ISDIR(run->st_mode) && (run->st_mode & 077) == 0) {
      auto       path = iter->path() / "terminals.sock";
      auto const node = owned(path);
      if (node && S_ISSOCK(node->st_mode) && (node->st_mode & 077) == 0) {
        if (result.size() == max_sockets) {
          return std::unexpected("the terminal directory contains too many socket candidates");
        }
        result.push_back(std::move(path));
      }
    }
    iter.increment(error);
  }
  if (error) {
    return std::unexpected("could not read the terminal directory");
  }
  return result;
}

auto sorted_key(located_terminal const& item) {
  auto const& row = item.terminal_;
  return std::tie(row.owner_.run_, row.owner_.activity_, row.owner_.attempt_, row.session_, item.socket_);
}

} // namespace

/// @cond implementation
auto list(std::filesystem::path const& target) -> std::expected<std::vector<located_terminal>, std::string> {
  // Strip the final slash so lstat cannot resolve a symlink used as the discovery directory.
  auto const path = target.has_filename() ? target : target.parent_path();
  auto const root = owned(path);
  if (root && S_ISSOCK(root->st_mode)) {
    return read(path);
  }
  if (!root || !S_ISDIR(root->st_mode) || (root->st_mode & 022) != 0) {
    return std::unexpected(owner_required);
  }
  auto candidates = endpoints(path);
  if (!candidates) {
    return std::unexpected(std::move(candidates.error()));
  }
  auto result = std::vector<located_terminal>{};
  for (std::size_t start = 0; start < candidates->size(); start += max_parallel) {
    auto       pending = std::vector<std::future<listings>>{};
    auto const end     = std::min(start + max_parallel, candidates->size());
    for (auto index = start; index < end; ++index) {
      pending.push_back(std::async(std::launch::async, read, (*candidates)[index]));
    }
    for (auto& task : pending) {
      if (auto response = task.get()) {
        result.append_range(std::move(*response));
      }
    }
  }
  std::ranges::sort(result, std::ranges::less{}, sorted_key);
  return result;
}

auto locate(std::filesystem::path const& target, std::string_view session) -> std::expected<std::filesystem::path, std::string> {
  auto const root = owned(target);
  if (root && S_ISSOCK(root->st_mode)) {
    return target;
  }
  auto found = list(target);
  if (!found) {
    return std::unexpected(std::move(found.error()));
  }
  auto path = std::optional<std::filesystem::path>{};
  for (auto const& row : *found) {
    if (row.terminal_.session_ == session) {
      if (path) {
        return std::unexpected("the terminal session is ambiguous");
      }
      path = row.socket_;
    }
  }
  return path ? std::expected<std::filesystem::path, std::string>{std::move(*path)} : std::unexpected("session is unavailable");
}
/// @endcond

} // namespace centurion::capabilities::live_terminal_discovery
