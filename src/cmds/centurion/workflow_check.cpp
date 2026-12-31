/// @file
/// @brief `centurion workflow changes` and `centurion workflow check`. Neither runs a workflow's code. Only `check
/// --installed` looks at a database, through a private copy of it.
module;

module centurion.cmd.centurion.application;

import std;
import centurion.daemon;
import centurion.engine.commands;
import centurion.engine.commands.handlers.shared;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.host.grant_list;
import centurion.host.grant_list;
import centurion.host.installed_bundles;
import centurion.host.tool_changes;
import centurion.host.workflow_folders;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
namespace handlers = engine::commands::handlers;
namespace changes  = host::tool_changes;
namespace folders  = host::workflow_folders;
namespace held     = host::installed_bundles;
namespace json     = engine::json;
namespace fs       = std::filesystem;

// Said with every check in JSON: a program that acts on a check reads the answers, not the exit code alone.
constexpr auto exit_note = std::string_view{
    "exit 0 means that nothing is known to stop now; it does not mean fine: read workflows[].verdict, unread and, with "
    "--installed, installed.state and installed.workflows[].verdict"};

// Said with a check of folders alone: `bundle install` leaves bundles in the database, which only --installed reads.
constexpr auto installed_note =
    std::string_view{"installed bundles were not read: a workflow installed from a folder that is not given here is not checked"};

struct checked {
  std::string                   name_;
  std::uint64_t                 version_{};
  std::string                   folder_;
  std::vector<changes::finding> findings_;
};

struct unread {
  std::string folder_;
  std::string why_;
};

// One installed bundle and what was found in it; `why_` says why it could not be read.
struct checked_installed {
  held::bundle                  bundle_;
  std::vector<std::string>      children_;
  std::vector<changes::finding> findings_;
  std::string                   why_;
};

struct installed_report {
  held::inventory                held_;
  std::vector<checked_installed> workflows_;
};

struct report {
  std::vector<checked>            workflows_;
  std::vector<unread>             unread_;
  std::optional<installed_report> installed_;
};

// A finding that is not of the change list: `tool` says what refuses, `bundle install` or `run start`.
auto refusal(std::string_view tool, std::string why, std::string_view where) -> changes::finding {
  return {.finding_     = "must_change",
          .tool_        = std::string{tool},
          .before_      = CENTURION_VERSION,
          .stops_       = true,
          .what_        = std::move(why),
          .where_       = std::string{where},
          .replaced_by_ = {}};
}

// The same where nothing is known to have to change.
auto untold(std::string_view tool, std::string why, std::string_view where) -> changes::finding {
  auto out     = refusal(tool, std::move(why), where);
  out.finding_ = "cannot_tell";
  out.stops_   = false;
  return out;
}

// A child that the Lua names outright and the manifest does not list: the engine refuses to start it.
void unlisted(changes::reading const& read, std::vector<changes::finding>& into) {
  if (std::ranges::contains(into, std::string_view{"manifest@1"}, &changes::finding::tool_)) {
    return;
  }
  for (auto const& each : read.starts_) {
    if (!std::ranges::contains(read.children_, each.tool_)) {
      into.push_back(refusal("run start",
                             std::format("child_not_listed\nthe manifest does not list {} in children; add it there", each.tool_),
                             each.where_));
    }
  }
}

// A limit with a value in the place of each blank, and of each folder or program that is not there, so that the rest of it
// can be judged. A folder is one of the check's own or of the system, a program one of the system.
class stand_ins {
  std::string              _folder;
  std::vector<std::string> _gone;
  std::size_t              _programs{};
  std::size_t              _folders{};

  auto program() -> std::string {
    constexpr auto programs =
        std::array<std::string_view, 6>{"/bin/cat", "/bin/echo", "/bin/ls", "/bin/date", "/bin/test", "/bin/pwd"};
    auto ignored = std::error_code{};
    return quoted(fs::canonical(programs[_programs++ % programs.size()], ignored).string());
  }

  auto folder(std::string_view key) -> std::string {
    // What a command may only read is another folder than the one it works in.
    constexpr auto others  = std::array<std::string_view, 3>{"/usr", "/usr/share", "/usr/lib"};
    auto           ignored = std::error_code{};
    return quoted(key == "read_dirs" ? fs::canonical(others[_folders++ % others.size()], ignored).string() : _folder);
  }

