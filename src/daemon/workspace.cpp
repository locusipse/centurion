/// @file
/// @brief The live workspace on `centuriond` (ADR-0103): `centurion.workspace.tree` and `centurion.workspace.file`, live and
/// at a spec version.
///
/// Both are reads. The run is resolved to its root as the caller, the worktree is the root's, the file set is git's view of
/// it (tracked, and untracked but not ignored), and a file is read only when its real path stays in the worktree and is
/// itself in the file set. At a spec version the bytes come from the store's spec text and from git, as the version's
/// snapshot allows. Nothing is written, and nothing here logs a path or a file's contents.
module;

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

module centurion.daemon;

import std;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.store;
import centurion.engine.transport;
import centurion.engine.wire;
import centurion.host.agent_run;
import centurion.host.workspace_changes;
import centurion.store;

namespace centurion::daemon {

namespace {

namespace json    = engine::json;
namespace wire    = engine::wire;
namespace changes = host::workspace_changes;
namespace fs      = std::filesystem;

// The most bytes of one `ls-files` or `ls-tree` listing read.
constexpr std::size_t listing_limit = std::size_t{32} * 1024 * 1024;
// The most bytes of one committed diff read, a little past a snapshot's diff so a longer one cannot equal it.
constexpr std::size_t diff_limit = changes::max_diff_bytes + 64;

auto refusal(wire::status code, std::string message, std::string_view reason = {}, std::optional<std::uint64_t> size = {})
    -> std::unexpected<wire::failure> {
  auto details = std::string{"{}"};
  if (!reason.empty()) {
    auto out = json::writer{};
    out.begin_object().key("reason").value(reason);
    if (size) {
      out.key("size").value(*size);
    }
    out.end_object();
    details = out.finish().value_or("{}");
  }
  return std::unexpected(wire::failure{.code_ = code, .message_ = std::move(message), .details_json_ = std::move(details)});
}

auto refusal_of(store::error const& failure) -> std::unexpected<wire::failure> {
  auto message = std::string{failure.message()};
  switch (failure.code()) {
  case store::error_code::ambiguous_conductor:
    return refusal(wire::status::invalid, "at names no conductor, and several recorded spec versions under the run",
                   "conductor_required");
  case store::error_code::store_unavailable:
  case store::error_code::version_skew:
  case store::error_code::store_mismatch:
  case store::error_code::migration_required:
    return refusal(wire::status::unavailable, std::move(message), "store_unavailable");
  default:
    return refusal(wire::status::internal, std::move(message));
  }
}

auto finished(json::writer& out) -> std::expected<std::string, wire::failure> {
  auto text = out.finish();
  if (!text) {
    return refusal(wire::status::internal, "the result could not be written");
  }
  return std::move(*text);
}

// ---------------------------------------------------------------------------
// args

/// A spec version, as `at` names it.
struct version_ref {
  std::int64_t               revision_{};
  std::optional<std::string> conductor_run_id_;
};

struct workspace_args {
  std::string                run_id_;
  std::optional<std::string> path_;
  std::optional<version_ref> at_;
};

auto parse_at(json::value const& found) -> std::expected<version_ref, wire::failure> {
  auto members = found.get_object();
  if (!members) {
    return refusal(wire::status::invalid, "at is not an object", "at");
  }
  auto at           = version_ref{};
  auto has_revision = false;
  for (auto const member : *members) {
    if (member.key_ == "revision") {
      auto revision = member.value_.get<std::int64_t>();
      if (!revision || *revision < 1) {
        return refusal(wire::status::invalid, "at.revision is not a revision from 1", "at");
      }
      at.revision_ = *revision;
      has_revision = true;
    } else if (member.key_ == "conductor_run_id") {
      auto conductor = member.value_.get<std::string>();
      if (!conductor || conductor->empty()) {
        return refusal(wire::status::invalid, "at.conductor_run_id is not a run id", "at");
      }
      at.conductor_run_id_ = std::move(*conductor);
    } else {
      return refusal(wire::status::invalid, std::format("unknown key {:?} in at", member.key_.substr(0, 64)), "at");
    }
  }
  if (!has_revision) {
    return refusal(wire::status::invalid, "at.revision is required", "at");
  }
  return at;
}

auto parse_args(std::string_view args_json, bool takes_path) -> std::expected<workspace_args, wire::failure> {
  auto document = json::document::parse(args_json);
  if (!document) {
    return refusal(wire::status::invalid, "args are not JSON");
  }
  auto members = document->root().get_object();
  if (!members) {
    return refusal(wire::status::invalid, "args are not an object");
  }
  auto parsed  = workspace_args{};
  auto has_run = false;
  for (auto const member : *members) {
    if (member.key_ == "run_id") {
      auto run = member.value_.get<std::string>();
      if (!run || run->empty()) {
        return refusal(wire::status::invalid, "run_id is not a run id");
      }
      parsed.run_id_ = std::move(*run);
      has_run        = true;
    } else if (member.key_ == "path" && takes_path) {
      auto path = member.value_.get<std::string>();
      if (!path) {
        return refusal(wire::status::invalid, "path is not a string", "path_refused");
      }
      parsed.path_ = std::move(*path);
    } else if (member.key_ == "at") {
      auto at = parse_at(member.value_);
      if (!at) {
        return std::unexpected(std::move(at.error()));
      }
      parsed.at_ = std::move(*at);
    } else {
      return refusal(wire::status::invalid, std::format("unknown arg {:?}", member.key_.substr(0, 64)));
    }
  }
  if (!has_run) {
    return refusal(wire::status::invalid, "run_id is required");
  }
  if (takes_path && !parsed.path_) {
    return refusal(wire::status::invalid, "path is required", "path_refused");
  }
  return parsed;
}

/// Whether a path argument is refused before anything is read (ADR-0103 section 3): empty, absolute, over 1,024 bytes, with
/// a NUL, or with a `.` or `..` segment.
auto path_refused(std::string_view path) -> bool {
  if (path.empty() || path.size() > workspace_max_path_bytes || path.front() == '/' || path.contains('\0')) {
    return true;
  }
  for (auto const segment : std::views::split(path, '/')) {
    auto const text = std::string_view{segment.begin(), segment.end()};
    if (text == "." || text == "..") {
      return true;
    }
  }
  return false;
}

// ---------------------------------------------------------------------------
// the worktree and git

/// A root run's worktree, as the operations see it.
struct worktree {
  std::string root_run_id_;
  fs::path    real_; // its real path; empty when there is none
};

auto git_request(workspace_reach const& reach, fs::path const& real) -> changes::request {
  return changes::request{.worktree_ = real, .repository_ = {}, .git_ = reach.git_};
}

/// Runs a read-only git command in @p tree; none when it could not run, failed, or printed more than @p limit.
auto git(workspace_reach const& reach, worktree const& tree, std::vector<std::string> arguments,
         std::size_t limit = listing_limit) -> std::optional<changes::git_output> {
  auto ran = changes::read_git(git_request(reach, tree.real_), std::move(arguments), limit);
  if (!ran || ran->code_ != 0) {
    return std::nullopt;
  }
  return ran;
}

/// The worktree of the run's root: `<worktrees root>/<root_run_id>` when it is a real directory that is itself the top of a
/// work tree, else none (`no_worktree`). A link in its place is never followed.
auto find_worktree(workspace_reach const& reach, std::string root_run_id) -> worktree {
  auto       found = worktree{.root_run_id_ = std::move(root_run_id), .real_ = {}};
  auto const where =
      host::agent_run::worktree_path(found.root_run_id_, host::agent_run::options{.worktrees_root_ = reach.worktrees_root_});
  if (!where) {
    return found;
  }
  auto       error  = std::error_code{};
  auto const status = fs::symlink_status(*where, error);
  if (error || !fs::is_directory(status) || fs::is_symlink(status)) {
    return found;
  }
  auto real = fs::canonical(*where, error);
  if (error) {
    return found;
  }
  auto candidate = worktree{.root_run_id_ = found.root_run_id_, .real_ = real};
  auto top       = git(reach, candidate, {"rev-parse", "--show-toplevel"}, 65'536);
  if (!top) {
    return found;
  }
  auto line = std::string_view{top->out_};
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
    line.remove_suffix(1);
  }
  auto const shown = fs::canonical(fs::path{std::string{line}}, error);
  if (error || shown != real) {
    return found;
  }
  return candidate;
}

/// The NUL-separated fields of @p text; when @p cut, the last (partial) one is dropped.
auto fields(std::string_view text, bool cut) -> std::vector<std::string> {
  auto out = std::vector<std::string>{};
  while (!text.empty()) {
    auto const end = text.find('\0');
    if (end == std::string_view::npos) {
      if (!cut) {
        out.emplace_back(text);
      }
      break;
    }
    out.emplace_back(text.substr(0, end));
    text.remove_prefix(end + 1);
  }
  return out;
}

/// The live file set: each path, and whether it is tracked.
struct file_set {
  std::map<std::string, bool, std::less<>> tracked_;
  bool                                     cut_{false};
};

/// Lists the live file set (ADR-0103 section 3): `git ls-files --cached` (tracked) and `--others --exclude-standard`
/// (untracked, not ignored). A nested repository, which git lists as a directory, is not a file and is left out.
auto live_set(workspace_reach const& reach, worktree const& tree) -> std::optional<file_set> {
  auto cached = git(reach, tree, {"ls-files", "-z", "--cached"});
  auto others = git(reach, tree, {"ls-files", "-z", "--others", "--exclude-standard"});
  if (!cached || !others) {
    return std::nullopt;
  }
  auto set = file_set{.tracked_ = {}, .cut_ = cached->cut_ || others->cut_};
  for (auto& path : fields(others->out_, others->cut_)) {
    if (!path.empty() && !path.ends_with('/')) {
      set.tracked_.insert_or_assign(std::move(path), false);
    }
  }
  for (auto& path : fields(cached->out_, cached->cut_)) {
    if (!path.empty() && !path.ends_with('/')) {
      set.tracked_.insert_or_assign(std::move(path), true);
    }
  }
  return set;
}

/// Writes a listed path, valid UTF-8, cut at 1,024 bytes and then marked `path_truncated`.
auto write_path(json::writer& out, std::string_view path) -> void {
  auto       text = changes::sanitize_utf8(path);
  auto const cut  = text.size() > workspace_max_path_bytes;
  if (cut) {
    text.resize(changes::cut_length(text, workspace_max_path_bytes));
  }
  out.key("path").value(text);
  if (cut) {
    out.key("path_truncated").value(true);
  }
}

/// Writes a file's contents: `bytes`, `sha256`, `encoding`, and `text` when the bytes are UTF-8.
auto write_contents(json::writer& out, std::string_view bytes) -> void {
  out.key("bytes").value(static_cast<std::uint64_t>(bytes.size()));
  out.key("sha256").value(engine::crypto::sha256_hex(bytes));
  if (changes::sanitize_utf8(bytes) == bytes) {
    out.key("encoding").value("utf-8");
    out.key("text").value(bytes);
  } else {
    out.key("encoding").value("binary");
  }
}

// ---------------------------------------------------------------------------
// live

auto live_tree(workspace_reach const& reach, worktree const& tree) -> std::expected<std::string, wire::failure> {
  auto out = json::writer{};
  out.begin_object().key("root_run_id").value(tree.root_run_id_);
  if (tree.real_.empty()) {
    out.key("state").value("no_worktree").key("files").begin_array().end_array().key("truncated").value(false);
    out.end_object();
    return finished(out);
  }
  auto set = live_set(reach, tree);
  if (!set) {
    return refusal(wire::status::unavailable, "git could not list the worktree", "git_failed");
  }
  out.key("state").value("live").key("files").begin_array();
  auto listed    = std::size_t{0};
  auto truncated = set->cut_;
  for (auto const& [path, tracked] : set->tracked_) {
    struct stat status{};
    auto const  full = tree.real_ / path;
    auto        kind = std::string_view{"missing"};
    auto        size = std::uint64_t{0};
    if (::lstat(full.c_str(), &status) == 0) {
      if (S_ISREG(status.st_mode)) {
        kind = "file";
      } else if (S_ISLNK(status.st_mode)) {
        kind = "symlink";
      } else {
        continue; // a directory where git has a submodule: not a file
      }
      size = static_cast<std::uint64_t>(status.st_size);
    }
    if (listed == workspace_max_entries) {
      truncated = true;
      break;
    }
    out.begin_object();
    write_path(out, path);
    out.key("size").value(size).key("kind").value(kind).key("tracked").value(tracked);
    out.end_object();
    ++listed;
  }
  out.end_array().key("truncated").value(truncated).end_object();
  return finished(out);
}

/// Whether @p inner lies under @p outer (both real paths); its path relative to @p outer when it does.
auto relative_under(fs::path const& outer, fs::path const& inner) -> std::optional<fs::path> {
  auto const relative = inner.lexically_relative(outer);
  if (relative.empty() || relative == "." || *relative.begin() == "..") {
    return std::nullopt;
  }
  return relative;
}

auto live_file(workspace_reach const& reach, worktree const& tree, std::string const& path)
    -> std::expected<std::string, wire::failure> {
  if (tree.real_.empty()) {
    return refusal(wire::status::not_found, "the run has no worktree");
  }
  auto set = live_set(reach, tree);
  if (!set) {
    return refusal(wire::status::unavailable, "git could not list the worktree", "git_failed");
  }
  if (!set->tracked_.contains(path)) {
    return refusal(wire::status::not_found, "no such file in the workspace");
  }
  // Confinement (ADR-0103 section 3): the real path must stay in the worktree, and be a file of the set outside `.git`.
  auto       error = std::error_code{};
  auto const real  = fs::canonical(tree.real_ / path, error);
  if (error) {
    return refusal(wire::status::not_found, "no such file in the workspace");
  }
  auto const relative = relative_under(tree.real_, real);
  if (!relative) {
    return refusal(wire::status::invalid, "the path leads out of the worktree", "outside_worktree");
  }
  if (*relative->begin() == ".git" || !set->tracked_.contains(relative->generic_string())) {
    return refusal(wire::status::invalid, "the path leads to a file the workspace does not show", "target_refused");
  }
  auto const descriptor = ::open(real.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (descriptor < 0) {
    return refusal(wire::status::invalid, "the path is not a regular file", "not_a_file");
  }
  auto const  closer = std::unique_ptr<int const, decltype([](int const* fd) { ::close(*fd); })>{&descriptor};
  struct stat status{};
  if (::fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode)) {
    return refusal(wire::status::invalid, "the path is not a regular file", "not_a_file");
  }
  auto const size = static_cast<std::uint64_t>(status.st_size);
  if (size > workspace_max_file_bytes) {
    return refusal(wire::status::invalid, "the file is larger than 1 MiB", "too_large", size);
  }
  auto bytes = std::string{};
  bytes.reserve(static_cast<std::size_t>(size));
  char buffer[65'536];
  while (true) {
    auto const count = ::read(descriptor, buffer, sizeof buffer);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count < 0) {
      return refusal(wire::status::unavailable, "the file could not be read", "read_failed");
    }
    if (count == 0) {
      break;
    }
    bytes.append(buffer, static_cast<std::size_t>(count));
    if (bytes.size() > workspace_max_file_bytes) {
      return refusal(wire::status::invalid, "the file is larger than 1 MiB", "too_large",
                     static_cast<std::uint64_t>(bytes.size()));
    }
  }
  auto out = json::writer{};
  out.begin_object();
  write_path(out, path);
  out.key("state").value("live");
  write_contents(out, bytes);
  out.end_object();
  return finished(out);
}

// ---------------------------------------------------------------------------
// at a spec version

/// A spec version and the snapshot it joins to (ADR-0103 section 4).
struct at_version {
  store::stored_spec_version                      version_;
  std::optional<store::stored_workspace_snapshot> snapshot_;
};

auto resolve_version(workspace_reach const& reach, std::string const& root, version_ref const& at)
    -> std::expected<at_version, wire::failure> {
  if (!reach.open_store_) {
    return refusal(wire::status::not_found, "no spec version is recorded under the run");
  }
  auto opened = reach.open_store_();
  if (!opened) {
    return std::unexpected(std::move(opened.error()));
  }
  if (!*opened) {
    return refusal(wire::status::not_found, "no spec version is recorded under the run");
  }
  auto& source  = **opened;
  auto  version = store::get_spec_version(
      source, root, at.conductor_run_id_ ? std::optional<std::string_view>{*at.conductor_run_id_} : std::nullopt, at.revision_);
  if (!version) {
    return refusal_of(version.error());
  }
  if (!*version) {
    return refusal(wire::status::not_found, "no such spec version under the run");
  }
  auto snapshots = store::list_workspace_snapshots(source, root, std::nullopt);
  if (!snapshots) {
    return refusal_of(snapshots.error());
  }
  auto joined = at_version{.version_ = std::move(**version), .snapshot_ = std::nullopt};
  for (auto& each : *snapshots) {
    if (each.recorded_at_ms_ <= joined.version_.recorded_at_ms_ &&
        (!joined.snapshot_ || each.recorded_at_ms_ >= joined.snapshot_->recorded_at_ms_)) {
      joined.snapshot_ = std::move(each);
    }
  }
  return joined;
}

auto write_at(json::writer& out, at_version const& joined) -> void {
  out.key("at").begin_object();
  out.key("revision").value(joined.version_.revision_);
  out.key("conductor_run_id").value(joined.version_.conductor_run_id_);
  out.key("spec_path").value(joined.version_.content_.path_);
  out.key("recorded_at_ms").value(joined.version_.recorded_at_ms_);
  out.end_object();
}

/// Whether @p commit names a commit in the worktree's repository.
auto has_commit(workspace_reach const& reach, worktree const& tree, std::string_view commit) -> bool {
  return !tree.real_.empty() &&
         git(reach, tree, {"rev-parse", "--verify", "--quiet", std::format("{}^{{commit}}", commit)}, 4'096).has_value();
}

/// One entry of a tree at a version.
struct version_entry {
  std::string                  kind_{"file"};
  std::optional<std::uint64_t> size_;
  std::optional<char>          change_;
  bool                         path_truncated_{false};
};

auto version_tree(workspace_reach const& reach, worktree const& tree, at_version const& joined)
    -> std::expected<std::string, wire::failure> {
  auto entries = std::map<std::string, version_entry, std::less<>>{};
  auto base    = std::string_view{"none"};
  if (joined.snapshot_) {
    auto const& snapshot = joined.snapshot_->content_;
    base                 = "not_recorded";
    if (has_commit(reach, tree, snapshot.base_commit_)) {
      // `ls-tree` reads the tree as stored; it runs no filter (ADR-0103 section 3).
      if (auto listed = git(reach, tree, {"ls-tree", "-r", "-z", "--long", "--full-tree", snapshot.base_commit_})) {
        base = "git";
        for (auto const& record : fields(listed->out_, listed->cut_)) {
          // `<mode> SP <type> SP <object> SP+ <size> TAB <path>`
          auto const tab = record.find('\t');
          if (tab == std::string::npos) {
            continue;
          }
          auto const head  = std::string_view{record}.substr(0, tab);
          auto       words = std::vector<std::string_view>{};
          for (auto const word : std::views::split(head, ' ')) {
            if (!std::ranges::empty(word)) {
              words.emplace_back(word.begin(), word.end());
            }
          }
          if (words.size() != 4 || words[1] != "blob") {
            continue; // a submodule's commit is not a file
          }
          auto size = std::uint64_t{};
          std::from_chars(words[3].data(), words[3].data() + words[3].size(), size);
          entries.insert_or_assign(record.substr(tab + 1), version_entry{.kind_   = words[0] == "120000" ? "symlink" : "file",
                                                                         .size_   = size,
                                                                         .change_ = std::nullopt,
                                                                         .path_truncated_ = false});
        }
      }
    }
    for (auto const& file : snapshot.files_) {
      if (file.status_ == 'D') {
        entries.erase(file.path_);
        continue;
      }
      auto& entry           = entries[file.path_];
      entry.size_           = std::nullopt; // the size at the version is not recorded
      entry.change_         = file.status_;
      entry.path_truncated_ = file.path_truncated_;
    }
  }
  auto& spec = entries[joined.version_.content_.path_];
  spec.kind_ = "file";
  spec.size_ = static_cast<std::uint64_t>(joined.version_.content_.text_.size());
  auto out   = json::writer{};
  out.begin_object().key("root_run_id").value(tree.root_run_id_).key("state").value("at_version");
  write_at(out, joined);
  out.key("snapshot");
  if (joined.snapshot_) {
    auto const& snapshot = *joined.snapshot_;
    out.begin_object();
    out.key("writer_run_id").value(snapshot.writer_run_id_);
    out.key("key").value(snapshot.call_key_);
    out.key("recorded_at_ms").value(snapshot.recorded_at_ms_);
    out.key("base_commit").value(snapshot.content_.base_commit_);
    out.key("head").value(snapshot.content_.head_);
    out.key("truncated").value(snapshot.content_.truncated_);
    out.end_object();
  } else {
    out.null();
  }
  out.key("base_tree").value(base);
  out.key("files").begin_array();
  auto listed    = std::size_t{0};
  auto truncated = false;
  for (auto const& [path, entry] : entries) {
    if (listed == workspace_max_entries) {
      truncated = true;
      break;
    }
    out.begin_object();
    write_path(out, path);
    if (entry.path_truncated_) {
      out.key("path_truncated").value(true);
    }
    out.key("size");
    entry.size_ ? out.value(*entry.size_) : out.null();
    out.key("kind").value(entry.kind_);
    out.key("change");
    entry.change_ ? out.value(std::string_view{&*entry.change_, 1}) : out.null();
    out.end_object();
    ++listed;
  }
  out.end_array().key("truncated").value(truncated).end_object();
  return finished(out);
}

/// The hunk of @p diff for @p path: from its `diff --git a/<path> b/<path>` line to the next file's. Empty when there is none.
auto hunk_of(std::string_view diff, std::string_view path) -> std::string {
  auto const header = std::format("diff --git a/{} b/{}\n", path, path);
  auto       start  = std::string_view::npos;
  if (diff.starts_with(header)) {
    start = 0;
  } else if (auto const found = diff.find(std::format("\n{}", header)); found != std::string_view::npos) {
    start = found + 1;
  }
  if (start == std::string_view::npos) {
    return {};
  }
  auto const next = diff.find("\ndiff --git ", start);
  return std::string{diff.substr(start, next == std::string_view::npos ? std::string_view::npos : next + 1 - start)};
}

/// The abbreviation of the object ids in @p hunk's `index` line, so a diff made now prints them alike.
auto abbreviation(std::string_view hunk) -> std::optional<std::size_t> {
  for (auto const line : std::views::split(hunk, '\n')) {
    auto const text = std::string_view{line.begin(), line.end()};
    if (text.starts_with("index ")) {
      auto const dots = text.find("..");
      if (dots != std::string_view::npos && dots > 6) {
        return dots - 6;
      }
      return std::nullopt;
    }
    if (text.starts_with("@@") || text.starts_with("Binary")) {
      break;
    }
  }
  return std::nullopt;
}

/// The bytes of the blob @p object (`<commit>:<path>`), as stored: `cat-file` runs no filter and no textconv.
auto blob_bytes(workspace_reach const& reach, worktree const& tree, std::string const& object)
    -> std::expected<std::optional<std::string>, wire::failure> {
  auto type = git(reach, tree, {"cat-file", "-t", object}, 64);
  if (!type) {
    return std::optional<std::string>{};
  }
  if (!type->out_.starts_with("blob")) {
    return refusal(wire::status::invalid, "the path is not a file at that version", "not_a_file");
  }
  auto sized = git(reach, tree, {"cat-file", "-s", object}, 64);
  auto size  = std::uint64_t{};
  if (!sized || std::from_chars(sized->out_.data(), sized->out_.data() + sized->out_.size(), size).ec != std::errc{}) {
    return std::optional<std::string>{};
  }
  if (size > workspace_max_file_bytes) {
    return refusal(wire::status::invalid, "the file is larger than 1 MiB", "too_large", size);
  }
  auto bytes = git(reach, tree, {"cat-file", "blob", object}, workspace_max_file_bytes + 1);
  if (!bytes || bytes->cut_) {
    return std::optional<std::string>{};
  }
  return std::optional{std::move(bytes->out_)};
}

auto version_answer(at_version const& joined, std::string const& path, std::string_view state)
    -> std::expected<std::string, wire::failure> {
  auto out = json::writer{};
  out.begin_object();
  write_path(out, path);
  out.key("state").value(state);
  write_at(out, joined);
  out.end_object();
  return finished(out);
}

auto version_file(workspace_reach const& reach, worktree const& tree, at_version const& joined, std::string const& path)
    -> std::expected<std::string, wire::failure> {
  // The spec file is the text the person read (ADR-0092), exact.
  if (path == joined.version_.content_.path_) {
    auto out = json::writer{};
    out.begin_object();
    write_path(out, path);
    out.key("state").value("exact").key("source").value("spec_version");
    write_at(out, joined);
    write_contents(out, joined.version_.content_.text_);
    out.end_object();
    return finished(out);
  }
  if (!joined.snapshot_) {
    return version_answer(joined, path, "no_snapshot");
  }
  auto const& snapshot = joined.snapshot_->content_;
  // Only a snapshot that is not truncated proves its file list complete (ADR-0103 section 4).
  if (snapshot.truncated_ || !has_commit(reach, tree, snapshot.base_commit_)) {
    return version_answer(joined, path, "not_recorded");
  }
  auto const listed = std::ranges::find_if(
      snapshot.files_, [&](store::snapshot_file const& file) { return !file.path_truncated_ && file.path_ == path; });
  auto source = std::string{};
  if (listed == snapshot.files_.end()) {
    source = std::format("{}:{}", snapshot.base_commit_, path);
  } else if (listed->status_ == 'D') {
    return refusal(wire::status::not_found, "the file was removed at that version");
  } else {
    auto const hunk = hunk_of(snapshot.diff_, path);
    if (hunk.empty() || !has_commit(reach, tree, snapshot.head_)) {
      return version_answer(joined, path, "not_recorded");
    }
    auto arguments = std::vector<std::string>{"diff",       "--no-ext-diff",   "--no-textconv",  "--no-renames",
                                              "--no-color", "--src-prefix=a/", "--dst-prefix=b/"};
    if (auto const abbrev = abbreviation(hunk)) {
      arguments.push_back(std::format("--abbrev={}", *abbrev));
    }
    arguments.insert(arguments.end(), {snapshot.base_commit_, snapshot.head_, "--", std::format(":(literal){}", path)});
    auto committed = git(reach, tree, std::move(arguments), diff_limit);
    if (!committed) {
      return version_answer(joined, path, "not_recorded");
    }
    if (committed->cut_ || changes::sanitize_utf8(committed->out_) != hunk) {
      // A change that was not committed at `head`: only its hunk is recorded.
      auto out = json::writer{};
      out.begin_object();
      write_path(out, path);
      out.key("state").value("diff_only");
      write_at(out, joined);
      out.key("diff").value(hunk);
      out.end_object();
      return finished(out);
    }
    source = std::format("{}:{}", snapshot.head_, path);
  }
  auto bytes = blob_bytes(reach, tree, source);
  if (!bytes) {
    return std::unexpected(std::move(bytes.error()));
  }
  if (!*bytes) {
    if (listed == snapshot.files_.end()) {
      return refusal(wire::status::not_found, "no such file at that version");
    }
    return version_answer(joined, path, "not_recorded");
  }
  auto out = json::writer{};
  out.begin_object();
  write_path(out, path);
  out.key("state").value("exact").key("source").value("git");
  write_at(out, joined);
  write_contents(out, **bytes);
  out.end_object();
  return finished(out);
}

} // namespace

auto workspace_operation(workspace_reach const& reach, std::string_view operation, std::string_view args_json)
    -> std::expected<std::string, wire::failure> {
  auto const is_tree = operation == workspace_tree_operation;
  if (!is_tree && operation != workspace_file_operation) {
    return refusal(wire::status::unsupported, std::format("no workspace operation {:?}", operation.substr(0, 64)));
  }
  auto args = parse_args(args_json, !is_tree);
  if (!args) {
    return std::unexpected(std::move(args.error()));
  }
  if (args->path_ && path_refused(*args->path_)) {
    return refusal(wire::status::invalid, "the path is empty, absolute, too long, or has a NUL, . or .. segment", "path_refused");
  }
  if (!reach.root_of_) {
    return refusal(wire::status::not_found, "no such run");
  }
  auto root = reach.root_of_(args->run_id_);
  if (!root) {
    return std::unexpected(std::move(root.error()));
  }
  auto const tree = find_worktree(reach, std::move(*root));
  if (!args->at_) {
    return is_tree ? live_tree(reach, tree) : live_file(reach, tree, *args->path_);
  }
  auto joined = resolve_version(reach, tree.root_run_id_, *args->at_);
  if (!joined) {
    return std::unexpected(std::move(joined.error()));
  }
  return is_tree ? version_tree(reach, tree, *joined) : version_file(reach, tree, *joined, *args->path_);
}

auto workspace_operations(std::filesystem::path const& database) -> std::vector<engine::transport::consumer_operation> {
  auto served = std::vector<engine::transport::consumer_operation>{};
  for (auto const name : {workspace_tree_operation, workspace_file_operation}) {
    served.push_back(engine::transport::consumer_operation{
        .name_    = std::string{name},
        .kind_    = engine::transport::operation_kind::read,
        .handler_ = [database, name](engine::transport::operation_context const& context,
                                     std::string_view args_json) -> std::expected<std::string, wire::failure> {
          auto reach     = workspace_reach{};
          reach.root_of_ = [&context](std::string_view run_id) -> std::expected<std::string, wire::failure> {
            auto run = context.owned_run(run_id);
            if (!run) {
              return std::unexpected(std::move(run.error()));
            }
            // A child's worktree is its root's, shared by the tree; the caller must own the root too (ADR-0103 section 2).
            auto root = context.owned_run(run->root_run_id_.empty() ? run->id_ : run->root_run_id_);
            if (!root) {
              return std::unexpected(std::move(root.error()));
            }
            return root->id_;
          };
          reach.open_store_ = [&database]() -> std::expected<std::optional<store::database>, wire::failure> {
            auto const where = store::environment_location(database);
            if (!where) {
              return std::optional<store::database>{};
            }
            auto opened = store::open_reader(*where, store::identity_of(database));
            if (!opened) {
              return refusal_of(opened.error());
            }
            if (!*opened) {
              return std::optional<store::database>{};
            }
            return std::optional{std::move((*opened)->connection_)};
          };
          return workspace_operation(reach, name, args_json);
        },
        .stream_ = {}});
  }
  return served;
}

} // namespace centurion::daemon
