/// @file
/// @brief Implements the workflow folders.
module centurion.host.workflow_folders;

import std;
import centurion.config;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::host::workflow_folders {

namespace {

namespace fs = std::filesystem;

constexpr auto manifest_file = std::string_view{"bundle.json"};

auto lower_or_digit(char c) -> bool {
  return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

auto read_text(fs::path const& path) -> std::optional<std::string> {
  auto status = std::error_code{};
  if (!fs::is_regular_file(path, status)) {
    return std::nullopt;
  }
  auto in = std::ifstream{path, std::ios::binary};
  if (!in) {
    return std::nullopt;
  }
  return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

auto todo_line(fs::path const& file, std::span<std::string const> fields) -> std::string {
  auto line = std::format("{}: ", file.string());
  for (auto const& field : fields) {
    line += std::format("{} still says TODO; ", field);
  }
  return line + "fill it in before installing";
}

// Whether the real path of @p path is below the real path @p root.
auto stays_in(fs::path const& root, fs::path const& path) -> bool {
  auto       failure  = std::error_code{};
  auto const real     = fs::canonical(path, failure);
  auto const relative = real.lexically_relative(root);
  return !failure && !relative.empty() && *relative.begin() != "..";
}

// The prefix `workflows.json` declares, or what is wrong with the file.
auto read_prefix(fs::path const& directory) -> std::expected<std::string, std::string> {
  auto const file = directory / declaration_file;
  auto const text = read_text(file);
  if (!text) {
    return std::unexpected(std::format("{} is missing or cannot be read; a folder declares its prefix there", file.string()));
  }
  auto const shape    = std::format(R"({} must be {{"schema_version":1,"prefix":"<prefix>"}})", file.string());
  auto const document = engine::json::document::parse(*text);
  if (!document) {
    return std::unexpected(shape);
  }
  auto const object = document->root().get_object();
  if (!object) {
    return std::unexpected(shape);
  }
  auto version = false;
  auto prefix  = std::string{};
  for (auto const [key, element] : *object) {
    if (key == "schema_version") {
      auto const value = element.get<std::int64_t>();
      version          = value && *value == 1;
    } else if (key == "prefix") {
      if (auto value = element.get<std::string>()) {
        prefix = std::move(*value);
      }
    } else {
      return std::unexpected(shape);
    }
  }
  if (!version || prefix.empty()) {
    return std::unexpected(shape);
  }
  if (!valid_prefix(prefix)) {
    return std::unexpected(
        std::format("{}: the prefix '{}' is not a lower-case letter then up to 31 of a-z, 0-9 and '-'", file.string(), prefix));
  }
  return prefix;
}

auto read_workflow(fs::path const& root, fs::path const& directory, std::string const& prefix, std::string const& label)
    -> workflow {
  auto       found = workflow{.name_ = {}, .version_ = 0, .directory_ = directory, .label_ = label, .problems_ = {}};
  auto const file  = directory / manifest_file;
  // A link to nothing, or a directory that cannot be entered.
  auto unreachable = std::error_code{};
  static_cast<void>(fs::canonical(file, unreachable));
  if (unreachable) {
    found.problems_.push_back(std::format("{} cannot be read: {}", file.string(), unreachable.message()));
    return found;
  }
  if (!stays_in(root, file)) {
    found.problems_.push_back(std::format("{} resolves outside its folder", file.string()));
    return found;
  }
  auto const text = read_text(file);
  if (!text) {
    found.problems_.push_back(std::format("{} cannot be read", file.string()));
    return found;
  }
  // A manifest that is refused still has its name, so that `workflow install` and a start by name say why.
  auto const name_refused = [&] {
    auto const document = engine::json::document::parse(*text);
    if (!document) {
      return;
    }
    auto const name = document->root().at_key("name").and_then([](engine::json::value v) { return v.get<std::string_view>(); });
    auto const version =
        document->root().at_key("version").and_then([](engine::json::value v) { return v.get<std::uint64_t>(); });
    if (name && version && valid_name(*name)) {
      found.name_    = std::format("{}/{}", prefix, *name);
      found.version_ = *version;
    }
  };
  // Said before the manifest is judged: the converter's placeholders are not all of the fields' types.
  if (auto const fields = unfilled_fields(*text); !fields.empty()) {
    name_refused();
    found.problems_.push_back(todo_line(file, fields));
    return found;
  }
  auto const manifest = engine::runtime::parse_bundle_manifest(*text, convert_command, directory.string());
  if (!manifest) {
    name_refused();
    found.problems_.push_back(std::format("{}: {}", file.string(), manifest.error().message()));
    return found;
  }
  if (!valid_name(manifest->name_)) {
    found.problems_.push_back(
        std::format("{}: the name '{}' is not a lower-case letter or digit then up to 63 of a-z, 0-9, '.', '_' and '-'",
                    file.string(), manifest->name_));
    return found;
  }
  found.name_    = std::format("{}/{}", prefix, manifest->name_);
  found.version_ = manifest->version_;
  if (auto const whole = engine::runtime::read_bundle(directory, convert_command); !whole) {
    found.problems_.push_back(std::format("{}: {}", directory.string(), whole.error().message()));
  }
  return found;
}

void read_folder(folder& listed, fs::path const& root, std::vector<workflow>& into) {
  auto prefix = read_prefix(root);
  if (!prefix) {
    listed.problems_.push_back(std::move(prefix.error()));
    return;
  }
  listed.prefix_   = std::move(*prefix);
  auto directories = std::vector<fs::path>{};
  auto failure     = std::error_code{};
  for (auto walk = fs::directory_iterator{root, failure}; !failure && walk != fs::directory_iterator{}; walk.increment(failure)) {
    auto ignored = std::error_code{};
    // Only a manifest that is not there at all leaves a directory out: any other is a workflow, with its problem if it has one.
    if (!walk->path().filename().string().starts_with('.') && walk->is_directory(ignored) &&
        fs::symlink_status(walk->path() / manifest_file, ignored).type() != fs::file_type::not_found) {
      directories.push_back(listed.path_ / walk->path().filename());
    }
  }
  if (failure) {
    listed.problems_.push_back(std::format("{} cannot be read: {}", listed.path_.string(), failure.message()));
  }
  std::ranges::sort(directories);
  for (auto const& directory : directories) {
    into.push_back(read_workflow(root, directory, listed.prefix_, listed.label_));
  }
}

} // namespace

auto valid_prefix(std::string_view text) -> bool {
  return !text.empty() && text.size() <= 32U && text.front() >= 'a' && text.front() <= 'z' &&
         std::ranges::all_of(text, [](char c) { return lower_or_digit(c) || c == '-'; });
}

auto valid_name(std::string_view text) -> bool {
  return !text.empty() && text.size() <= 64U && lower_or_digit(text.front()) &&
         std::ranges::all_of(text, [](char c) { return lower_or_digit(c) || c == '.' || c == '_' || c == '-'; });
}

auto entries(config::document const& settings, std::filesystem::path const& home)
    -> std::expected<std::vector<entry>, std::string> {
  // The two ways of writing the key that name no entry.
  if (settings.find("", setting) != nullptr || settings.declared(setting)) {
    return std::unexpected(std::format(R"({0}: each folder is its own table, [{0}."<label>"] with path = "<folder>")", setting));
  }
  auto listed = std::vector<entry>{};
  for (auto const& label : settings.names_under(setting)) {
    auto const  key   = std::format(R"({}."{}".path)", setting, label);
    auto const* value = settings.find_under(setting, label, "path");
    if (value == nullptr) {
      return std::unexpected(std::format("{} is missing", key));
    }
    if (value->kind_ != config::value_kind::string) {
      return std::unexpected(std::format("{} (line {}) must be a string", key, value->line_));
    }
    if (value->string_.empty()) {
      return std::unexpected(std::format("{} (line {}) is empty", key, value->line_));
    }
    auto path = fs::path{value->string_};
    if (path.is_relative()) {
      auto const within = path.lexically_normal();
      if (value->string_.starts_with('~') || within == "." || *within.begin() == "..") {
        return std::unexpected(std::format("{} (line {}) is '{}': a relative path names a folder inside {}, without '~'", key,
                                           value->line_, value->string_, home.string()));
      }
      path = home / within;
    }
    path = path.lexically_normal();
    if (!path.has_filename() && path.has_relative_path()) {
      path = path.parent_path();
    }
    listed.push_back(entry{.label_ = label, .path_ = std::move(path)});
  }
  return listed;
}

auto load(std::span<entry const> listed) -> catalogue {
  auto found = catalogue{};
  auto seen  = std::map<fs::path, std::string>{};
  for (auto const& each : listed) {
    auto& added = found.folders_.emplace_back(folder{.label_ = each.label_, .path_ = each.path_, .prefix_ = {}, .problems_ = {}});
    auto  failure   = std::error_code{};
    auto const root = fs::canonical(each.path_, failure);
    if (failure || !fs::is_directory(root, failure)) {
      added.problems_.push_back(std::format("{} is not a folder that can be read", each.path_.string()));
      continue;
    }
    if (auto const [at, fresh] = seen.try_emplace(root, each.label_); !fresh) {
      added.problems_.push_back(
          std::format("{} is the folder of the entry \"{}\"; it is read once", each.path_.string(), at->second));
      continue;
    }
    read_folder(added, root, found.workflows_);
  }
  std::ranges::stable_sort(found.workflows_, {}, &workflow::name_);
  // Two or more with one name: none of them runs, and each says where the others are.
  for (auto first = found.workflows_.begin(); first != found.workflows_.end();) {
    auto const last = std::find_if(first, found.workflows_.end(), [&](workflow const& w) { return w.name_ != first->name_; });
    if (!first->name_.empty() && std::distance(first, last) > 1) {
      auto files = std::string{};
      for (auto const& each : std::ranges::subrange(first, last)) {
        files += std::format("{}{}", files.empty() ? "" : " and ", (each.directory_ / manifest_file).string());
      }
      for (auto& each : std::ranges::subrange(first, last)) {
        each.problems_.push_back(std::format("two workflows are named {}: {}; neither runs", each.name_, files));
      }
    }
    first = last;
  }
  return found;
}

auto load_configured() -> std::expected<catalogue, std::string> {
  auto const home     = config::home();
  auto const settings = config::read(home / config::file_name);
  if (!settings) {
    return std::unexpected(settings.error());
  }
  auto const listed = entries(*settings, home);
  if (!listed) {
    return std::unexpected(std::format("{}: {}", (home / config::file_name).string(), listed.error()));
  }
  return load(*listed);
}

auto find(catalogue const& found, std::string_view name) -> std::expected<workflow const*, std::string> {
  auto const at = std::ranges::find(found.workflows_, name, &workflow::name_);
  if (at == found.workflows_.end()) {
    return nullptr;
  }
  if (!at->ready()) {
    return std::unexpected(std::format("{}: {}", name, at->problems_.back()));
  }
  return std::addressof(*at);
}

auto install(engine::store::bundle_repository& bundles, workflow const& found, std::function<std::string()> const& identifiers,
             engine::store::timestamp installed_at, std::span<engine::runtime::lua_module const> host_modules)
    -> std::expected<installed, std::string> {
  auto const failed = [&](std::string_view why) { return std::unexpected(std::format("{}: {}", found.name_, why)); };
  if (auto const unfilled = install_problem(found.directory_)) {
    return failed(*unfilled);
  }
  auto manifest = engine::runtime::read_bundle(found.directory_, convert_command);
  if (!manifest) {
    return failed(manifest.error().message());
  }
  // The file may have changed since it was listed: the name installed is the one that was asked for.
  if (!found.name_.ends_with("/" + manifest->name_)) {
    return failed("its manifest was renamed while it was being read");
  }
  manifest->name_   = found.name_;
  auto const report = engine::runtime::install_bundle(bundles, std::move(*manifest), identifiers, installed_at, host_modules);
  if (!report) {
    return failed(report.error().message());
  }
  return installed{.qualified_name_    = report->qualified_name_,
                   .source_sha256_     = report->source_sha256_,
                   .reinstalled_       = report->reinstalled_,
                   .kept_host_modules_ = report->kept_host_modules_};
}

auto kept_modules_note(engine::runtime::runtime& host, std::string_view qualified) -> std::string {
  auto const at      = qualified.rfind('@');
  auto       version = std::uint64_t{};
  if (at == std::string_view::npos ||
      std::from_chars(qualified.data() + at + 1, qualified.data() + qualified.size(), version).ec != std::errc{}) {
    return {};
  }
  auto const bundle = host.bundles().find(qualified.substr(0, at), version);
  if (!bundle || !*bundle) {
    return {};
  }
  auto const definition = host.workflows().definition((**bundle).definition_id_);
  if (!definition || !*definition) {
    return {};
  }
  auto lacks   = std::string{};
  auto changed = std::string{};
  for (auto const& module : host.lua_modules()) {
    auto const stored = std::ranges::find((**definition).modules_, module.name_, &engine::store::definition_module::name_);
    auto&      list   = stored == (**definition).modules_.end() ? lacks : changed;
    if (stored == (**definition).modules_.end() || stored->source_ != module.source_) {
      list += (list.empty() ? "" : ", ") + module.name_;
    }
  }
  if (!lacks.empty()) {
    return std::format("note: {} keeps what it was first installed with, which lacks {}: a run that requires one of them "
                       "fails. Install it under a new version",
                       qualified, lacks);
  }
  if (!changed.empty()) {
    return std::format("note: {} keeps the copy of {} it was first installed with, and runs with that one. To give it the "
                       "new one, install it under a new version",
                       qualified, changed);
  }
  return {};
}

auto unfilled_fields(std::string_view manifest) -> std::vector<std::string> {
  auto       fields   = std::vector<std::string>{};
  auto const document = engine::json::document::parse(manifest);
  if (!document) {
    return fields;
  }
  for (auto const name : {"purpose", "requires", "effects", "output_contract"}) {
    auto const member = document->root().at_key(name);
    if (member && member->get<std::string_view>().value_or("") == "TODO") {
      fields.emplace_back(name);
    }
  }
  return fields;
}

namespace {

// The places of a grant's limits where a blank may stand: those whose value the approval question shows, each program and
// folder by itself (`grant_list` reads them so). Everywhere else it is refused, in a capability or a field added later too,
// so that no start gives what a person was not shown. `[]` is any item; `[0]` is the first, the program of a command.
constexpr auto shown_places = std::to_array<std::pair<std::string_view, std::string_view>>({
    {"process.exec", "worktree"},
    {"process.exec", "worktree.repository"},
    {"process.exec", "programs"},
    {"process.exec", "programs[]"},
    {"agent.run", "repository"},
    {"agent.run", "read_dirs[]"},
    {"agent.run", "commands.claude.prefixes[][0]"},
    {"workspace.read", "repository"},
    {"workspace.changes", "repository"},
    {"workspace.take", "repository"},
    {"store.document", "repository"},
    {"git.publish", "repository"},
    {"git.publish", "git"},
    {"git.publish", "gh"},
});

// The one place a whole list is taken: each of its programs is shown.
constexpr auto listed_place = std::pair<std::string_view, std::string_view>{"process.exec", "programs"};

// Where a value stands, twice: as a refusal writes it, and as `shown_places` does.
struct place {
  std::string written_;
  std::string shape_;
};

auto blank_at(engine::json::value element, engine::json::value required, std::string_view capability, place const& at)
    -> std::optional<std::string> {
  if (auto const members = element.get_object()) {
    if (auto const named = element.at_key("from_input")) {
      auto const field = named->get<std::string_view>().value_or("");
      auto const list =
          required.at_key(field).and_then([](engine::json::value v) { return v.get<std::string_view>(); }).value_or("") ==
          "array";
      auto const here = std::pair{capability, std::string_view{at.shape_}};
      // A list among the programs: the author wants some fixed and some given, which one list from the caller is.
      if (list && here == std::pair{listed_place.first, std::string_view{"programs[]"}}) {
        return std::format("{}: the list {} can't be an item of an array. Take the whole programs from the start's input, "
                           R"({{"from_input":"{}"}}, and let the caller put the fixed programs in that list)",
                           at.written_, field, field);
      }
      if (list && here != listed_place) {
        return std::format("{}: from_input takes the list {}, which is not taken here: Centurion takes a list from the "
                           "start's input only as the programs of process.exec, which the approval question shows one by one",
                           at.written_, field);
      }
      if (!list && !std::ranges::contains(shown_places, here)) {
        return std::format("{}: from_input takes {}, which is not taken here: the approval question does not show this "
                           "value, and a blank stands only for a program or a folder that it names",
                           at.written_, field);
      }
      return std::nullopt;
    }
    for (auto const [key, value] : *members) {
      // A name with the marks of a path in it is no place that is shown.
      auto const mark = key.find_first_of(".[") == std::string_view::npos ? "" : "?";
      auto const next = place{.written_ = std::format("{}.{}", at.written_, key),
                              .shape_   = std::format("{}{}{}{}", at.shape_, at.shape_.empty() ? "" : ".", key, mark)};
      if (auto broken = blank_at(value, required, capability, next)) {
        return broken;
      }
    }
  } else if (auto const list = element.get_array()) {
    auto index = std::size_t{0};
    for (auto const item : *list) {
      // Which item it is matters in a command, whose first word is its program.
      auto const word = at.shape_.ends_with("prefixes[]");
      auto const next = place{.written_ = std::format("{}[{}]", at.written_, index),
                              .shape_   = at.shape_ + (word ? std::format("[{}]", index) : std::string{"[]"})};
      ++index;
      if (auto broken = blank_at(item, required, capability, next)) {
        return broken;
      }
    }
  }
  return std::nullopt;
}

// A program or folder that a grant names: where it stands, what is done with it there, and what gives it.
struct named_place {
  std::string written_;
  std::string use_;
  std::string source_;
  std::string field_; // the input's field, for a blank
  bool        program_{};
  bool        writes_{};
};

void collect_places(engine::json::value element, std::string_view capability, place const& at, std::vector<named_place>& out) {
  auto const members = element.get_object();
  auto const given   = members && element.at_key("from_input").has_value();
  auto const text    = element.get<std::string_view>();
  if ((given || text) && std::ranges::contains(shown_places, std::pair{capability, std::string_view{at.shape_}})) {
    auto one     = named_place{};
    one.written_ = at.written_;
    if (given) {
      one.field_ =
          element.at_key("from_input").and_then([](engine::json::value v) { return v.get<std::string_view>(); }).value_or("");
      one.source_ = "input " + one.field_;
    } else {
      one.source_ = std::format("written {}", text.value_or(""));
    }
    auto const exec = capability == "process.exec";
    auto const word = at.shape_.starts_with("commands.");
    auto const tool = capability == "git.publish" && (at.shape_ == "git" || at.shape_ == "gh");
    one.program_    = word || tool || (exec && at.shape_.starts_with("programs"));
    if (one.program_) {
      // All of a grant's programs are run alike; each beginning of an agent's command allows its own.
      one.use_ = exec ? std::string{capability} : at.written_;
    } else {
      one.use_    = exec ? std::string{capability} : std::format("{} {}", capability, at.shape_);
      one.writes_ = exec || one.use_ == "agent.run repository" || one.use_ == "workspace.take repository" ||
                    one.use_ == "git.publish repository";
    }
    out.push_back(std::move(one));
    return;
  }
  if (members) {
    for (auto const [key, value] : *members) {
      collect_places(value, capability,
                     {.written_ = std::format("{}.{}", at.written_, key),
                      .shape_   = std::format("{}{}{}", at.shape_, at.shape_.empty() ? "" : ".", key)},
                     out);
    }
  } else if (auto const list = element.get_array()) {
    auto index = std::size_t{0};
    for (auto const item : *list) {
      auto const word = at.shape_.ends_with("prefixes[]");
      auto const next = place{.written_ = std::format("{}[{}]", at.written_, index),
                              .shape_   = at.shape_ + (word ? std::format("[{}]", index) : std::string{"[]"})};
      ++index;
      collect_places(item, capability, next, out);
    }
  }
}

// An approval holds for a file or folder wherever the workflow names it. A blank is refused where a start's input could
// so use in one place what was approved for another: a program beside any other program, and a folder that is written in
// beside a folder named for something else.
auto swapped(std::span<named_place const> places) -> std::optional<std::string> {
  for (auto const& blank : places) {
    if (blank.field_.empty()) {
      continue;
    }
    for (auto const& other : places) {
      if (other.program_ != blank.program_) {
        continue;
      }
      if (blank.program_ && other.use_ != blank.use_) {
        return std::format("{}: from_input takes {}, and {} names a program too. A yes to a program holds for it wherever "
                           "the workflow names it, so a start's input could use it unasked as the other place does. Write "
                           "the program in the manifest here, or make two workflows",
                           blank.written_, blank.field_, other.written_);
      }
      auto const also = [&](named_place const& each) {
        return !each.program_ && each.source_ == other.source_ && each.use_ == blank.use_;
      };
      if (!blank.program_ && blank.writes_ && other.source_ != blank.source_ && std::ranges::none_of(places, also)) {
        return std::format("{}: from_input takes {}, a folder that is written in, and {} names a folder for another use. "
                           "A yes to a folder holds for it wherever the workflow names it, so a start's input could write "
                           "where something else was approved. Write this folder in the manifest, give both places the "
                           "same input, or make two workflows",
                           blank.written_, blank.field_, other.written_);
      }
    }
  }
  return std::nullopt;
}

} // namespace

auto swapped_blank(std::span<std::pair<std::string_view, std::string_view> const> grants) -> std::optional<std::string> {
  auto places = std::vector<named_place>{};
  for (auto const& [capability, limits_json] : grants) {
    auto const path = std::format("{} limits", capability);
    if (auto const limits = engine::json::document::parse(limits_json)) {
      collect_places(limits->root(), capability, {.written_ = path, .shape_ = ""}, places);
    }
  }
  return swapped(places);
}

auto unshown_blank(std::string_view capability, std::string_view limits_json, std::string_view input_contract_json)
    -> std::optional<std::string> {
  auto const limits   = engine::json::document::parse(limits_json);
  auto const contract = engine::json::document::parse(input_contract_json);
  if (!limits) {
    return std::nullopt;
  }
  auto const none     = engine::json::document::parse("{}");
  auto       required = none->root();
  if (contract) {
    if (auto const declared = contract->root().at_key("required")) {
      required = *declared;
    }
  }
  return blank_at(limits->root(), required, capability, {.written_ = "limits", .shape_ = ""});
}

namespace {

auto unshown_blanks(std::string_view manifest) -> std::optional<std::string> {
  auto const document = engine::json::document::parse(manifest);
  if (!document) {
    return std::nullopt;
  }
  auto const root     = document->root();
  auto const required = root.at_key("input_contract").and_then([](engine::json::value v) { return v.at_key("required"); });
  auto const needs    = root.at_key("needs").and_then([](engine::json::value v) { return v.get_array(); });
  if (!required || !needs) {
    return std::nullopt;
  }
  auto index  = std::size_t{0};
  auto places = std::vector<named_place>{};
  for (auto const need : *needs) {
    auto const path = std::format("needs[{}].", index++);
    auto const name =
        need.at_key("capability").and_then([](engine::json::value v) { return v.get<std::string_view>(); }).value_or("");
    if (auto const limits = need.at_key("limits")) {
      if (auto broken = blank_at(*limits, *required, name, {.written_ = path + "limits", .shape_ = ""})) {
        return broken;
      }
      collect_places(*limits, name, {.written_ = path + "limits", .shape_ = ""}, places);
    }
  }
  return swapped(places);
}

} // namespace

auto install_problem(std::filesystem::path const& path) -> std::optional<std::string> {
  auto status      = std::error_code{};
  auto directories = std::vector<fs::path>{};
  if (fs::exists(path / manifest_file, status)) {
    directories.push_back(path);
  } else {
    for (auto walk = fs::directory_iterator{path, status}; !status && walk != fs::directory_iterator{}; walk.increment(status)) {
      directories.push_back(walk->path());
    }
    std::ranges::sort(directories);
  }
  auto lines = std::string{};
  for (auto const& directory : directories) {
    auto const file = directory / manifest_file;
    if (auto const text = read_text(file)) {
      if (auto const fields = unfilled_fields(*text); !fields.empty()) {
        lines += std::format("{}{}", lines.empty() ? "" : "\n", todo_line(file, fields));
      } else if (auto const blank = unshown_blanks(*text)) {
        lines += std::format("{}{}: {}", lines.empty() ? "" : "\n", file.string(), *blank);
      }
    }
  }
  return lines.empty() ? std::nullopt : std::optional{std::move(lines)};
}

} // namespace centurion::host::workflow_folders