  static auto quoted(std::string_view text) -> std::string {
    auto out = json::writer{};
    out.value(text);
    return out.finish().value_or(R"("")");
  }

public:
  stand_ins(std::string folder, std::vector<std::string> gone) : _folder(std::move(folder)), _gone(std::move(gone)) {
  }

  // @p value under the member @p key; `item` inside a list.
  auto of(json::value value, std::string_view key = {}, bool item = false) -> std::string {
    auto const a_folder = key == "repository" || key == "worktree" || key == "read_dirs";
    if (value.type() == json::value_type::object) {
      if (value.at_key("from_input")) {
        if (a_folder) {
          return folder(key);
        }
        if (key == "prefixes") {
          return quoted("sh");
        }
        return key == "programs" && !item ? "[" + program() + "]" : program();
      }
      auto out = std::string{};
      if (auto const members = value.get_object()) {
        for (auto const [name, member] : *members) {
          out += std::format("{}{}:{}", out.empty() ? "" : ",", quoted(name), of(member, name));
        }
      }
      return "{" + out + "}";
    }
    if (value.type() == json::value_type::array) {
      auto out = std::string{};
      if (auto const members = value.get_array()) {
        for (auto const member : *members) {
          out += (out.empty() ? "" : ",") + of(member, key, true);
        }
      }
      return "[" + out + "]";
    }
    if (auto const text = value.get<std::string_view>(); text && std::ranges::contains(_gone, *text)) {
      return a_folder ? folder(key) : program();
    }
    return json::minify(value).value_or("null");
  }

  auto of(std::span<engine::store::capability_grant const> grants) -> std::vector<engine::store::capability_grant> {
    auto out = std::vector<engine::store::capability_grant>{grants.begin(), grants.end()};
    for (auto& grant : out) {
      if (auto const limits = json::document::parse(grant.limits_json_)) {
        grant.limits_json_ = of(limits->root());
      }
    }
    return out;
  }
};

// What `bundle install` and then a start would refuse, asked of the same functions over a database in a private folder of
// the check's own. No person is asked and none of their files is written.
class dry_run {
  using attempt = std::expected<std::string, engine::runtime::error>; // the qualified name installed

  held::private_folder                            _folder;
  std::expected<daemon::composition, std::string> _program{std::unexpected(std::string{"no temporary folder can be made"})};
  std::optional<engine::store::database>          _database;
  engine::crypto::uuid_v7_source                  _identifiers;

  // The check itself failed, so nothing is known: never `fine`.
  static auto unasked(std::string_view why, std::string_view where) -> std::vector<changes::finding> {
    return {untold("bundle install", std::format("could not check what an install or a start would refuse: {}", why), where)};
  }

  // The check's database: the one in use, or an empty one in its place.
  auto database(bool anew) -> std::expected<engine::store::database*, std::string> {
    if (!_program) {
      return std::unexpected(_program.error());
    }
    if (_database && !anew) {
      return &*_database;
    }
    _database.reset();
    auto const file    = _folder.path() / "engine.db";
    auto       ignored = std::error_code{};
    for (auto const* suffix : {"", "-wal", "-shm"}) {
      fs::remove(file.string() + suffix, ignored);
    }
    auto opened = engine::store::database::open({.path_ = file});
    if (!opened) {
      return std::unexpected(std::string{opened.error().message()});
    }
    if (auto const migrated = engine::store::migrate(*opened); !migrated) {
      return std::unexpected(std::string{migrated.error().message()});
    }
    return &_database.emplace(std::move(*opened));
  }

