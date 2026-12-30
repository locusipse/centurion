/// @file
/// @brief The list of changes, the judging of a workflow against it, and the account of a release's differences.
module;

module centurion.host.tool_changes;

import std;
import centurion.engine.json;

namespace centurion::host::tool_changes {

namespace {

// The text of src/tools/changes.json, written into a generated source by CMake.
extern "C" char const centurion_host_changes_json[];
// And its length in bytes.
extern "C" unsigned long const centurion_host_changes_json_size;

namespace fs   = std::filesystem;
namespace json = engine::json;

// The first release after which a tool may go only when an earlier release announced it: the earlier form of the manifest
// went without notice, because no release before knew another form.
constexpr auto notice_from = std::string_view{"0.5.0"};

constexpr auto kinds   = std::array<std::string_view, 6>{"activity", "capability", "library", "bundle", "surface", "manifest"};
constexpr auto changes = std::array<std::string_view, 5>{"added", "changed", "split", "announced", "removed"};

auto text_of(json::value const& element, std::string_view key) -> std::string {
  auto const member = element.at_key(key);
  return member ? std::string{member->get<std::string_view>().value_or("")} : std::string{};
}

// The most one file, one bundle's Lua and one bundle's folder may hold.
constexpr auto largest_file   = std::uintmax_t{1} << 20U;
constexpr auto largest_bundle = std::size_t{8} << 20U;
constexpr auto most_entries   = std::size_t{10'000};

// The text of a regular file of at most 1 MiB, or why it is not read; @p name is what the message calls it.
auto read_limited(std::filesystem::path const& file, std::string_view name) -> std::expected<std::string, std::string> {
  auto status = std::error_code{};
  if (!fs::is_regular_file(file, status)) {
    return std::unexpected(std::format("{} cannot be read", name));
  }
  auto const size = fs::file_size(file, status);
  if (!status && size > largest_file) {
    return std::unexpected(std::format("{} is larger than 1 MiB, which the check does not read", name));
  }
  auto in = std::ifstream{file, std::ios::binary};
  if (status || !in) {
    return std::unexpected(std::format("{} cannot be read", name));
  }
  return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

auto parse_entry(json::value const& element, std::size_t index) -> std::expected<entry, std::string> {
  auto const broken = [&](std::string_view why) { return std::unexpected(std::format("entries[{}]: {}", index, why)); };
  auto const object = element.get_object();
  if (!object) {
    return broken("an entry is an object");
  }
  auto out   = entry{};
  auto given = false;
  for (auto const [key, value] : *object) {
    auto const text  = [&] { return std::string{value.get<std::string_view>().value_or("")}; };
    auto const names = [&](std::vector<std::string>& into) {
      if (auto const array = value.get_array()) {
        for (auto const each : *array) {
          into.emplace_back(each.get<std::string_view>().value_or(""));
        }
      }
      return !into.empty() && !std::ranges::contains(into, std::string{});
    };
    auto const flag = [&](bool& into) {
      auto const read = value.get<bool>();
      into            = read.value_or(false);
      return static_cast<bool>(read);
    };
    auto fine = true;
    if (key == "tool") {
      out.tool_ = text();
    } else if (key == "kind") {
      out.kind_ = text();
    } else if (key == "change") {
      out.change_ = text();
    } else if (key == "in") {
      out.in_ = text();
    } else if (key == "announced_in") {
      out.announced_in_ = text();
    } else if (key == "what") {
      out.what_ = text();
    } else if (key == "digest") {
      out.digest_ = text();
    } else if (key == "replaced_by") {
      fine = names(out.replaced_by_);
    } else if (key == "instead_of") {
      fine = names(out.instead_of_);
    } else if (key == "unless_listed") {
      fine = names(out.unless_listed_);
    } else if (key == "must_change") {
      fine  = flag(out.must_change_);
      given = true;
    } else if (key == "unseen") {
      fine = flag(out.unseen_);
    } else {
      return broken(std::format("unknown key '{}'", std::string_view{key}));
    }
    if (!fine) {
      return broken(std::format("{} has the wrong form", std::string_view{key}));
    }
  }
  if (out.tool_.empty() || out.in_.empty() || out.what_.empty() || !given) {
    return broken("an entry has tool, kind, change, in, must_change and what");
  }
  if (!std::ranges::contains(kinds, out.kind_)) {
    return broken(std::format("kind '{}' is not one of activity, capability, library, bundle, surface, manifest", out.kind_));
  }
  if (!std::ranges::contains(changes, out.change_)) {
    return broken(std::format("change '{}' is not one of added, changed, split, announced, removed", out.change_));
  }
  return out;
}

auto parse_rule(json::value const& element) -> std::optional<use_rule> {
  auto out = use_rule{
      .tool_ = text_of(element, "tool"), .argument_ = 0, .field_ = text_of(element, "field"), .is_ = text_of(element, "is")};
  if (auto const argument = element.at_key("argument")) {
    out.argument_ = static_cast<int>(argument->get<std::int64_t>().value_or(-1));
  }
  if (auto const thunks = element.at_key("thunks")) {
    out.thunks_ = thunks->get<bool>().value_or(false);
  }
  auto const decided = out.argument_ > 0 || out.thunks_;
  if (out.tool_.empty() || out.argument_ < 0 || decided == out.is_.empty() || (out.thunks_ && out.field_.empty())) {
    return std::nullopt;
  }
  return out;
}

auto numbers(std::string_view release) -> std::vector<std::uint64_t> {
  auto out = std::vector<std::uint64_t>{};
  for (auto const part : std::views::split(release, '.')) {
    auto const text  = std::string_view{part};
    auto       value = std::uint64_t{0};
    std::from_chars(text.data(), text.data() + text.size(), value);
    out.push_back(value);
  }
  return out;
}

} // namespace

auto built_in_text() -> std::string_view {
  return {centurion_host_changes_json, centurion_host_changes_json_size};
}

auto parse_list(std::string_view text, change_list const* fallback) -> std::expected<change_list, std::string> {
  auto const document = json::document::parse(text);
  if (!document) {
    return std::unexpected("the list of changes is not JSON");
  }
  auto const root    = document->root();
  auto const version = root.at_key("schema_version").and_then([](json::value v) { return v.get<std::int64_t>(); }).value_or(0);
  auto const entries = root.at_key("entries").and_then([](json::value v) { return v.get_array(); });
  if (version != 1 || !entries) {
    return std::unexpected(R"(the list of changes is {"schema_version":1,"entries":[...]}, with an optional "library")");
  }
  auto out = change_list{};
  for (auto const each : *entries) {
    auto parsed = parse_entry(each, out.entries_.size());
    if (!parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
    out.entries_.push_back(std::move(*parsed));
  }
  if (auto const library = root.at_key("library").and_then([](json::value v) { return v.get_object(); })) {
    for (auto const [name, rules] : *library) {
      auto const array = rules.get_array();
      if (!array) {
        return std::unexpected(std::format("library.{}: a list of tools", std::string_view{name}));
      }
      auto& into = out.library_[std::string{name}];
      for (auto const each : *array) {
        auto rule = parse_rule(each);
        if (!rule) {
          return std::unexpected(std::format("library.{}: a tool with what decides it", std::string_view{name}));
        }
        into.push_back(std::move(*rule));
      }
    }
  } else if (fallback != nullptr) {
    out.library_ = fallback->library_;
  }
  return out;
}

auto built_in() -> std::expected<change_list, std::string> {
  return parse_list(built_in_text());
}

auto reached(std::string_view release, std::string_view current) -> bool {
  return numbers(release) <= numbers(current);
}

auto judge(reading const& read, change_list const& list, std::string_view current) -> std::vector<finding> {
  auto       out    = std::vector<finding>{};
  auto const use_of = [&](std::string_view tool) -> use const* {
    auto const found = std::ranges::find(read.uses_, tool, &use::tool_);
    return found == read.uses_.end() ? nullptr : &*found;
  };
  // Of the children an entry names, those the workflow starts and does not list.
  auto const unlisted = [&](entry const& each) {
    auto out = std::vector<std::string>{};
    for (auto const& child : each.unless_listed_) {
      if (use_of(child) != nullptr && !std::ranges::contains(read.children_, child)) {
        out.push_back(child);
      }
    }
    return out;
  };
  auto const asks   = [](entry const& each) { return each.change_ != "added" && each.must_change_; };
  auto const needed = [&](entry const& each) { return asks(each) && (each.unless_listed_.empty() || !unlisted(each).empty()); };
  // What could not be read may start any of them.
  auto const could = [&](entry const& each) {
    return asks(each) && (each.unless_listed_.empty() || std::ranges::any_of(each.unless_listed_, [&](std::string const& child) {
                            return !std::ranges::contains(read.children_, child);
                          }));
  };
  auto       said     = std::set<std::pair<std::string, std::string>>{};
  auto const reported = [&](std::string_view tool, std::string_view what) {
    return said.contains({std::string{tool}, std::string{what}});
  };
  for (auto const& each : list.entries_) {
    if (each.change_ == "added") {
      for (auto const& old : each.instead_of_) {
        if (auto const* found = use_of(old);
            found != nullptr && use_of(each.tool_) == nullptr && !reported(each.tool_, "could_use")) {
          said.emplace(each.tool_, "could_use");
          out.push_back({.finding_     = "could_use",
                         .tool_        = each.tool_,
                         .before_      = {},
                         .stops_       = false,
                         .what_        = each.what_,
                         .where_       = found->where_,
                         .replaced_by_ = {}});
        }
      }
    } else if (needed(each) && !reported(each.tool_, "must_change")) {
      if (auto const* found = use_of(each.tool_)) {
        auto missing = unlisted(each);
        said.emplace(each.tool_, "must_change");
        out.push_back({.finding_     = "must_change",
                       .tool_        = each.tool_,
                       .before_      = each.in_,
                       .stops_       = reached(each.in_, current),
                       .what_        = each.what_,
                       .where_       = found->where_,
                       .replaced_by_ = missing.empty() ? each.replaced_by_ : std::move(missing)});
      }
    }
  }
  for (auto const& unclear : read.doubts_) {
    auto may = std::vector<std::string>{};
    for (auto const& each : list.entries_) {
      if (could(each) && !reported(each.tool_, "must_change") &&
          (std::ranges::contains(unclear.kinds_, each.kind_) || std::ranges::contains(unclear.tools_, each.tool_)) &&
          !std::ranges::contains(may, each.tool_)) {
        may.push_back(each.tool_);
      }
    }
    // Said also when no listed tool could be behind it: what is not read is never fine.
    auto first = may.empty() ? std::string{} : may.front();
    out.push_back({.finding_     = "cannot_tell",
                   .tool_        = std::move(first),
                   .before_      = {},
                   .stops_       = false,
                   .what_        = unclear.why_,
                   .where_       = unclear.where_,
                   .replaced_by_ = std::move(may)});
  }
  return out;
}

auto read_bundle(std::filesystem::path const& directory) -> std::expected<bundle_text, std::string> {
  auto const manifest = read_limited(directory / "bundle.json", "bundle.json");
  if (!manifest) {
    return std::unexpected(manifest.error());
  }
  auto out = bundle_text{
      .directory_ = directory, .name_ = directory.filename().string(), .version_ = 0, .manifest_ = *manifest, .files_ = {}};
  auto entry = std::string{};
  if (auto const document = json::document::parse(*manifest)) {
    auto const root = document->root();
    if (auto name = text_of(root, "name"); !name.empty()) {
      out.name_ = std::move(name);
    }
    out.version_ = root.at_key("version").and_then([](json::value v) { return v.get<std::uint64_t>(); }).value_or(0);
    entry        = fs::path{text_of(root, "entry")}.lexically_normal().generic_string();
  }
  auto       status = std::error_code{};
  auto const root   = fs::weakly_canonical(directory, status);
  auto       total  = std::size_t{0};
  auto       seen   = std::size_t{0};
  for (auto walk = fs::recursive_directory_iterator{directory, status}; !status && walk != fs::recursive_directory_iterator{};
       walk.increment(status)) {
    if (++seen > most_entries) {
      return std::unexpected(
          std::format("the folder holds more than {} files and folders, which the check does not read", most_entries));
    }
    auto       ignored = std::error_code{};
    auto const name    = walk->path().lexically_relative(directory).generic_string();
    if (walk->is_directory(ignored) || (!name.ends_with(".lua") && name != entry)) {
      continue;
    }
    // As the engine does at install: what a link leads to stays in the folder.
    if (walk->is_symlink(ignored)) {
      auto const real = fs::weakly_canonical(walk->path(), ignored);
      if (!ignored && *real.lexically_relative(root).begin() == "..") {
        return std::unexpected(std::format("{} resolves outside the bundle's folder", name));
      }
    }
    auto text = read_limited(walk->path(), name);
    if (!text) {
      return std::unexpected(text.error());
    }
    total += text->size();
    if (total > largest_bundle) {
      return std::unexpected("its Lua files hold more than 8 MiB together, which the check does not read");
    }
    out.files_.push_back({.path_ = name, .text_ = std::move(*text)});
  }
  if (status) {
    return std::unexpected(std::format("the folder cannot be read: {}", status.message()));
  }
  std::ranges::sort(out.files_, {}, &lua_file::path_);
  return out;
}

auto bundle_folders(std::filesystem::path const& folder) -> std::expected<std::vector<std::filesystem::path>, std::string> {
  auto status = std::error_code{};
  if (fs::exists(folder / "bundle.json", status)) {
    return std::vector<fs::path>{folder};
  }
  auto found = std::vector<fs::path>{};
  auto walk  = fs::directory_iterator{folder, status};
  for (; !status && walk != fs::directory_iterator{}; walk.increment(status)) {
    auto ignored = std::error_code{};
    if (walk->is_directory(ignored) && fs::exists(walk->path() / "bundle.json", ignored)) {
      found.push_back(walk->path());
    }
  }
  if (status) {
    return std::unexpected(std::format("cannot be read: {}", status.message()));
  }
  if (found.empty()) {
    return std::unexpected("holds no bundle.json, and no folder in it does");
  }
  std::ranges::sort(found);
  return found;
}

auto write_released(std::string_view release, served_tools const& tools, change_list const& list) -> std::string {
  auto announced = std::set<std::string, std::less<>>{};
  for (auto const& each : list.entries_) {
    if (each.change_ == "announced" && !reached(each.in_, release)) {
      announced.insert(each.tool_);
    }
  }
  auto out = std::format("{{\n  \"release\": \"{}\",\n  \"announced\": [", release);
  for (auto comma = std::string_view{}; auto const& tool : announced) {
    out += std::format("{}\"{}\"", comma, tool);
    comma = ", ";
  }
  out += "],\n  \"tools\": {";
  auto kind = std::string{};
  for (auto const& [at, digest] : tools) {
    // Names and digests hold no character JSON escapes.
    if (at.first != kind) {
      out += std::format("{}\n    \"{}\": {{\n", kind.empty() ? "" : "\n    },", at.first);
      kind = at.first;
    } else {
      out += ",\n";
    }
    out += std::format("      \"{}\": \"{}\"", at.second, digest);
  }
  out += kind.empty() ? "}\n}\n" : "\n    }\n  }\n}\n";
  return out;
}

auto unaccounted(served_tools const& served, std::string_view released, change_list const& list, std::string_view current)
    -> std::vector<std::string> {
  auto const shape    = std::vector<std::string>{R"(released.json is {"release":"…","tools":{…}})"};
  auto const document = json::document::parse(released);
  if (!document) {
    return shape;
  }
  auto const release = text_of(document->root(), "release");
  auto const groups  = document->root().at_key("tools").and_then([](json::value v) { return v.get_object(); });
  if (release.empty() || !groups) {
    return shape;
  }
  auto before = served_tools{};
  for (auto const [kind, group] : *groups) {
    if (auto const members = group.get_object()) {
      for (auto const [name, digest] : *members) {
        before.emplace(std::pair{std::string{kind}, std::string{name}}, digest.get<std::string_view>().value_or(""));
      }
    }
  }
  // What the last release said would go: only that counts as notice.
  auto announced = std::set<std::string, std::less<>>{};
  if (auto const said = document->root().at_key("announced").and_then([](json::value v) { return v.get_array(); })) {
    for (auto const tool : *said) {
      announced.emplace(tool.get<std::string_view>().value_or(""));
    }
  }
  auto fresh = std::vector<entry const*>{};
  auto out   = std::vector<std::string>{};
  for (auto const& each : list.entries_) {
    if (!reached(each.in_, release)) {
      fresh.push_back(&each);
      if (each.change_ != "announced" && !reached(each.in_, current)) {
        out.push_back(std::format("{}: its entry is for {}, after this build's {}", each.tool_, each.in_, current));
      }
    }
  }
  // A tool that goes is announced by a release that is out before the one it goes in.
  for (auto const* each : fresh) {
    if ((each->change_ == "removed" || each->change_ == "split") && !reached(each->in_, notice_from) &&
        (!announced.contains(each->tool_) || each->announced_in_.empty() || !reached(each->announced_in_, release))) {
      out.push_back(std::format("{}: it goes in {}, and no release up to {} announced that: a release needs an "
                                "\"announced\" entry first, and then this one \"announced_in\"",
                                each->tool_, each->in_, release));
    }
  }
  auto const covered = [&](auto const& how) { return std::ranges::any_of(fresh, how); };
  for (auto const& [at, digest] : served) {
    auto const& [kind, name] = at;
    auto const old           = before.find(at);
    if (old == before.end()) {
      if (!covered([&](entry const* e) {
            return (e->kind_ == kind && e->tool_ == name && e->change_ != "removed") ||
                   std::ranges::contains(e->replaced_by_, name);
          })) {
        out.push_back(std::format("{} {} is new and has no entry", kind, name));
      }
    } else if (old->second != digest && !covered([&](entry const* e) {
                 return e->kind_ == kind && e->tool_ == name && e->change_ == "changed" && e->digest_ == digest;
               })) {
      out.push_back(std::format(R"({} {} changed and has no entry "changed" with "digest": "{}")", kind, name, digest));
    }
  }
  for (auto const& [at, digest] : before) {
    auto const& [kind, name] = at;
    if (!served.contains(at) && !covered([&](entry const* e) {
          return e->kind_ == kind && e->tool_ == name && (e->change_ == "removed" || e->change_ == "split");
        })) {
      out.push_back(std::format("{} {} is gone and has no entry", kind, name));
    }
  }
  // Every entry since the release says something the build shows, unless it says that it cannot.
  auto const differs = [&](std::string const& kind, std::string const& name) {
    auto const at  = std::pair{kind, name};
    auto const old = before.find(at);
    auto const now = served.find(at);
    return (old == before.end()) != (now == served.end()) || (old != before.end() && old->second != now->second);
  };
  for (auto const* each : fresh) {
    for (auto const& other : each->replaced_by_) {
      if (each->change_ != "announced" && !served.contains({each->kind_, other})) {
        out.push_back(std::format("{}: replaced_by {} is not served", each->tool_, other));
      }
    }
    if (each->change_ == "announced" || each->unseen_) {
      continue;
    }
    auto const function = each->kind_ == "library" && each->change_ == "changed" && each->tool_.starts_with("wf.");
    auto const backed   = function ? served.contains({each->kind_, each->tool_}) && differs("library", "centurion.workflow")
                                   : differs(each->kind_, each->tool_);
    auto const right    = each->change_ == "added"     ? served.contains({each->kind_, each->tool_})
                          : each->change_ == "removed" ? !served.contains({each->kind_, each->tool_})
                                                       : true;
    if (!backed || !right) {
      out.push_back(std::format("{}: its entry \"{}\" shows in no difference from {}", each->tool_, each->change_, release));
    }
  }
  return out;
}

} // namespace centurion::host::tool_changes
