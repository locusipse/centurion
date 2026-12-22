/// @file
/// @brief Centurion's own store of worktree states.
module centurion.capabilities.state_store;

import std;
import centurion.engine.telemetry;
import centurion.capabilities.git_sandbox;

namespace centurion::capabilities::state_store {

namespace otel = engine::telemetry;
namespace {

using namespace std::chrono_literals;

/// The tree of no file, which git knows without storing it.
constexpr auto empty_tree = std::string_view{"4b825dc642cb6eb9a060e54bf8d69288fbd48f0"};

/// The ids git is given for every state, so one state is the same commit every time.
constexpr auto identity_date = std::string_view{"2000-01-01T00:00:00+0000"};

/// git's refusal to run hooks or a file-system monitor, whatever the configuration says, and to open any transport.
auto hardened(std::vector<std::string> arguments) -> std::vector<std::string> {
  arguments.insert(arguments.begin(), {"-c", "protocol.allow=never", "-c", "core.hooksPath=/dev/null", "-c",
                                       "core.fsmonitor=false", "-c", "core.excludesFile=/dev/null"});
  return arguments;
}

auto commit_id(std::string_view text) -> bool {
  return text.size() == 40 && std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

auto commit_id(std::optional<std::string> const& text) -> bool {
  return text && commit_id(std::string_view{*text});
}

/// No variable of git's own, no configuration but the store's, and no object fetched from a promisor remote.
auto closed(environment base) -> environment {
  std::erase_if(base, [](auto const& entry) { return entry.first.starts_with("GIT_"); });
  base.emplace_back("GIT_TERMINAL_PROMPT", "0");
  base.emplace_back("GIT_CONFIG_GLOBAL", "/dev/null");
  base.emplace_back("GIT_CONFIG_NOSYSTEM", "1");
  base.emplace_back("GIT_NO_LAZY_FETCH", "1");
  return base;
}

/// Makes @p path a directory only its owner reaches, or finds it so already.
auto private_directory(std::filesystem::path const& path) -> bool {
  auto error = std::error_code{};
  std::filesystem::create_directories(path, error);
  if (error || !std::filesystem::is_directory(path, error)) {
    return false;
  }
  std::filesystem::permissions(path, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, error);
  return !error;
}

} // namespace

auto path_of(std::filesystem::path const& states_root, std::string_view root_run_id) -> std::filesystem::path {
  return states_root / (std::string{root_run_id} + ".git");
}

store::store(git_runner git, environment base, std::filesystem::path path)
    : _git(std::move(git)), _base(std::move(base)), _path(std::move(path)) {
}

auto store::path() const -> std::filesystem::path const& {
  return _path;
}

auto store::environment_for(std::filesystem::path const& worktree, std::filesystem::path const& index) const -> environment {
  auto out = closed(_base);
  // The store's own directory is the only place git may write besides the index: its temporary files, and Apple's tool
  // cache and the configuration home git looks in, which the owner's home does not provide here.
  auto const scratch = _path / "tmp";
  out.emplace_back("TMPDIR", scratch.string());
  out.emplace_back("xcrun_db", (scratch / "xcrun_db").string());
  out.emplace_back("XDG_CONFIG_HOME", (scratch / "config").string());
  out.emplace_back("GIT_DIR", _path.string());
  out.emplace_back("GIT_WORK_TREE", worktree.string());
  out.emplace_back("GIT_INDEX_FILE", index.string());
  for (auto const* who : {"AUTHOR", "COMMITTER"}) {
    out.emplace_back(std::format("GIT_{}_NAME", who), "Centurion");
    out.emplace_back(std::format("GIT_{}_EMAIL", who), "centurion@localhost");
    out.emplace_back(std::format("GIT_{}_DATE", who), std::string{identity_date});
  }
  return out;
}

auto store::borrowed() const -> std::vector<std::filesystem::path> {
  auto out = std::vector<std::filesystem::path>{};
  if (auto in = std::ifstream{_path / "objects" / "info" / "alternates"}) {
    for (auto line = std::string{}; std::getline(in, line);) {
      if (!line.empty()) {
        out.emplace_back(line);
      }
    }
  }
  return out;
}

auto store::run(std::vector<std::string> arguments, environment const& env, confinement const& allowed,
                std::chrono::milliseconds timeout) const -> std::optional<std::string> {
  auto error = std::error_code{};
  std::filesystem::create_directories(_path / "tmp", error);
  if (error) {
    return std::nullopt;
  }
  auto const done = _git(hardened(std::move(arguments)), env, timeout, allowed);
  return done && done->exit_ == 0 ? std::optional{done->out_} : std::nullopt;
}

auto store::run_reporting(std::vector<std::string> arguments, environment const& env, confinement const& allowed,
                          std::chrono::milliseconds timeout) const -> std::optional<git_result> {
  auto error = std::error_code{};
  std::filesystem::create_directories(_path / "tmp", error);
  if (error) {
    return std::nullopt;
  }
  return _git(hardened(std::move(arguments)), env, timeout, allowed);
}

auto store::store_only() const -> confinement {
  return confinement{.read_ = borrowed(), .write_ = {_path}, .files_ = {}};
}

auto store::record(std::filesystem::path const& worktree, std::filesystem::path const& index, std::string_view head,
                   std::string_view parent) const -> std::optional<std::string> {
  auto const began = std::chrono::system_clock::now();
  auto       made  = commit_state(worktree, index, head, parent);
  if (otel::installed()) {
    // The store is `<root run id>.git`: its span is a child of the root run's span, in its trace, and names no path.
    auto const root = _path.stem().string();
    auto const when = std::chrono::duration_cast<std::chrono::nanoseconds>(began.time_since_epoch()).count();
    otel::emit(otel::span{
        .trace_id_       = otel::trace_id_of(root),
        .span_id_        = otel::span_id_of(std::format("{}/{}", _path.string(), when), 0),
        .parent_span_id_ = otel::span_id_of(root, 0),
        .name_           = "centurion.state_store.commit",
        .kind_           = otel::span_kind::internal,
        .start_          = began,
        .end_            = std::chrono::system_clock::now(),
        .status_         = made ? otel::span_status::unset : otel::span_status::error,
        .attributes_ = {otel::attribute{.key_ = "root_run_id", .value_ = root},
                        otel::attribute{.key_   = "outcome",
                                        .value_ = std::string{!made ? "failed" : (*made == parent ? "unchanged" : "recorded")}},
                        // Every git command of the store runs through the runner under the confinement it names.
                        otel::attribute{.key_ = "sandbox", .value_ = std::string{git_sandbox::name()}}},
        .links_      = {}});
  }
  return made;
}

auto store::commit_state(std::filesystem::path const& worktree, std::filesystem::path const& index, std::string_view head,
                         std::string_view parent) const -> std::optional<std::string> {
  auto const env   = environment_for(worktree, index);
  auto const at    = worktree.string();
  auto       error = std::error_code{};
  auto const clear = [&] { std::filesystem::remove(index, error); };
  // Reads the worktree and the borrowed objects; writes the store (the blobs of what it adds) and the index.
  auto const allowed = confinement{.read_ =
                                       [&] {
                                         auto out = borrowed();
                                         out.push_back(worktree);
                                         return out;
                                       }(),
                                   .write_ = {_path},
                                   .files_ = {index}};
  clear();
  // The index starts as the HEAD's tree, so `add -A` also stages what the call deleted.
  auto const tree = commit_id(head) && commit_id(parent) && run({"-C", at, "read-tree", std::string{head}}, env, allowed) &&
                            run({"-C", at, "add", "-A"}, env, allowed, 120s)
                        ? run({"-C", at, "write-tree"}, env, allowed)
                        : std::nullopt;
  clear();
  if (!commit_id(tree)) {
    return std::nullopt;
  }
  auto const base = run({"-C", at, "rev-parse", std::string{parent} + "^{tree}"}, env, allowed);
  if (!commit_id(base)) {
    return std::nullopt;
  }
  if (*tree == *base) {
    return std::string{parent};
  }
  auto const commit = run(
      {"-C", at, "commit-tree", "--no-gpg-sign", *tree, "-p", std::string{parent}, "-m", "Centurion: the state of a worktree"},
      env, allowed);
  return commit_id(commit) ? commit : std::nullopt;
}

auto store::restore(std::filesystem::path const& worktree, std::filesystem::path const& index, std::string_view from,
                    std::string_view state) const -> bool {
  if (from == state) {
    return true;
  }
  auto const env   = environment_for(worktree, index);
  auto const at    = worktree.string();
  auto       error = std::error_code{};
  std::filesystem::remove(index, error);
  // The merge rewrites the worktree, so this git also writes it. The store itself is only read (its objects and the borrowed
  // ones): a link swapped into the worktree while it writes must not reach the store's configuration, which names the
  // filters and merge drivers the host runs later, outside any profile. Its temporary files are the one place it writes.
  auto const allowed = confinement{.read_ =
                                       [&] {
                                         auto out = borrowed();
                                         out.push_back(_path);
                                         return out;
                                       }(),
                                   .write_ = {_path / "tmp", worktree},
                                   .files_ = {index}};
  // The refresh gives each file of the worktree its stat data, so the merge sees them as unchanged from FROM.
  auto const done = run({"-C", at, "read-tree", std::string{from}}, env, allowed) &&
                    run({"-C", at, "update-index", "-q", "--refresh"}, env, allowed) &&
                    run({"-C", at, "read-tree", "-m", "-u", std::string{from}, std::string{state}}, env, allowed, 120s);
  std::filesystem::remove(index, error);
  return done;
}

auto store::lookup_environment() const -> environment {
  auto out = closed(_base);
  out.emplace_back("GIT_DIR", _path.string());
  out.emplace_back("TMPDIR", (_path / "tmp").string());
  out.emplace_back("xcrun_db", (_path / "tmp" / "xcrun_db").string());
  out.emplace_back("XDG_CONFIG_HOME", (_path / "tmp" / "config").string());
  return out;
}

auto store::point(std::string_view ref, std::string_view commit) const -> bool {
  return commit_id(commit) && ref.starts_with("refs/") &&
         run({"-C", _path.string(), "update-ref", std::string{ref}, std::string{commit}}, lookup_environment(),
             confinement{.read_ = borrowed(), .write_ = {_path}, .files_ = {}});
}

auto store::resolve(std::string_view ref) const -> std::optional<std::string> {
  if (!ref.starts_with("refs/")) {
    return std::nullopt;
  }
  auto found = run({"-C", _path.string(), "rev-parse", "--verify", "--quiet", std::format("{}^{{commit}}", ref)},
                   lookup_environment(), confinement{.read_ = borrowed(), .write_ = {_path}, .files_ = {}});
  return commit_id(found) ? found : std::nullopt;
}

auto store::fetch(std::filesystem::path const& from, std::string_view source_ref, std::string_view ref) const -> bool {
  if (!from.is_absolute() || !source_ref.starts_with("refs/") || !ref.starts_with("refs/")) {
    return false;
  }
  // The other store is read, and so are the objects it borrows; the pack git writes goes into this store.
  auto reads = borrowed();
  reads.push_back(from);
  if (auto in = std::ifstream{from / "objects" / "info" / "alternates"}) {
    for (auto line = std::string{}; std::getline(in, line);) {
      if (std::filesystem::path{line}.is_absolute()) {
        reads.emplace_back(line);
      }
    }
  }
  // The one transport git may open is the local one, to the other store; every other stays refused.
  return run({"-c", "protocol.file.allow=always", "-C", _path.string(), "fetch", "--quiet", "--no-tags", from.string(),
              std::format("+{}:{}", source_ref, ref)},
             lookup_environment(), confinement{.read_ = std::move(reads), .write_ = {_path}, .files_ = {}}, 120s)
      .has_value();
}

auto store::repository_has(std::string_view commit) const -> bool {
  auto const objects = borrowed();
  if (!commit_id(commit) || objects.empty()) {
    return false;
  }
  auto env = lookup_environment();
  env.emplace_back("GIT_OBJECT_DIRECTORY", objects.front().string());
  return run({"-C", _path.string(), "cat-file", "-e", std::format("{}^{{commit}}", commit)}, env,
             confinement{.read_ = objects, .write_ = {_path}, .files_ = {}})
      .has_value();
}

auto store::merge(std::string_view base, std::string_view ours, std::string_view theirs) const -> std::optional<merged> {
  if (!commit_id(base) || !commit_id(ours) || !commit_id(theirs)) {
    return std::nullopt;
  }
  // The attributes come from the empty tree: the store has no `HEAD`, so none are read from the store, and none from a state,
  // whose
  // `.gitattributes` could ask for a driver that makes a conflict clean. `-z` prints the tree and the paths NUL-ended, unquoted.
  auto const done = run_reporting({"-c", "attr.tree=" + std::string{empty_tree}, "-c", "core.attributesFile=/dev/null", "-C",
                                   _path.string(), "merge-tree", "--write-tree", "-z", "--name-only", "--no-messages",
                                   "--merge-base=" + std::string{base}, std::string{ours}, std::string{theirs}},
                                  lookup_environment(), store_only(), 120s);
  if (!done || (done->exit_ != 0 && done->exit_ != 1)) {
    return std::nullopt;
  }
  auto fields = std::vector<std::string>{};
  for (auto const part : std::views::split(std::string_view{done->out_}, '\0')) {
    fields.emplace_back(part.begin(), part.end());
  }
  if (fields.empty() || !commit_id(std::string_view{fields.front()})) {
    return std::nullopt;
  }
  auto out = merged{.tree_ = std::move(fields.front()), .clean_ = done->exit_ == 0, .conflicts_ = {}};
  for (auto at = std::size_t{1}; at < fields.size(); ++at) {
    if (!fields[at].empty()) {
      out.conflicts_.push_back(std::move(fields[at]));
    }
  }
  if (out.clean_ && !out.conflicts_.empty()) {
    return std::nullopt;
  }
  return out;
}

auto store::commit(std::string_view tree, std::vector<std::string> const& parents) const -> std::optional<std::string> {
  if (!commit_id(tree) ||
      !std::ranges::all_of(parents, [](std::string const& each) { return commit_id(std::string_view{each}); })) {
    return std::nullopt;
  }
  auto arguments = std::vector<std::string>{"-C", _path.string(), "commit-tree", "--no-gpg-sign", std::string{tree}};
  for (auto const& parent : parents) {
    arguments.push_back("-p");
    arguments.push_back(parent);
  }
  arguments.insert(arguments.end(), {"-m", "Centurion: the state of a worktree"});
  auto env = lookup_environment();
  for (auto const* who : {"AUTHOR", "COMMITTER"}) {
    env.emplace_back(std::format("GIT_{}_NAME", who), "Centurion");
    env.emplace_back(std::format("GIT_{}_EMAIL", who), "centurion@localhost");
    env.emplace_back(std::format("GIT_{}_DATE", who), std::string{identity_date});
  }
  auto const made = run(std::move(arguments), env, store_only());
  return commit_id(made) ? made : std::nullopt;
}

auto store::tree_of(std::string_view commit) const -> std::optional<std::string> {
  if (!commit_id(commit)) {
    return std::nullopt;
  }
  auto const found = run({"-C", _path.string(), "rev-parse", "--verify", "--quiet", std::format("{}^{{tree}}", commit)},
                         lookup_environment(), store_only());
  return commit_id(found) ? found : std::nullopt;
}

auto store::parents_of(std::string_view commit) const -> std::optional<std::vector<std::string>> {
  if (!commit_id(commit)) {
    return std::nullopt;
  }
  // `rev-list --parents -n 1` prints the commit and then its parents on one line.
  auto const line =
      run({"-C", _path.string(), "rev-list", "--parents", "-n", "1", std::string{commit}}, lookup_environment(), store_only());
  if (!line) {
    return std::nullopt;
  }
  auto words = std::vector<std::string>{};
  for (auto const part : std::views::split(std::string_view{*line}, ' ')) {
    words.emplace_back(part.begin(), part.end());
  }
  if (words.empty() || words.front() != commit ||
      !std::ranges::all_of(words, [](std::string const& each) { return commit_id(std::string_view{each}); })) {
    return std::nullopt;
  }
  words.erase(words.begin());
  return words;
}

auto store::changed(std::string_view from, std::string_view to) const -> std::optional<std::size_t> {
  if (!commit_id(from) || !commit_id(to)) {
    return std::nullopt;
  }
  auto const names =
      run({"-C", _path.string(), "diff-tree", "-r", "--name-only", "-z", "--no-renames", std::string{from}, std::string{to}},
          lookup_environment(), store_only());
  if (!names) {
    return std::nullopt;
  }
  return static_cast<std::size_t>(
      std::ranges::count_if(std::views::split(std::string_view{*names}, '\0'), [](auto part) { return !part.empty(); }));
}

auto open(git_runner git, environment base, std::filesystem::path const& states_root, std::string_view root_run_id,
          std::filesystem::path const& objects) -> std::optional<store> {
  auto const path       = path_of(states_root, root_run_id);
  auto const wanted     = objects.string() + "\n";
  auto const alternates = path / "objects" / "info" / "alternates";
  auto       error      = std::error_code{};
  if (!objects.is_absolute() || !private_directory(states_root)) {
    return std::nullopt;
  }
  if (!std::filesystem::exists(path, error)) {
    auto const env = closed(base);
    if (auto const made = git(hardened({"init", "--bare", "--quiet", "--template=", path.string()}), env, 30s,
                              confinement{.read_ = {}, .write_ = {path}, .files_ = {}});
        !made || made->exit_ != 0) {
      return std::nullopt;
    }
    std::filesystem::permissions(path, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, error);
    std::filesystem::create_directories(alternates.parent_path(), error);
    auto out = std::ofstream{alternates};
    out << wanted;
    if (!out.flush() || error) {
      return std::nullopt;
    }
  }
  // An existing store must already borrow this repository's objects and nothing else.
  auto text = std::string{};
  if (auto in = std::ifstream{alternates}) {
    text.assign(std::istreambuf_iterator<char>{in}, {});
  }
  if (text != wanted) {
    return std::nullopt;
  }
  return store{std::move(git), std::move(base), path};
}

} // namespace centurion::capabilities::state_store