  // The start's check of a bundle, in the start's order: its blanks, the program's policy over its grants, and the folders
  // and programs they name, which asks no person. A blank is judged with a stand-in in its place, and so is a folder or
  // program that is not there: a start is refused until it is, and nothing in the workflow has to change.
  auto started(engine::store::bundle_repository& bundles, std::string_view qualified, std::string_view where,
               std::span<std::string const> missing) -> std::expected<std::vector<changes::finding>, std::string> {
    auto const at      = qualified.rfind('@');
    auto       version = std::uint64_t{};
    std::from_chars(qualified.data() + at + 1, qualified.data() + qualified.size(), version);
    auto const bundle = bundles.find(qualified.substr(0, at), version);
    if (!bundle || !*bundle) {
      return std::unexpected("the bundle installed for the check cannot be read");
    }
    auto const& written = (**bundle).identity_.grants_;
    auto        out     = std::vector<changes::finding>{};
    auto const  refused = [&](std::string_view why) {
      out.push_back(refusal("run start", std::format("grant_refused\n{}", why), where));
      return out;
    };
    auto const blank = [](auto const& grant) { return grant.limits_json_.contains(R"("from_input")"); };
    // With no grant here the host asks no person, and all it can refuse is where a blank stands: asked where there is one,
    // as each time it opens the database.
    if (auto const& check = _program->options_.start_check_; check && std::ranges::any_of(written, blank)) {
      auto subject            = engine::runtime::start_subject{};
      subject.principal_      = "local";
      subject.bundle_name_    = qualified.substr(0, at);
      subject.bundle_version_ = version;
      if (auto const asked = check(subject); !asked) {
        return refused(asked.error());
      }
    }
    auto       ignored = std::error_code{};
    auto const own     = fs::canonical(_folder.path(), ignored).string();
    auto       filled  = stand_ins{own, {}}.of(written);
    auto       gone    = std::vector<std::string>{};
    for (auto const& each : host::grant_list::absent(filled)) {
      gone.push_back(each.asked_);
      out.push_back(untold("run start",
                           std::format("a start is refused: {} is not there. A folder or program it names is not there now; "
                                       "put it back, or name another",
                                       each.asked_),
                           where));
    }
    filled = stand_ins{own, std::move(gone)}.of(written);
    if (auto const& policy = _program->options_.grant_policy_) {
      if (auto const allowed = policy("local", filled); !allowed) {
        return refused(allowed.error());
      }
    }
    auto const needed = host::grant_list::asks(filled);
    if (!needed) {
      return refused(needed.error());
    }
    for (auto const& child : missing) {
      // A start that needs a folder or program looks at its children first; another goes through.
      auto why = std::format("{} starts {}, which is not installed, or is retired", qualified, child);
      out.push_back(needed->empty() ? untold("run start", why + ": the run fails where it starts it", where)
                                    : refusal("run start", "grant list: " + why + "; no approval can hold without it", where));
    }
    return out;
  }

  // Installs and asks the start's check. What an earlier bundle left under the same name is no reason, so a refused install
  // is tried again in an empty database. `judged` says whether the install is itself a question.
  auto ask(std::function<attempt(engine::store::bundle_repository&)> const& install, bool judged, std::string_view where,
           std::span<std::string const> missing = {}) -> std::vector<changes::finding> {
    for (auto const anew : {false, true}) {
      auto const opened = database(anew);
      if (!opened) {
        return unasked(opened.error(), where);
      }
      auto       bundles = engine::store::bundle_repository{**opened};
      auto const done    = install(bundles);
      if (!done) {
        if (!anew) {
          continue;
        }
        auto const why = std::string{done.error().message()};
        if (judged && done.error().code() != engine::runtime::error_code::store) {
          return {refusal("bundle install", why, where)};
        }
        return unasked(why, where);
      }
      auto found = started(bundles, *done, where, missing);
      return found ? std::move(*found) : unasked(found.error(), where);
    }
    return {};
  }

public:
  // Composed as for an eval, so that Centurion's store is a file of the folder too.
  dry_run() {
    if (!_folder.path().empty()) {
      _program = daemon::compose_eval(
          _folder.path() / "engine.db",
          {.replay_ = false, .recordings_ = {}, .store_file_ = _folder.path() / "store.db", .models_ = {}, .children_ = {}});
      // What a stand-in folder has to be: the work tree of a repository.
      std::ofstream{_folder.path() / ".git"} << "";
    }
  }

  // A folder; `listed` is its entry of config.toml, when it was given as one.
  auto folder(fs::path const& directory, folders::workflow const* listed) -> std::vector<changes::finding> {
    constexpr auto where = std::string_view{"bundle.json"};
    if (listed != nullptr && !listed->ready()) {
      return {refusal("bundle install", listed->problems_.back(), where)};
    }
    if (auto const unfilled = folders::install_problem(directory)) {
      return {refusal("bundle install", *unfilled, where)};
    }
    return ask(
        [&](engine::store::bundle_repository& bundles) -> attempt {
          auto done = engine::runtime::install_bundles(
              bundles, directory, [this] { return _identifiers(); }, engine::runtime::utc_now(), _program->options_.lua_modules_,
              folders::convert_command);
          if (!done) {
            return std::unexpected(std::move(done.error()));
          }
          if (done->empty()) {
            return std::unexpected(engine::runtime::error(engine::runtime::error_code::invalid, "nothing is installed from it"));
          }
          return done->front().qualified_name_;
        },
        true, where);
  }

  // An installed bundle, from its stored manifest and files; `missing` are the children it lists that are not installed. One
  // stored without a manifest is refused as `manifest@1` says.
  auto installed(held::bundle const& stored, std::span<std::string const> missing) -> std::vector<changes::finding> {
    constexpr auto where = std::string_view{"the stored manifest"};
    if (!stored.stored_manifest_) {
      return {};
    }
    auto const read = engine::runtime::parse_bundle_manifest(stored.manifest_, folders::convert_command);
    if (!read) {
      return unasked(read.error().message(), where);
    }
    return ask(
        [&](engine::store::bundle_repository& bundles) -> attempt {
          auto manifest    = *read;
          manifest.name_   = stored.name_;
          manifest.source_ = "return 1";
          // The entry and the modules, which the install parses where the bundle has steps of its own.
          for (auto const& file : stored.files_) {
            if (file.path_ == manifest.entry_) {
              manifest.source_ = file.text_;
            } else if (file.path_ != "centurion/workflow.lua" && file.path_.ends_with(".lua")) {
              auto module = file.path_.substr(0, file.path_.size() - 4);
              std::ranges::replace(module, '/', '.');
              manifest.modules_.push_back(
                  {.name_ = std::move(module), .source_sha256_ = engine::crypto::sha256_hex(file.text_), .source_ = file.text_});
            }
          }
          std::ranges::sort(manifest.modules_, {}, &engine::store::definition_module::name_);
          manifest.source_sha256_         = engine::crypto::sha256_hex(manifest.source_);
          manifest.input_contract_sha256_ = engine::crypto::sha256_hex(manifest.input_contract_json_);
          auto done                       = engine::runtime::install_bundle(
              bundles, std::move(manifest), [this] { return _identifiers(); }, engine::runtime::utc_now());
          if (!done) {
            return std::unexpected(std::move(done.error()));
          }
          return done->qualified_name_;
        },
        false, where, missing);
  }
};

auto check_installed(held::inventory inventory, std::string_view library, changes::change_list const& list, dry_run& would)
    -> installed_report {
  auto out       = installed_report{.held_ = std::move(inventory), .workflows_ = {}};
  auto installed = std::set<std::string>{};
  for (auto const& each : out.held_.bundles_) {
    if (each.state_ != "retired") {
      installed.insert(std::format("{}@{}", each.name_, each.version_));
    }
  }
  for (auto& bundle : out.held_.bundles_) {
    auto each = checked_installed{.bundle_ = std::move(bundle), .children_ = {}, .findings_ = {}, .why_ = {}};
    // The copy of the library it was installed with, under the name the reading knows it by.
    if (!each.bundle_.library_.empty()) {
      each.bundle_.files_.push_back({.path_ = "centurion/workflow.lua", .text_ = each.bundle_.library_});
    }
    if (auto read = changes::read_uses(each.bundle_.manifest_, each.bundle_.files_, list, library); !read) {
      each.why_ = read.error();
    } else {
      each.children_ = read->children_;
      each.findings_ = changes::judge(*read, list, CENTURION_VERSION);
      // A retired bundle starts no more.
      if (each.bundle_.state_ != "retired") {
        if (each.bundle_.stored_manifest_) {
          unlisted(*read, each.findings_);
        }
        auto missing = std::vector<std::string>{};
        std::ranges::copy_if(read->children_, std::back_inserter(missing),
                             [&](std::string const& child) { return !installed.contains(child); });
        each.findings_.append_range(would.installed(each.bundle_, missing));
      }
    }
    out.workflows_.push_back(std::move(each));
  }
  return out;
}

void check_folder(fs::path const& directory, folders::workflow const* configured, changes::change_list const& list,
                  std::string_view library, dry_run& would, report& into) {
  auto const bundle = changes::read_bundle(directory);
  if (!bundle) {
    into.unread_.push_back({.folder_ = directory.string(), .why_ = bundle.error()});
    return;
  }
  auto const read = changes::read_uses(bundle->manifest_, bundle->files_, list, library);
  if (!read) {
    into.unread_.push_back({.folder_ = directory.string(), .why_ = read.error()});
    return;
  }
  auto findings = changes::judge(*read, list, CENTURION_VERSION);
  unlisted(*read, findings);
  findings.append_range(would.folder(directory, configured));
  into.workflows_.push_back({.name_     = configured == nullptr ? bundle->name_ : configured->name_,
                             .version_  = bundle->version_,
                             .folder_   = directory.string(),
                             .findings_ = std::move(findings)});
}

auto verdict(std::span<changes::finding const> findings) -> std::string_view {
  for (auto const* finding : {"must_change", "cannot_tell", "could_use"}) {
    if (std::ranges::contains(findings, std::string_view{finding}, &changes::finding::finding_)) {
      return finding;
    }
  }
  return "fine";
}

auto said(std::string_view word) -> std::string_view {
  return word == "cannot_be_read" ? "cannot be read"
         : word == "must_change"  ? "must change"
         : word == "cannot_tell"  ? "cannot tell"
         : word == "could_use"    ? "could use something new"
                                  : "fine";
}

auto listed(std::span<std::string const> names) -> std::string {
  auto out = std::string{};
  for (auto const& each : names) {
    out += std::format("{}{}", out.empty() ? "" : ", ", each);
  }
  return out;
}

void write_names(json::writer& out, std::string_view key, std::span<std::string const> names) {
  out.key(key).begin_array();
  for (auto const& each : names) {
    out.value(each);
  }
  out.end_array();
}

auto verdict(checked_installed const& each) -> std::string_view {
  return each.why_.empty() ? verdict(each.findings_) : std::string_view{"cannot_be_read"};
}

void write_findings(json::writer& out, std::span<changes::finding const> findings) {
  out.key("findings").begin_array();
  for (auto const& finding : findings) {
    out.begin_object().key("finding").value(finding.finding_).key("tool").value(finding.tool_);
    if (finding.finding_ == "must_change") {
      out.key("before").value(finding.before_).key("stops").value(finding.stops_);
    }
    out.key("what").value(finding.what_).key("where").value(finding.where_);
    write_names(out, finding.finding_ == "cannot_tell" ? "may_be" : "replaced_by", finding.replaced_by_);
    out.end_object();
  }
  out.end_array();
}

auto state_of(held::outcome outcome) -> std::string_view {
  switch (outcome) {
  case held::outcome::read:
    return "read";
  case held::outcome::no_database:
    return "no_database";
  case held::outcome::not_checked:
    break;
  }
  return "not_checked";
}

void write_installed(json::writer& out, installed_report const& found) {
  out.key("installed").begin_object().key("state").value(state_of(found.held_.outcome_));
  out.key("database").value(found.held_.database_);
  if (found.held_.outcome_ == held::outcome::read) {
    out.key("older").value(found.held_.older_);
  }
  if (found.held_.outcome_ == held::outcome::not_checked) {
    out.key("why").value(found.held_.why_);
  }
  out.key("workflows").begin_array();
  for (auto const& each : found.workflows_) {
    out.begin_object().key("name").value(each.bundle_.name_).key("version").value(each.bundle_.version_);
    out.key("admission").value(each.bundle_.state_).key("digest").value(each.bundle_.digest_);
    out.key("stored_manifest").value(each.bundle_.stored_manifest_);
    write_names(out, "children", each.children_);
    out.key("verdict").value(verdict(each));
    if (!each.why_.empty()) {
      out.key("why").value(each.why_);
    }
    write_findings(out, each.findings_);
    out.key("waiting_runs").begin_array();
    for (auto const& run : each.bundle_.waiting_) {
      out.begin_object().key("run").value(run.run_).key("status").value(run.status_).end_object();
    }
    out.end_array().end_object();
  }
  out.end_array().end_object();
}

void print_findings(std::ostream& text, std::span<changes::finding const> findings) {
  for (auto const& finding : findings) {
    if (finding.finding_ == "must_change") {
      text << std::format("  must change before {}{}: {} ({})\n", finding.before_, finding.stops_ ? ", no longer works" : "",
                          display(finding.tool_), display(finding.where_));
    } else if (finding.finding_ == "cannot_tell") {
      text << std::format("  cannot tell ({}){}\n", display(finding.where_),
                          finding.replaced_by_.empty() ? std::string{} : ": it may use " + display(listed(finding.replaced_by_)));
    } else {
      text << std::format("  could use: {} ({})\n", display(finding.tool_), display(finding.where_));
    }
    text << std::format("    {}\n", display(finding.what_));
    if (finding.finding_ == "must_change" && !finding.replaced_by_.empty()) {
      text << std::format("    in its place: {}\n", display(listed(finding.replaced_by_)));
    }
  }
}

void print_installed(engine::commands::context& invocation, installed_report const& found) {
  auto&      text     = invocation.out_;
  auto const database = display(found.held_.database_);
  if (found.held_.outcome_ == held::outcome::not_checked) {
    invocation.err_ << std::format("installed bundles could not be checked: {}: {}\n", database, display(found.held_.why_));
    return;
  }
  if (found.held_.outcome_ == held::outcome::no_database) {
    text << std::format("installed: none, there is no database at {}\n", database);
    return;
  }
  text << std::format("installed in {}{}: {} bundle{}\n", database,
                      found.held_.older_ ? ", a database of an earlier release, not migrated" : "", found.workflows_.size(),
                      found.workflows_.size() == 1 ? "" : "s");
  for (auto const& each : found.workflows_) {
    text << std::format("{}@{}: {}  {}\n", display(each.bundle_.name_), each.bundle_.version_, said(verdict(each)),
                        display(each.bundle_.state_));
    if (!each.why_.empty()) {
      text << std::format("    {}\n", display(each.why_));
    }
    if (!each.bundle_.stored_manifest_) {
      text << "  installed by a release that stored no manifest: the entry is called main.lua here, and no child is listed\n";
    }
    print_findings(text, each.findings_);
    if (auto const count = each.bundle_.waiting_.size(); count > 0) {
      text << std::format("  {} of it {} not ended:\n", count == 1 ? "1 run" : std::format("{} runs", count),
                          count == 1 ? "has" : "have");
      for (auto const& run : each.bundle_.waiting_) {
        text << std::format("    {} ({})\n", display(run.run_), run.status_);
      }
    }
  }
}

void print(engine::commands::context& invocation, report const& found) {
  if (invocation.json_) {
    auto out = json::writer{};
    out.begin_object().key("format").value("centurion.workflow-check.v1").key("centurion").value(CENTURION_VERSION);
    out.key("installed_read").value(found.installed_ && found.installed_->held_.outcome_ != held::outcome::not_checked);
    out.key("exit_status").value(exit_note).key("workflows").begin_array();
    for (auto const& each : found.workflows_) {
      out.begin_object().key("name").value(each.name_).key("version").value(each.version_);
      out.key("folder").value(each.folder_).key("verdict").value(verdict(each.findings_));
      write_findings(out, each.findings_);
      out.end_object();
    }
    out.end_array().key("unread").begin_array();
    for (auto const& each : found.unread_) {
      out.begin_object().key("folder").value(each.folder_).key("why").value(each.why_).end_object();
    }
    out.end_array();
    if (found.installed_) {
      write_installed(out, *found.installed_);
    }
    out.end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return;
  }
  auto& text = invocation.out_;
  for (auto const& each : found.workflows_) {
    text << std::format("{}@{}: {}  {}\n", display(each.name_), each.version_, said(verdict(each.findings_)),
                        display(each.folder_));
    print_findings(text, each.findings_);
  }
  for (auto const& each : found.unread_) {
    invocation.err_ << std::format("cannot be read: {}: {}\n", display(each.folder_), display(each.why_));
  }
  if (found.installed_) {
    print_installed(invocation, *found.installed_);
  }
  auto const untold =
      std::ranges::any_of(found.workflows_, [](checked const& each) { return verdict(each.findings_) == "cannot_tell"; }) ||
      (found.installed_ && std::ranges::any_of(found.installed_->workflows_,
                                               [](checked_installed const& each) { return verdict(each) == "cannot_tell"; }));
  if (untold) {
    text << "not every workflow could be read: exit status 0 does not mean that each is fine\n";
  }
  if (!found.installed_) {
    if (found.workflows_.empty() && found.unread_.empty()) {
      text << "no workflow was checked: config.toml lists no folder with one\n";
    }
    text << installed_note << '\n';
  }
}

} // namespace

auto workflow_changes(engine::commands::context& invocation, workflow_changes_arguments const& /*args*/)
    -> engine::commands::exit_code {
  auto const list = changes::built_in();
  if (!list) {
    return handlers::fail(invocation, list.error());
  }
  if (invocation.json_) {
    auto out = json::writer{};
    out.begin_object().key("format").value("centurion.workflow-changes.v1").key("centurion").value(CENTURION_VERSION);
    out.key("entries").begin_array();
    for (auto const& each : list->entries_) {
      out.begin_object().key("tool").value(each.tool_).key("kind").value(each.kind_).key("change").value(each.change_);
      out.key("in").value(each.in_);
      if (!each.announced_in_.empty()) {
        out.key("announced_in").value(each.announced_in_);
      }
      write_names(out, "replaced_by", each.replaced_by_);
      if (!each.instead_of_.empty()) {
        write_names(out, "instead_of", each.instead_of_);
      }
      out.key("must_change").value(each.must_change_).key("what").value(each.what_).end_object();
    }
    out.end_array().end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  for (auto const& each : list->entries_) {
    invocation.out_ << std::format("{}  {}  {}{}\n    {}\n", each.in_, each.change_, each.tool_,
                                   each.must_change_ ? "  (a workflow that uses it must change)" : "", each.what_);
  }
  return exit_code::ok;
}

auto workflow_check(engine::commands::context& invocation, workflow_check_arguments const& args) -> engine::commands::exit_code {
  if ((!args.folders_.empty() && args.configured_) || (args.folders_.empty() && !args.configured_ && !args.installed_)) {
    handlers::fail(invocation, "give the folders to check or --configured for those of config.toml, not both, or --installed");
    return exit_code::usage;
  }
  auto list = changes::built_in();
  if (!list) {
    return handlers::fail(invocation, list.error());
  }
  if (args.changes_) {
    auto const file = fs::path{*args.changes_};
    auto       in   = std::ifstream{file, std::ios::binary};
    if (!in) {
      return handlers::fail(invocation, std::format("{} cannot be read", display(file.string())));
    }
    auto const text  = std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    auto       other = changes::parse_list(text, &*list);
    if (!other) {
      return handlers::fail(invocation, std::format("{}: {}", display(file.string()), display(other.error())));
    }
    list = std::move(*other);
  }
  auto library = std::string_view{};
  for (auto const& module : invocation.options_.lua_modules_) {
    if (module.name_ == "centurion.workflow") {
      library = module.source_;
    }
  }
  auto found = report{};
  // Read before the check's own folder is made: one private folder at a time, as a signal removes only one.
  auto inventory = std::optional<held::inventory>{};
  if (args.installed_) {
    inventory = held::read(invocation.options_.database_.path_);
  }
  auto would = dry_run{};
  if (args.configured_) {
    auto const catalogue = folders::load_configured();
    if (!catalogue) {
      return handlers::fail(invocation, display(catalogue.error()));
    }
    for (auto const& folder : catalogue->folders_) {
      // A folder that gave no workflow at all was not read; a workflow's own problems are its entry's.
      auto const read = std::ranges::contains(catalogue->workflows_, folder.label_, &folders::workflow::label_);
      if (!read && !folder.problems_.empty()) {
        found.unread_.push_back({.folder_ = folder.path_.string(), .why_ = folder.problems_.front()});
      }
    }
    for (auto const& each : catalogue->workflows_) {
      check_folder(each.directory_, &each, *list, library, would, found);
    }
  } else {
    for (auto const folder : args.folders_) {
      auto const bundles = changes::bundle_folders(fs::path{folder});
      if (!bundles) {
        found.unread_.push_back({.folder_ = std::string{folder}, .why_ = bundles.error()});
        continue;
      }
      for (auto const& each : *bundles) {
        check_folder(each, nullptr, *list, library, would, found);
      }
    }
  }
  if (inventory) {
    found.installed_ = check_installed(std::move(*inventory), library, *list, would);
  }
  print(invocation, found);
  auto const stopping = [](auto const& each) { return std::ranges::any_of(each.findings_, &changes::finding::stops_); };
  auto const failed = std::ranges::any_of(found.workflows_, stopping) || !found.unread_.empty() ||
                      (found.installed_ && (found.installed_->held_.outcome_ == held::outcome::not_checked ||
                                            std::ranges::any_of(found.installed_->workflows_, [&](checked_installed const& each) {
                                              return !each.why_.empty() || stopping(each);
                                            })));
  return failed ? exit_code::failure : exit_code::ok;
}

} // namespace centurion::cmd::centurion
