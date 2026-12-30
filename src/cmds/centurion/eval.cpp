/// @file
/// @brief `centurion eval`: runs the evals beside the code against recorded model replies, or live.
///
/// An eval is a file `<stem>_eval.lua` that returns a table (`target`, `cases` or `cases_from`, `checks`, `scorers` or both, and
/// optionally `thresholds`, `grants` and `concurrency`). For each file the command opens a runtime, a database and a store of
/// their own in the output directory, never the database a daemon serves: in replay, the substitute `turn.call` answers from the
/// file's `recordings.jsonl`; with `--live`, the real one does. It loads the file once to read what it declares, installs the
/// eval workflow (`lua/eval.lua`) as a bundle generated from that file, starts one root run, waits, and reads the verdicts back
/// from the rows the workflow wrote to the eval's store. A model call, a case's input and a check's or scorer's note are content:
/// the report, which is for the person who ran the eval, carries them, and telemetry never does.
module centurion.cmd.centurion.application;

import std;
import centurion.host.workflow_folders;
import centurion.config;
import centurion.daemon;
import centurion.engine.commands;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.telemetry;
import centurion.engine.workflow;
import centurion.engine.commands.handlers.shared;
import centurion.host.grant_list;
import centurion.host.recording;
import centurion.capabilities.store_capability;
import centurion.store;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
namespace fs         = std::filesystem;
namespace json       = engine::json;
namespace otel       = engine::telemetry;
namespace grant_list = host::grant_list;

/// The engine surface the generated bundles run on: the newest, which lets a child hold a subset of its parent's grants.
constexpr auto surface = std::string_view{"lua-5.5-v11"};
/// The bundle the eval workflow is installed as, and the child bundle that runs an activity as a target.
constexpr auto eval_bundle     = std::string_view{"centurion-eval"};
constexpr auto activity_bundle = std::string_view{"centurion-eval-activity"};
/// The longest an eval file's run may take.
constexpr auto run_timeout         = std::chrono::hours{12};
constexpr auto max_case_file_bytes = std::uintmax_t{1} << 20;

// ---------------------------------------------------------------------------
// small helpers

auto read_text(fs::path const& path) -> std::expected<std::string, std::string> {
  auto in = std::ifstream{path, std::ios::binary};
  if (!in) {
    return std::unexpected(std::format("cannot read {}", path.string()));
  }
  return std::string{std::istreambuf_iterator<char>{in}, {}};
}

auto write_text(fs::path const& path, std::string_view text) -> std::expected<void, std::string> {
  auto error = std::error_code{};
  fs::create_directories(path.parent_path(), error);
  if (error) {
    return std::unexpected(std::format("cannot create {}: {}", path.parent_path().string(), error.message()));
  }
  auto out = std::ofstream{path, std::ios::binary | std::ios::trunc};
  out << text;
  if (!out.good()) {
    return std::unexpected(std::format("cannot write {}", path.string()));
  }
  return {};
}

/// The tokens of a file's model calls for the text report; a count the vendors did not report is `-`.
auto tokens_text(store::model_call_totals const& totals) -> std::string {
  auto const part = [](std::string_view name, std::optional<std::uint64_t> count) {
    return count ? std::format("{} {}", name, *count) : std::format("{} -", name);
  };
  return std::format("{}, {}, {}, {}", part("in", totals.input_tokens_), part("out", totals.output_tokens_),
                     part("cache read", totals.cache_read_tokens_), part("cache write", totals.cache_write_tokens_));
}

auto text_of(json::value node, std::string_view key) -> std::optional<std::string> {
  auto const found = node.at_key(key).and_then([](json::value v) { return v.get<std::string>(); });
  return found ? std::optional<std::string>{*found} : std::nullopt;
}

auto is_plain_name(std::string_view name, std::size_t limit) -> bool {
  return !name.empty() && name.size() <= limit && std::ranges::all_of(name, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
  });
}

auto quote(std::string_view text) -> std::string {
  auto out = json::writer{};
  out.value(text);
  return out.finish().value_or("\"\"");
}

/// The text of a double for a person: money with six decimals.
auto dollars(double amount) -> std::string {
  return std::format("${:.6f}", amount);
}

// ---------------------------------------------------------------------------
// options

struct options {
  bool                                            live_{};
  bool                                            update_{};
  std::map<std::string, std::string, std::less<>> models_;
  std::optional<double>                           max_usd_;
  std::optional<std::uint32_t>                    concurrency_;
  bool                                            verbose_{};
  std::optional<std::string>                      run_text_;
  std::optional<std::regex>                       run_;
  fs::path                                        out_;
  std::vector<std::string>                        packages_;
  std::vector<grant_list::item>                   allowed_; ///< What the command allows the evals' runs.
};

auto split(std::string_view text, char separator) -> std::vector<std::string> {
  auto parts = std::vector<std::string>{};
  while (!text.empty()) {
    auto const at = text.find(separator);
    parts.emplace_back(text.substr(0, at));
    text = at == std::string_view::npos ? std::string_view{} : text.substr(at + 1);
  }
  return parts;
}

auto utc_stamp() -> std::string {
  auto const now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
  return std::format("{:%Y%m%dT%H%M%SZ}", now);
}

auto parse_options(eval_arguments const& args) -> std::expected<options, std::string> {
  auto out     = options{};
  out.live_    = args.live_;
  out.update_  = args.update_;
  out.verbose_ = args.verbose_;
  // Each `--model` may still name several VENDOR=MODEL pairs, comma-separated, as it did when the command line joined the
  // repeated option with commas.
  for (auto const models : args.models_) {
    for (auto const& each : split(models, ',')) {
      auto const equals = each.find('=');
      if (equals == std::string::npos) {
        return std::unexpected(std::format("--model takes VENDOR=MODEL, not '{}'", display(each)));
      }
      auto const vendor = each.substr(0, equals);
      auto const model  = each.substr(equals + 1);
      if (vendor != "claude" && vendor != "codex" && vendor != "anthropic") {
        return std::unexpected(std::format("--model names the vendor '{}': claude, codex or anthropic", display(vendor)));
      }
      if (!is_plain_name(model, 128)) {
        return std::unexpected(
            std::format("--model names the model '{}': letters, digits, '.', '_' and '-' only", display(model)));
      }
      if (!out.models_.emplace(vendor, model).second) {
        return std::unexpected(std::format("--model names {} twice", vendor));
      }
    }
  }
  for (auto const& [paths, what] :
       {std::pair{&args.allow_folders_, grant_list::kind::folder}, std::pair{&args.allow_programs_, grant_list::kind::program}}) {
    for (auto const each : *paths) {
      auto item = grant_list::allowed_item(what, each);
      if (!item) {
        return std::unexpected(std::move(item.error()));
      }
      out.allowed_.push_back(std::move(*item));
    }
  }
  if (!out.models_.empty() && !out.live_) {
    return std::unexpected("--model changes the model of a live eval: it needs --live");
  }
  if (out.update_ && !out.live_) {
    return std::unexpected("--update rewrites recordings from a live run: it needs --live");
  }
  if (args.max_usd_) {
    if (!std::isfinite(*args.max_usd_) || *args.max_usd_ < 0) {
      return std::unexpected(std::format("--max-usd takes a number of dollars, not '{}'", *args.max_usd_));
    }
    out.max_usd_ = *args.max_usd_;
  }
  if (args.concurrency_) {
    if (*args.concurrency_ < 1 || *args.concurrency_ > 64) {
      return std::unexpected(std::format("--concurrency takes a whole number from 1 to 64, not '{}'", *args.concurrency_));
    }
    out.concurrency_ = static_cast<std::uint32_t>(*args.concurrency_);
  }
  if (auto const pattern = args.run_) {
    try {
      out.run_ = std::regex{std::string{*pattern}};
    } catch (std::regex_error const&) {
      return std::unexpected(std::format("--run takes a regular expression, not '{}'", display(*pattern)));
    }
    out.run_text_ = std::string{*pattern};
    if (out.update_) {
      return std::unexpected("--update rewrites a whole recordings file: it cannot be combined with --run");
    }
  }
  if (auto const where = args.out_) {
    out.out_   = fs::absolute(fs::path{*where});
    auto error = std::error_code{};
    if (fs::exists(out.out_, error) && !fs::is_directory(out.out_, error)) {
      return std::unexpected(std::format("--out {} is not a directory", display(out.out_.string())));
    }
    if (fs::is_directory(out.out_, error) && fs::directory_iterator{out.out_, error} != fs::directory_iterator{}) {
      return std::unexpected(std::format("--out {} is not empty: an eval's database must be new", display(out.out_.string())));
    }
  } else {
    out.out_   = config::home() / "evals" / utc_stamp();
    auto error = std::error_code{};
    if (fs::exists(out.out_, error)) {
      return std::unexpected(std::format("{} exists already: wait a second or name --out", display(out.out_.string())));
    }
  }
  for (auto const package : args.packages_) {
    out.packages_.emplace_back(package);
  }
  if (out.packages_.empty()) {
    out.packages_.emplace_back("./...");
  }
  return out;
}

// ---------------------------------------------------------------------------
// discovery

constexpr auto eval_suffix = std::string_view{"_eval.lua"};

auto is_eval_file(fs::path const& path) -> bool {
  auto const name = path.filename().string();
  return name.size() > eval_suffix.size() && name.ends_with(eval_suffix);
}

auto skipped_directory(fs::path const& name) -> bool {
  auto const text = name.string();
  return text.empty() || text.front() == '.' || text.front() == '_' || text == "testdata";
}

/// Finds the eval files @p package names: a file, a directory (its own files), or `dir/...` (every directory below).
auto discover_in(std::string_view package, std::vector<fs::path>& into) -> std::expected<void, std::string> {
  auto const recursive = package == "..." || package.ends_with("/...");
  auto const base      = recursive ? (package == "..." ? std::string{"."} : std::string{package.substr(0, package.size() - 4)})
                                   : std::string{package};
  auto const root      = fs::path{base.empty() ? "." : base};
  auto       error     = std::error_code{};
  if (!recursive && fs::is_regular_file(root, error)) {
    if (!is_eval_file(root)) {
      return std::unexpected(std::format("{} is not an eval file: its name ends in _eval.lua", display(root.string())));
    }
    into.push_back(fs::absolute(root).lexically_normal());
    return {};
  }
  if (!fs::is_directory(root, error)) {
    return std::unexpected(std::format("{} is not a directory or an eval file", display(root.string())));
  }
  if (!recursive) {
    for (auto const& entry : fs::directory_iterator{root, error}) {
      if (entry.is_regular_file() && is_eval_file(entry.path())) {
        into.push_back(fs::absolute(entry.path()).lexically_normal());
      }
    }
    return {};
  }
  auto walker = fs::recursive_directory_iterator{root, fs::directory_options::skip_permission_denied, error};
  for (auto const end = fs::recursive_directory_iterator{}; walker != end; walker.increment(error)) {
    auto const& entry = *walker;
    if (entry.is_directory() && skipped_directory(entry.path().filename())) {
      walker.disable_recursion_pending();
      continue;
    }
    if (entry.is_regular_file() && is_eval_file(entry.path())) {
      into.push_back(fs::absolute(entry.path()).lexically_normal());
    }
  }
  return {};
}

/// An eval's name: its file's path from the current directory without `_eval.lua`, or the whole path when it is elsewhere.
auto eval_name_of(fs::path const& file) -> std::string {
  auto const relative = file.lexically_relative(fs::current_path());
  auto       text     = (relative.empty() || relative.string().starts_with("..") ? file : relative).string();
  text.resize(text.size() - eval_suffix.size());
  return text;
}

// ---------------------------------------------------------------------------
// what an eval file declares

struct case_file_entry {
  std::string name_;
  std::string object_json_; ///< The case as the workflow gets it and its checks and scorers read it.
};

struct prepared {
  fs::path                                        file_;
  std::string                                     name_;
  std::string                                     slug_;
  std::string                                     source_;
  std::string                                     sha256_;
  fs::path                                        testdata_;
  fs::path                                        recordings_;
  std::optional<std::string>                      recordings_sha256_;
  std::optional<double>                           estimate_usd_;
  std::size_t                                     recorded_turns_{};
  std::vector<case_file_entry>                    cases_;
  std::map<std::string, std::string, std::less<>> case_files_;
  std::string                                     target_json_;      ///< `{"bundle": "name@N"}` or `{"activity": "type@N"}`.
  std::string                                     target_reference_; ///< The bundle the eval starts children of.
  std::optional<fs::path>                         target_dir_;
  std::vector<std::string>                        checks_;
  std::vector<std::string>                        scorers_;
  std::vector<std::string> grants_;       ///< Each grant as a JSON object, the eval's, store grants not included.
  std::vector<std::string> child_grants_; ///< The capabilities a case's run holds.
  std::uint32_t            concurrency_{4};
  bool                     may_bill_{}; ///< A grant admits a vendor billed in USD.
};

struct load_failure {
  std::string message_;
};

auto failure_text(std::optional<std::string> const& error_json) -> std::string {
  if (!error_json) {
    return "the eval file did not load";
  }
  auto const parsed = json::document::parse(*error_json);
  if (parsed) {
    auto const code    = text_of(parsed->root(), "code");
    auto const message = text_of(parsed->root(), "message");
    if (message) {
      return code ? std::format("{}: {}", *code, *message) : *message;
    }
  }
  return *error_json;
}

/// Rewrites one grant: relative repository paths resolve against @p testdata, and `--model` replaces the models of a vendor in a
/// `turn.call` grant. @p problem is set when an override names a vendor the grant does not allow.
auto write_grant(json::writer& out, json::value grant, fs::path const& testdata, options const& chosen, std::string& problem,
                 bool& billed) -> void {
  auto const capability = text_of(grant, "capability").value_or("");
  out.begin_object();
  for (auto const member : *grant.get_object()) {
    if (member.key_ != "limits") {
      out.key(member.key_).value(member.value_);
      continue;
    }
    out.key("limits").begin_object();
    auto vendors = std::vector<std::string>{};
    if (auto const list = member.value_.at_key("vendors").and_then([](json::value v) { return v.get_array(); })) {
      for (auto const vendor : *list) {
        if (auto const name = vendor.get<std::string>()) {
          vendors.push_back(*name);
        }
      }
    }
    if (capability == "turn.call" || capability == "agent.run") {
      billed = billed || std::ranges::contains(vendors, "claude") || std::ranges::contains(vendors, "anthropic");
    }
    for (auto const limit : *member.value_.get_object()) {
      auto const repository = limit.key_ == "repository" ? limit.value_.get<std::string>().value_or("") : std::string{};
      if (!repository.empty() && !fs::path{repository}.is_absolute()) {
        out.key("repository").value(fs::weakly_canonical(testdata / repository).string());
        continue;
      }
      if (capability == "turn.call" && limit.key_ == "models" && !chosen.models_.empty()) {
        out.key("models").begin_object();
        for (auto const per_vendor : *limit.value_.get_object()) {
          if (auto const swap = chosen.models_.find(per_vendor.key_); swap != chosen.models_.end()) {
            out.key(per_vendor.key_).begin_array().value(std::string_view{swap->second}).end_array();
          } else {
            out.key(per_vendor.key_).value(per_vendor.value_);
          }
        }
        out.end_object();
        continue;
      }
      out.key(limit.key_).value(limit.value_);
    }
    out.end_object();
    for (auto const& [vendor, model] : chosen.models_) {
      if (capability == "turn.call" && !std::ranges::contains(vendors, vendor)) {
        problem = std::format("--model names the vendor {}, which the grant of turn.call does not allow", vendor);
      }
    }
  }
  out.end_object();
}

/// Loads one eval file: evaluates it once for what it declares, resolves its target, cases, grants and recordings.
auto prepare(engine::runtime::runtime& loader, fs::path const& file, options const& chosen, std::string_view principal)
    -> std::expected<prepared, load_failure> {
  auto const fail = [](std::string message) { return std::unexpected(load_failure{std::move(message)}); };
  auto       out  = prepared{};
  out.file_       = file;
  out.name_       = eval_name_of(file);
  auto const stem = file.filename().string().substr(0, file.filename().string().size() - eval_suffix.size());
  out.slug_       = out.name_;
  std::ranges::transform(out.slug_, out.slug_.begin(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ? c : '-';
  });
  if (out.slug_.size() > 64) {
    out.slug_ = out.slug_.substr(out.slug_.size() - 64);
  }
  auto source = read_text(file);
  if (!source) {
    return fail(source.error());
  }
  out.source_     = std::move(*source);
  out.sha256_     = engine::crypto::sha256_hex(out.source_);
  out.testdata_   = file.parent_path() / "testdata" / (stem + "_eval");
  out.recordings_ = out.testdata_ / "recordings.jsonl";

  // The loader: the file as a module, and the workflow's first function, which checks its shape and describes it.
  auto module = std::vector<engine::store::definition_module>{
      {.name_ = "eval_file", .source_sha256_ = out.sha256_, .source_ = out.source_}};
  auto checked = engine::runtime::check_script(loader, R"lua(return require("centurion.eval").describe())lua", surface, "{}",
                                               std::move(module));
  if (!checked) {
    return fail(std::string{checked.error().message()});
  }
  if (checked->status_ != engine::workflow::evaluation_status::completed || !checked->result_json_) {
    return fail(failure_text(checked->error_json_));
  }
  auto const described = json::document::parse(*checked->result_json_);
  if (!described) {
    return fail("the eval file's description is not JSON");
  }
  auto const root = described->root();

  // The target.
  auto const target          = root.at_key("target");
  auto const target_activity = target ? text_of(*target, "activity") : std::nullopt;
  auto       manifest_grants = std::string{"[]"};
  if (target_activity) {
    out.target_json_      = std::format(R"({{"activity":{}}})", quote(*target_activity));
    out.target_reference_ = std::format("{}@1", activity_bundle);
  } else {
    auto const directory = file.parent_path();
    auto       manifest  = engine::runtime::read_bundle(directory, host::workflow_folders::convert_command);
    if (!manifest) {
      return fail(
          std::format("{} names no target and has no bundle beside it: name an activity in `target`", display(out.name_)));
    }
    if (manifest->entry_ != stem + ".lua") {
      return fail(std::format("the bundle beside {} runs {}, not {}.lua: name an activity in `target`, or move the eval "
                              "beside the bundle it tests",
                              display(out.name_), display(manifest->entry_), stem));
    }
    if (!std::ranges::contains(manifest->authorized_principals_, std::string{principal})) {
      return fail(std::format("the target bundle {} does not authorize the principal {}", display(manifest->name_),
                              display(std::string{principal})));
    }
    out.target_dir_       = directory;
    out.target_reference_ = std::format("{}@{}", manifest->name_, manifest->version_);
    out.target_json_      = std::format(R"({{"bundle":{}}})", quote(out.target_reference_));
    if (auto text = read_text(directory / "bundle.json")) {
      if (auto const doc = json::document::parse(*text)) {
        if (auto const grants = doc->root().at_key("needs")) {
          manifest_grants = json::minify(*grants).value_or("[]");
        }
      }
    }
  }

  // The grants: the eval's own, else the target bundle's, with relative repositories resolved and `--model` applied.
  auto const named = root.at_key("grants");
  if (target_activity && !named) {
    return fail("an eval of an activity names its grants");
  }
  auto const grants_doc = json::document::parse(named ? json::minify(*named).value_or("[]") : manifest_grants);
  if (!grants_doc) {
    return fail("the grants are not JSON");
  }
  auto problem = std::string{};
  for (auto const grant : *grants_doc->root().get_array()) {
    auto const capability = text_of(grant, "capability").value_or("");
    if (capability == "store.put" || capability == "store.read") {
      return fail(std::format("{} is the eval's own: it names no grant of {}", display(out.name_), capability));
    }
    if (auto const limits = grant.at_key("limits")) {
      if (auto const repository = limits->at_key("repository").and_then([](json::value v) { return v.get<std::string>(); });
          repository && repository->contains("/REPLACE/")) {
        return fail(
            std::format("a grant of {} holds the placeholder {}: name the eval's own grants", capability, display(*repository)));
      }
    }
    auto writer = json::writer{};
    write_grant(writer, grant, out.testdata_, chosen, problem, out.may_bill_);
    out.grants_.push_back(writer.finish().value_or("{}"));
    out.child_grants_.push_back(capability);
  }
  if (!problem.empty()) {
    return fail(problem);
  }
  std::ranges::sort(out.child_grants_);

  // The checks, the scorers and concurrency.
  auto const names_of = [&root](std::string_view key, std::vector<std::string>& into) {
    if (auto const list = root.at_key(key).and_then([](json::value v) { return v.get_array(); })) {
      for (auto const name : *list) {
        into.push_back(name.get<std::string>().value_or(""));
      }
    }
  };
  names_of("checks", out.checks_);
  names_of("scorers", out.scorers_);
  out.concurrency_ = static_cast<std::uint32_t>(
      root.at_key("concurrency").and_then([](json::value v) { return v.get<std::int64_t>(); }).value_or(4));
  if (chosen.concurrency_) {
    out.concurrency_ = *chosen.concurrency_;
  }

  // The cases: inline, or one JSON object per file under the testdata folder.
  auto seen = std::set<std::string, std::less<>>{};
  auto add  = [&](std::string name, std::string object) -> std::expected<void, load_failure> {
    if (!seen.insert(name).second) {
      return fail(std::format("two cases are named {}", display(name)));
    }
    out.cases_.push_back({.name_ = std::move(name), .object_json_ = std::move(object)});
    return {};
  };
  if (auto const inline_cases = root.at_key("cases").and_then([](json::value v) { return v.get_array(); })) {
    for (auto const each : *inline_cases) {
      if (auto added = add(text_of(each, "name").value_or(""), json::minify(each).value_or("{}")); !added) {
        return std::unexpected(added.error());
      }
    }
  }
  if (auto const files = root.at_key("cases_from").and_then([](json::value v) { return v.get_array(); })) {
    for (auto const each : *files) {
      auto const entry    = each.get<std::string>().value_or("");
      auto const relative = fs::path{entry}.lexically_normal();
      if (relative.is_absolute() || relative.empty() || relative.string().starts_with("..")) {
        return fail(std::format("cases_from names {}, which is not inside the testdata folder", display(entry)));
      }
      auto const path  = out.testdata_ / relative;
      auto       error = std::error_code{};
      if (!fs::is_regular_file(path, error) || fs::file_size(path, error) > max_case_file_bytes) {
        return fail(std::format("the case file {} is not a regular file of at most 1 MiB", display(path.string())));
      }
      auto text = read_text(path);
      if (!text) {
        return fail(text.error());
      }
      auto const parsed = json::document::parse(*text);
      if (!parsed || !parsed->root().get_object()) {
        return fail(std::format("the case file {} is not a JSON object", display(path.string())));
      }
      auto name = text_of(parsed->root(), "name").value_or(path.stem().string());
      if (!is_plain_name(name, 128) || !parsed->root().at_key("input").and_then([](json::value v) { return v.get_object(); })) {
        return fail(
            std::format("the case file {} needs a name (letters, digits, _ . -) and an input object", display(path.string())));
      }
      auto object = json::writer{};
      object.begin_object().key("name").value(std::string_view{name});
      for (auto const member : *parsed->root().get_object()) {
        if (member.key_ != "name") {
          object.key(member.key_).value(member.value_);
        }
      }
      object.end_object();
      out.case_files_.emplace(relative.generic_string(), engine::crypto::sha256_hex(*text));
      if (auto added = add(std::move(name), object.finish().value_or("{}")); !added) {
        return std::unexpected(added.error());
      }
    }
  }
  if (out.cases_.size() > store::max_eval_cases) {
    return fail(std::format("{} has {} cases: an eval has at most {}, the run tree's child ceiling", display(out.name_),
                            out.cases_.size(), store::max_eval_cases));
  }

  // The recordings: their hash, and what the recorded calls cost.
  if (auto error = std::error_code{}; fs::is_regular_file(out.recordings_, error)) {
    auto text = read_text(out.recordings_);
    if (!text) {
      return fail(text.error());
    }
    out.recordings_sha256_ = engine::crypto::sha256_hex(*text);
    auto const parsed      = host::recording::parse(*text);
    if (!parsed) {
      return fail(std::format("the recordings {} do not parse: {}", display(out.recordings_.string()), display(parsed.error())));
    }
    auto total  = 0.0;
    auto priced = false;
    for (auto const& recorded : parsed->entries_) {
      ++out.recorded_turns_;
      if (auto const result = json::document::parse(recorded.result_)) {
        auto const cost =
            result->root().at_pointer("/model_calls/0/cost_usd").and_then([](json::value v) { return v.get<double>(); });
        if (cost) {
          total += *cost;
          priced = true;
        }
      }
    }
    if (priced) {
      out.estimate_usd_ = total;
    }
  }
  return out;
}

/// The cases a `--run` pattern selects: the whole eval when it matches the eval's name, else the cases whose `name:case` it
/// matches.
auto select_cases(prepared& each, options const& chosen) -> bool {
  if (!chosen.run_) {
    return true;
  }
  if (std::regex_search(each.name_, *chosen.run_)) {
    return true;
  }
  std::erase_if(each.cases_,
                [&](case_file_entry const& entry) { return !std::regex_search(each.name_ + ":" + entry.name_, *chosen.run_); });
  return !each.cases_.empty();
}

// ---------------------------------------------------------------------------
// one eval's run

/// A root run's budget: room for 64 cases, each with its turns, tools and judge turns, over a day.
auto eval_budget() -> engine::runtime::run_budget {
  constexpr auto mebibyte = std::uint64_t{1} << 20;
  return engine::runtime::run_budget{.input_bytes_          = 16 * mebibyte,
                                     .result_bytes_         = 16 * mebibyte,
                                     .evidence_bytes_       = 16 * mebibyte,
                                     .activity_concurrency_ = 64,
                                     .attempt_ceiling_      = 65'536,
                                     .run_deadline_         = std::chrono::hours{24},
                                     .effect_log_bytes_     = 512 * mebibyte};
}

struct case_result {
  std::string                    name_;
  std::string                    verdict_;
  std::optional<std::string>     note_;
  std::optional<std::string>     run_id_;
  std::vector<store::eval_score> scores_;
  /// For telemetry: when the verdict was recorded (Unix milliseconds, 0 if none), how long the case took, and what its model
  /// calls cost with the billing of the first of them.
  std::int64_t               recorded_at_ms_{};
  std::int64_t               duration_ms_{};
  std::optional<double>      cost_usd_;
  std::optional<std::string> billing_;
};

struct file_result {
  std::string                                     name_;
  std::string                                     file_;
  fs::path                                        directory_;
  std::string                                     root_run_id_;
  std::string                                     status_{"not_started"};
  std::optional<std::string>                      failure_;
  std::vector<case_result>                        cases_;
  std::int64_t                                    passed_{}, failed_{}, errors_{}, skipped_{};
  std::int64_t                                    duration_ms_{}; ///< From the start of the run to the last verdict read.
  double                                          spent_usd_{};
  std::optional<double>                           ceiling_usd_;
  std::optional<double>                           estimate_usd_;
  store::model_call_metrics                       metrics_;
  std::string                                     eval_sha256_;
  std::map<std::string, std::string, std::less<>> case_files_;
  std::optional<std::string>                      recordings_sha256_;
  std::optional<std::size_t>                      recordings_written_;
  std::optional<std::string>                      recordings_note_;
};

auto write_file_text(fs::path const& directory, std::string const& name, std::string_view text)
    -> std::expected<void, std::string> {
  return write_text(directory / name, text);
}

/// Writes the bundles of one eval: the workflow whose module `eval_file` is the eval file, and the child that runs an activity.
auto write_bundles(fs::path const& directory, prepared const& each, std::string_view principal,
                   std::span<std::string const> grants) -> std::expected<void, std::string> {
  auto const principals = std::format("[{}]", quote(principal));
  auto       manifest   = std::format(
      R"({{"schema_version":2,"name":"{}","version":1,"entry":"main.lua","lua_version":"5.5","engine_version":"{}",)"
      R"("input_contract":{{"schema_version":1,"additional_properties":true,"required":{{}}}},"authorized_principals":{},)"
      R"("purpose":"Runs one eval file.","requires":[],"output_contract":{{"required":{{}}}},"pools":{{}},"options":{{}},)"
      R"("steps":[],"gates":[],"effects":{{"writes":[],"never":[]}},"slots":[],"children":[{}],"needs":[)",
      eval_bundle, surface, principals, quote(each.target_reference_));
  for (auto const& grant : grants) {
    manifest += grant + ",";
  }
  manifest += R"({"capability":"store.put","limits":{"records":["eval_case","eval_summary"]}},)"
              R"({"capability":"store.read","limits":{"records":["model_calls"]}}]})";
  auto const eval_dir = directory / "eval";
  for (auto written : {write_file_text(eval_dir, "bundle.json", manifest),
                       write_file_text(eval_dir, "main.lua", "return require(\"centurion.eval\").run()\n"),
                       write_file_text(eval_dir, "eval_file.lua", each.source_)}) {
    if (!written) {
      return written;
    }
  }
  if (each.target_dir_) {
    return {};
  }
  auto const child = std::format(
      R"({{"schema_version":2,"name":"{}","version":1,"entry":"main.lua","lua_version":"5.5","engine_version":"{}",)"
      R"("input_contract":{{"schema_version":1,"additional_properties":false,"required":{{"activity":"string","input":"object"}}}},)"
      R"("authorized_principals":{},"purpose":"Runs one activity as an eval's target.","requires":[],)"
      R"("output_contract":{{"required":{{}}}},"needs":[],"pools":{{}},"options":{{}},"steps":[],"gates":[],"children":[],)"
      R"("effects":{{"writes":[],"never":[]}},"slots":[]}})",
      activity_bundle, surface, principals);
  constexpr auto main      = std::string_view{R"lua(local input = json.decode(workflow.input())
local body, error_json = workflow.try_activity("target", input.activity, json.encode(input.input),
  { attempt_timeout_ms = 1800000, retry = { max_attempts = 1 } })
if body == nil then
  return workflow.fail(error_json)
end
return workflow.complete(body)
)lua"};
  auto const     child_dir = directory / "activity";
  for (auto written : {write_file_text(child_dir, "bundle.json", child), write_file_text(child_dir, "main.lua", main)}) {
    if (!written) {
      return written;
    }
  }
  return {};
}

/// The input of the eval workflow (`lua/eval.lua`): every part is JSON text already, so it is joined, not re-parsed.
auto workflow_input(prepared const& each, options const& chosen, std::optional<double> ceiling) -> std::string {
  auto text  = std::format(R"({{"mode":"{}","models":{{)", chosen.live_ ? "live" : "replay");
  auto first = true;
  for (auto const& [vendor, model] : chosen.models_) {
    text += std::format("{}{}:{}", first ? "" : ",", quote(vendor), quote(model));
    first = false;
  }
  text += "}";
  if (ceiling) {
    auto number = json::writer{};
    number.value(*ceiling);
    text += ",\"ceiling_usd\":" + number.finish().value_or("0");
  }
  text += std::format(R"(,"concurrency":{},"target":{},"cases":[)", each.concurrency_, each.target_json_);
  for (std::size_t index = 0; index < each.cases_.size(); ++index) {
    text += (index == 0 ? "" : ",") + each.cases_[index].object_json_;
  }
  text += "],\"checks\":[";
  for (std::size_t index = 0; index < each.checks_.size(); ++index) {
    text += (index == 0 ? "" : ",") + quote(each.checks_[index]);
  }
  text += "],\"scorers\":[";
  for (std::size_t index = 0; index < each.scorers_.size(); ++index) {
    text += (index == 0 ? "" : ",") + quote(each.scorers_[index]);
  }
  text += "],\"child_grants\":[";
  for (std::size_t index = 0; index < each.child_grants_.size(); ++index) {
    text += (index == 0 ? "" : ",") + quote(each.child_grants_[index]);
  }
  text += std::format(R"(],"eval_sha256":"{}","case_files":{{)", each.sha256_);
  first = true;
  for (auto const& [name, sha] : each.case_files_) {
    text += std::format("{}{}:\"{}\"", first ? "" : ",", quote(name), sha);
    first = false;
  }
  text += "}";
  if (each.recordings_sha256_) {
    text += std::format(R"(,"recordings_sha256":"{}")", *each.recordings_sha256_);
  }
  return text + "}";
}

auto verdict_count(file_result& result) -> void {
  result.passed_ = result.failed_ = result.errors_ = result.skipped_ = 0;
  for (auto const& each : result.cases_) {
    ++(each.verdict_ == "pass"      ? result.passed_
       : each.verdict_ == "fail"    ? result.failed_
       : each.verdict_ == "skipped" ? result.skipped_
                                    : result.errors_);
  }
}

/// Unbinds the lookup of the cases' runs when the runtime it reads is about to go.
struct unbinder {
  std::shared_ptr<capabilities::store_capability::child_runs> children_;
  unbinder(unbinder const&)                    = delete;
  auto operator=(unbinder const&) -> unbinder& = delete;
  explicit unbinder(std::shared_ptr<capabilities::store_capability::child_runs> children) : children_(std::move(children)) {
  }
  ~unbinder() {
    children_->bind({});
  }
};

/// Reads the eval's own store after its run: the verdicts, the model-call sums and each case's run.
auto read_results(file_result& result, prepared const& each, fs::path const& store_file, std::string const& identity) -> void {
  auto stored  = std::vector<store::stored_eval_case>{};
  auto calls   = std::vector<store::model_call_row>{};
  auto opened  = store::open_reader(store_file, identity);
  auto summary = std::optional<store::stored_eval_summary>{};
  if (opened && *opened) {
    if (auto cases = store::list_eval_cases((*opened)->connection_, result.root_run_id_)) {
      stored = std::move(*cases);
    }
    if (auto found = store::get_eval_summary((*opened)->connection_, result.root_run_id_); found && *found) {
      summary = std::move(**found);
    }
    if (auto rows = store::model_calls((*opened)->connection_, result.root_run_id_)) {
      result.metrics_ = store::summarize_model_calls(*rows);
      calls           = std::move(*rows);
    }
  }
  result.spent_usd_ = result.metrics_.total_.cost_usd_;
  for (std::size_t index = 0; index < each.cases_.size(); ++index) {
    auto entry          = case_result{};
    entry.name_         = each.cases_[index].name_;
    auto const position = static_cast<std::int64_t>(index + 1);
    auto const row      = std::ranges::find_if(stored, [&](auto const& candidate) { return candidate.position_ == position; });
    if (row != stored.end()) {
      entry.verdict_ = row->content_.verdict_;
      entry.note_    = row->content_.note_;
      entry.scores_  = row->content_.scores_;
      entry.run_id_  = row->content_.case_run_id_;
      // A case ran after the one before it was recorded; the first began with the eval's run.
      entry.recorded_at_ms_ = row->recorded_at_ms_;
      auto const before =
          std::ranges::find_if(stored, [&](auto const& candidate) { return candidate.position_ == position - 1; });
      entry.duration_ms_ =
          before != stored.end() ? std::max<std::int64_t>(0, row->recorded_at_ms_ - before->recorded_at_ms_) : std::int64_t{0};
      if (entry.run_id_) {
        for (auto const& call : calls) {
          if (call.caller_run_id_ != *entry.run_id_) {
            continue;
          }
          if (call.cost_usd_) {
            entry.cost_usd_ = entry.cost_usd_.value_or(0.0) + *call.cost_usd_;
          }
          if (!entry.billing_ && call.billing_) {
            entry.billing_ = call.billing_;
          }
        }
      }
    } else {
      entry.verdict_ = "error";
      entry.note_    = std::format("no verdict was recorded: the eval's run ended {}", result.status_);
    }
    result.cases_.push_back(std::move(entry));
  }
  verdict_count(result);
  if (summary) {
    result.ceiling_usd_ = summary->content_.ceiling_usd_;
  }
}

/// Runs one eval file in a runtime, database and store of its own.
auto run_one(prepared const& each, options const& chosen, std::string_view principal, fs::path const& directory,
             std::optional<double> ceiling) -> file_result {
  auto const began          = std::chrono::steady_clock::now();
  auto       result         = file_result{};
  result.name_              = each.name_;
  result.file_              = each.file_.string();
  result.directory_         = directory;
  result.ceiling_usd_       = ceiling;
  result.estimate_usd_      = each.estimate_usd_;
  result.eval_sha256_       = each.sha256_;
  result.case_files_        = each.case_files_;
  result.recordings_sha256_ = each.recordings_sha256_;
  auto const timed          = [&] {
    result.duration_ms_ = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
  };
  auto const fail = [&](std::string message) {
    timed();
    result.status_  = "not_started";
    result.failure_ = std::move(message);
    for (auto const& entry : each.cases_) {
      auto failed     = case_result{};
      failed.name_    = entry.name_;
      failed.verdict_ = "error";
      failed.note_    = result.failure_;
      result.cases_.push_back(std::move(failed));
    }
    verdict_count(result);
    return result;
  };
  if (auto written = write_bundles(directory / "bundles", each, principal, each.grants_); !written) {
    return fail(written.error());
  }
  auto const database   = directory / "centurion.db";
  auto const store_file = directory / "store.db";
  auto const children   = std::make_shared<capabilities::store_capability::child_runs>();
  auto       composed   = daemon::compose_eval(database, {.replay_     = !chosen.live_,
                                                          .recordings_ = each.recordings_,
                                                          .store_file_ = store_file,
                                                          .models_     = chosen.models_,
                                                          .children_   = children});
  if (!composed) {
    return fail(composed.error());
  }
  composed->options_.budget_      = eval_budget();
  composed->options_.start_check_ = grant_list::allowance_check(chosen.allowed_);
  auto host                       = engine::runtime::runtime::open(composed->options_);
  if (!host) {
    return fail(std::string{host.error().message()});
  }
  if (auto recovered = host->recover(); !recovered) {
    return fail(std::string{recovered.error().message()});
  }
  // The store capability names each case's own run from the engine's child groups, which only this runtime can read.
  children->bind([&host](std::string_view root, std::string_view group, std::string_view item) -> std::optional<std::string> {
    auto const items = host->workflows().child_items(root, group);
    if (!items) {
      return std::nullopt;
    }
    for (auto const& each_item : *items) {
      if (each_item.item_key_ == item) {
        return each_item.child_run_id_;
      }
    }
    return std::nullopt;
  });
  auto const unbind      = unbinder{children};
  auto const identifiers = [&host] { return host->new_identifier(); };
  auto       installs    = std::vector<fs::path>{directory / "bundles"};
  if (each.target_dir_) {
    installs.push_back(*each.target_dir_);
  }
  for (auto const& path : installs) {
    if (auto const refused = host::workflow_folders::install_problem(path)) {
      return fail(*refused);
    }
    if (auto installed = engine::runtime::install_bundles(host->bundles(), path, identifiers, engine::runtime::utc_now(),
                                                          host->lua_modules(), host::workflow_folders::convert_command);
        !installed) {
      return fail(std::string{installed.error().message()});
    }
  }
  auto started = engine::runtime::start_bundle_run(*host, {.name_        = std::string{eval_bundle},
                                                           .version_     = 1,
                                                           .input_json_  = workflow_input(each, chosen, ceiling),
                                                           .principal_   = std::string{principal},
                                                           .request_key_ = "eval",
                                                           .budget_      = eval_budget()});
  if (!started) {
    return fail(std::string{started.error().message()});
  }
  result.root_run_id_ = started->id_;
  auto waited         = host->run_until_settled(started->id_, run_timeout);
  if (!waited) {
    result.failure_ = std::string{waited.error().message()};
    result.status_  = "unfinished";
  } else if (waited->outcome_ != engine::scheduler::wait_outcome::settled || !waited->run_) {
    result.failure_ = waited->outcome_ == engine::scheduler::wait_outcome::blocked ? "blocked: " + waited->reason_ : "timed out";
    result.status_  = "unfinished";
  } else {
    result.status_ = std::string{engine::commands::handlers::status_name(waited->run_->status_)};
    if (waited->run_->status_ != engine::store::run_status::completed) {
      result.failure_ = failure_text(waited->run_->error_json_);
    }
  }
  read_results(result, each, store_file, store::identity_of(database));
  timed();

  // --update: the live run's turns, from its effect log, become the recordings; only a run in which every case ran.
  if (chosen.update_ && result.status_ == "completed") {
    if (result.skipped_ > 0 || result.errors_ > 0) {
      result.recordings_note_ = "not updated: a case did not finish";
    } else if (auto turns = local_turns(*host, principal, result.root_run_id_); !turns) {
      result.recordings_note_ = "not updated: " + turns.error();
    } else if (auto exported = host::recording::export_turns(*turns); !exported) {
      result.recordings_note_ = "not updated: " + exported.error();
    } else if (exported->recordings_.entries_.empty() && !fs::exists(each.recordings_)) {
      result.recordings_note_ = "not updated: the run made no model turn";
    } else if (auto made = std::error_code{}; (fs::create_directories(each.recordings_.parent_path(), made), made)) {
      result.recordings_note_ = "not updated: " + made.message();
    } else if (auto saved = host::recording::save(each.recordings_, exported->recordings_); !saved) {
      result.recordings_note_ = "not updated: " + saved.error();
    } else {
      result.recordings_written_ = exported->recordings_.entries_.size();
    }
  }
  return result;
}

/// @p path as one word of a shell command.
auto shell_word(std::string_view path) -> std::string {
  auto const plain = std::ranges::all_of(path, [](char byte) {
    auto const value = static_cast<unsigned char>(byte);
    return (value < 0x80 && std::isalnum(value) != 0) || std::string_view{"/._-+=:@,"}.contains(byte);
  });
  if (plain) {
    return std::string{path};
  }
  auto out = std::string{"'"};
  for (auto const byte : path) {
    out += byte == '\'' ? std::string{"'\\''"} : std::string(1, byte);
  }
  return out + "'";
}

/// Asks, once and before any case runs, for every folder and program the evals need that the command line does not
/// allow. A typed `yes` adds them to @p allowed for this command; nothing is stored, and `config.toml` is neither read
/// nor written. Each eval's runtime refuses a start that needs anything else. An eval whose grants cannot be read for this
/// is left to its start, which says why.
/// @return Nothing when the evals may run, else the exit code after saying why nothing ran.
auto ask_for_grants(engine::commands::context& invocation, std::vector<prepared> const& evals,
                    std::vector<grant_list::item>& allowed) -> std::optional<exit_code> {
  auto       needed = std::vector<grant_list::item>{};
  auto       held   = std::vector<engine::store::capability_grant>{};
  auto       askers = std::vector<std::string>{}; // The evals that need each of `needed`, in words.
  auto const same   = [](grant_list::item const& left, grant_list::item const& right) {
    return left.kind_ == right.kind_ && left.path_ == right.path_;
  };
  for (auto const& each : evals) {
    auto grants = std::vector<engine::store::capability_grant>{};
    for (auto const& text : each.grants_) {
      auto const document = json::document::parse(text);
      if (!document) {
        continue;
      }
      auto const limits = document->root().at_key("limits");
      grants.push_back({text_of(document->root(), "capability").value_or(""),
                        limits ? json::minify(*limits).value_or("{}") : std::string{"{}"}});
    }
    auto const asked = grant_list::asks(grants);
    if (!asked) {
      continue;
    }
    for (auto const& item : *asked) {
      auto const at = static_cast<std::size_t>(std::ranges::find_if(needed, [&](auto const& seen) { return same(seen, item); }) -
                                               needed.begin());
      if (at == needed.size()) {
        needed.push_back(item);
        askers.push_back(std::format("the eval {}", display(each.name_)));
      } else {
        askers[at] += std::format(", the eval {}", display(each.name_));
      }
    }
    held.insert(held.end(), grants.begin(), grants.end());
  }
  auto const wanted = grant_list::not_allowed(needed, allowed);
  if (wanted.empty()) {
    return std::nullopt;
  }
  auto needed_by = std::vector<std::string>{};
  for (auto const& item : wanted) {
    auto const found = std::ranges::find_if(needed, [&](auto const& seen) { return same(seen, item); });
    needed_by.push_back(askers[static_cast<std::size_t>(found - needed.begin())]);
  }
  auto const refused = [&](std::string_view why) {
    invocation.err_ << "error: grant list: nothing was run: " << why << '\n';
    return exit_code::failure;
  };
  auto const question = grant_list::eval_question(wanted, held, needed_by);
  auto const typed    = typed_approval(invocation.err_, question);
  if (!typed) {
    auto flags = std::string{};
    for (auto const& item : wanted) {
      flags += std::format(" {} {}", item.kind_ == grant_list::kind::folder ? "--allow-folder" : "--allow-program",
                           shell_word(item.path_));
    }
    return refused(std::format("there is no terminal to approve at.\n{}\nRun this at a terminal and type yes, or add to "
                               "the command:\n {}",
                               question, flags));
  }
  if (*typed != "yes") {
    return refused("not approved");
  }
  allowed.insert(allowed.end(), wanted.begin(), wanted.end());
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// the report

struct report {
  options                  chosen_;
  std::vector<file_result> files_;
  std::optional<double>    estimate_usd_;
  double                   spent_usd_{};
  std::int64_t             cases_{}, passed_{}, failed_{}, errors_{}, skipped_{};
  bool                     update_failed_{};
};

auto overrun_of(double spent, std::optional<double> ceiling) -> double {
  return ceiling && spent > *ceiling ? spent - *ceiling : 0.0;
}

void write_score(json::writer& out, store::eval_score const& score) {
  out.begin_object().key("name").value(std::string_view{score.name_}).key("kind").value(std::string_view{score.kind_});
  if (score.passed_) {
    out.key("passed").value(*score.passed_);
  }
  if (score.score_) {
    out.key("score").value(*score.score_);
  }
  if (score.threshold_) {
    out.key("threshold").value(*score.threshold_);
  }
  out.key("met").value(score.met_);
  if (score.note_) {
    out.key("note").value(std::string_view{*score.note_});
  }
  out.end_object();
}

auto report_json(report const& all, int code) -> std::string {
  auto out = json::writer{};
  out.begin_object().key("format").value("centurion.eval.v1").key("mode").value(all.chosen_.live_ ? "live" : "replay");
  out.key("models").begin_object();
  for (auto const& [vendor, model] : all.chosen_.models_) {
    out.key(vendor).value(std::string_view{model});
  }
  out.end_object().key("out").value(all.chosen_.out_.string());
  out.key("ceiling_usd");
  if (all.chosen_.live_ && all.chosen_.max_usd_) {
    out.value(*all.chosen_.max_usd_);
  } else {
    out.null();
  }
  out.key("estimate_usd");
  if (all.estimate_usd_) {
    out.value(*all.estimate_usd_);
  } else {
    out.null();
  }
  out.key("spent_usd").value(all.spent_usd_);
  out.key("overrun_usd").value(all.chosen_.live_ ? overrun_of(all.spent_usd_, all.chosen_.max_usd_) : 0.0);
  out.key("totals")
      .begin_object()
      .key("evals")
      .value(all.files_.size())
      .key("cases")
      .value(all.cases_)
      .key("passed")
      .value(all.passed_)
      .key("failed")
      .value(all.failed_)
      .key("errors")
      .value(all.errors_)
      .key("skipped")
      .value(all.skipped_)
      .end_object();
  out.key("evals").begin_array();
  for (auto const& file : all.files_) {
    out.begin_object().key("name").value(std::string_view{file.name_}).key("file").value(std::string_view{file.file_});
    out.key("directory").value(file.directory_.string()).key("root_run_id").value(std::string_view{file.root_run_id_});
    out.key("status").value(std::string_view{file.status_});
    out.key("error");
    if (file.failure_) {
      out.value(std::string_view{*file.failure_});
    } else {
      out.null();
    }
    out.key("eval_sha256").value(std::string_view{file.eval_sha256_}).key("case_files").begin_object();
    for (auto const& [name, sha] : file.case_files_) {
      out.key(name).value(std::string_view{sha});
    }
    out.end_object().key("recordings").begin_object().key("sha256");
    if (file.recordings_sha256_) {
      out.value(std::string_view{*file.recordings_sha256_});
    } else {
      out.null();
    }
    out.key("written");
    if (file.recordings_written_) {
      out.value(*file.recordings_written_);
    } else {
      out.null();
    }
    out.key("note");
    if (file.recordings_note_) {
      out.value(std::string_view{*file.recordings_note_});
    } else {
      out.null();
    }
    out.end_object().key("counts").begin_object().key("total").value(file.cases_.size()).key("passed").value(file.passed_);
    out.key("failed").value(file.failed_).key("errors").value(file.errors_).key("skipped").value(file.skipped_).end_object();
    out.key("spent_usd").value(file.spent_usd_).key("ceiling_usd");
    if (file.ceiling_usd_) {
      out.value(*file.ceiling_usd_);
    } else {
      out.null();
    }
    out.key("overrun_usd").value(overrun_of(file.spent_usd_, file.ceiling_usd_));
    out.key("estimate_usd");
    if (file.estimate_usd_) {
      out.value(*file.estimate_usd_);
    } else {
      out.null();
    }
    out.key("metrics").begin_object();
    write_model_call_totals(out, file.metrics_.total_);
    out.end_object().key("cases").begin_array();
    for (auto const& entry : file.cases_) {
      out.begin_object().key("name").value(std::string_view{entry.name_}).key("verdict").value(std::string_view{entry.verdict_});
      out.key("run_id");
      if (entry.run_id_) {
        out.value(std::string_view{*entry.run_id_});
      } else {
        out.null();
      }
      out.key("note");
      if (entry.note_) {
        out.value(std::string_view{*entry.note_});
      } else {
        out.null();
      }
      out.key("scores").begin_array();
      for (auto const& score : entry.scores_) {
        write_score(out, score);
      }
      out.end_array().end_object();
    }
    out.end_array().end_object();
  }
  out.end_array().key("exit").value(code).end_object();
  return out.finish().value_or("{}");
}

/// The column the text report's right edge sits at.
constexpr auto report_columns = std::size_t{52};

/// The columns a text takes on a terminal: its code points. Names and notes go through `display` first, so only the report's
/// own marks are wider than one byte.
auto columns_of(std::string_view text) -> std::size_t {
  return static_cast<std::size_t>(
      std::ranges::count_if(text, [](char c) { return (static_cast<unsigned char>(c) & 0xC0U) != 0x80U; }));
}

/// @p left and @p right on one line with @p right ending at the report's edge, and two spaces at least between them.
auto across(std::string_view left, std::string_view right) -> std::string {
  auto const used = columns_of(left) + columns_of(right);
  return std::format("{}{}{}", left, std::string(used + 2 > report_columns ? 2 : report_columns - used, ' '), right);
}

/// How long an eval took, for a person: milliseconds under a second, then seconds with a tenth, then minutes.
auto elapsed_text(std::int64_t milliseconds) -> std::string {
  if (milliseconds < 1000) {
    return std::format("{}ms", milliseconds);
  }
  if (milliseconds < 60'000) {
    return std::format("{:.1f}s", static_cast<double>(milliseconds) / 1000.0);
  }
  return std::format("{}m{:02}s", milliseconds / 60'000, milliseconds / 1000 % 60);
}

/// What an eval cost, for a person: cents, or four decimals when it is under a cent but not nothing.
auto cost_text(double amount) -> std::string {
  return amount > 0 && amount < 0.005 ? std::format("${:.4f}", amount) : std::format("${:.2f}", amount);
}

/// The counts of a summary line: passed and failed always, errors and skipped when there are some.
auto counts_text(std::int64_t passed, std::int64_t failed, std::int64_t errors, std::int64_t skipped) -> std::string {
  auto text = std::format("{} passed, {} failed", passed, failed);
  if (errors > 0) {
    text += std::format(", {} error{}", errors, errors == 1 ? "" : "s");
  }
  if (skipped > 0) {
    text += std::format(", {} skipped", skipped);
  }
  return text;
}

/// What one check or score says on its line under a case: a score's value against its threshold, and the note of one that did
/// not hold. The note of a check that held is never shown.
auto outcome_text(store::eval_score const& score) -> std::string {
  auto text = std::string{};
  if (score.kind_ == "score") {
    text = std::format("{:.2f}", score.score_.value_or(0.0));
    if (score.threshold_) {
      text += std::format(" ({} {:.2f})", score.met_ ? ">=" : "<", *score.threshold_);
    }
  }
  if (!score.met_) {
    if (score.note_) {
      text += (text.empty() ? "" : "  ") + display(*score.note_);
    } else if (text.empty()) {
      text = "did not hold";
    }
  }
  return text;
}

void write_text(engine::commands::context& invocation, report const& all, int code) {
  auto&      out     = invocation.out_;
  auto const verbose = all.chosen_.verbose_;
  auto       first   = true;
  for (auto const& file : all.files_) {
    out << (first ? "" : "\n");
    first = false;
    out << across(display(file.name_), all.chosen_.live_ ? "live" : "replay") << "\n";
    if (verbose && !file.root_run_id_.empty()) {
      out << std::format("  run {}\n", display(file.root_run_id_));
    }
    out << "\n";
    if (file.failure_) {
      out << std::format("  the eval's run ended {}: {}\n", display(file.status_), display(*file.failure_));
    }
    for (auto const& entry : file.cases_) {
      auto const held  = std::ranges::count_if(entry.scores_, [](auto const& score) { return score.met_; });
      auto const total = entry.scores_.size();
      auto const shown =
          entry.verdict_ == "error" || entry.verdict_ == "skipped" ? entry.verdict_ : std::format("{}/{}", held, total);
      auto const left = std::format("  {} {}", entry.verdict_ == "pass" ? "✓" : "✗", display(entry.name_));
      out << across(left, shown) << "\n";
      if (verbose && entry.run_id_) {
        out << std::format("      run {}\n", display(*entry.run_id_));
      }
      if (entry.note_) {
        out << std::format("      {}\n", display(*entry.note_));
      }
      for (auto const& score : entry.scores_) {
        if (score.met_ && !verbose) {
          continue;
        }
        auto const detail = outcome_text(score);
        out << std::format("      {} {}{}\n", score.met_ ? "✓" : "✗", display(score.name_), detail.empty() ? "" : "   " + detail);
      }
    }
    out << "\n  " << counts_text(file.passed_, file.failed_, file.errors_, file.skipped_)
        << std::format("   {}   {}\n", elapsed_text(file.duration_ms_), cost_text(file.spent_usd_));
    auto const& total = file.metrics_.total_;
    if (total.calls_ + total.replayed_calls_ > 0) {
      out << std::format("  model calls: {} real, {} replayed{}; latency p50 {} ms, p95 {} ms\n", total.calls_,
                         total.replayed_calls_,
                         total.unpriced_calls_ > 0 ? std::format(", {} unpriced", total.unpriced_calls_) : std::string{},
                         total.latency_p50_ms_.value_or(0), total.latency_p95_ms_.value_or(0));
      out << std::format("  tokens: {}\n", tokens_text(total));
    }
    if (all.chosen_.live_) {
      out << std::format("  spent {} of {}{}\n", dollars(file.spent_usd_),
                         file.ceiling_usd_ ? dollars(*file.ceiling_usd_) : std::string{"no ceiling"},
                         overrun_of(file.spent_usd_, file.ceiling_usd_) > 0
                             ? std::format("; overrun {}", dollars(overrun_of(file.spent_usd_, file.ceiling_usd_)))
                             : std::string{});
    }
    if (file.recordings_written_) {
      out << std::format("  recordings: {} written to {}\n", *file.recordings_written_,
                         display((fs::path{file.file_}.parent_path() / "testdata").string()));
    } else if (file.recordings_note_) {
      out << std::format("  recordings: {}\n", display(*file.recordings_note_));
    }
  }
  if (all.files_.size() > 1) {
    out << std::format("\n{} evals, {} case{}: {}   {}\n", all.files_.size(), all.cases_, all.cases_ == 1 ? "" : "s",
                       counts_text(all.passed_, all.failed_, all.errors_, all.skipped_), cost_text(all.spent_usd_));
  }
  if (all.chosen_.live_ && all.files_.size() > 1) {
    out << std::format("spent {} of {}{}\n", dollars(all.spent_usd_),
                       all.chosen_.max_usd_ ? dollars(*all.chosen_.max_usd_) : std::string{"no ceiling"},
                       overrun_of(all.spent_usd_, all.chosen_.max_usd_) > 0
                           ? std::format("; overrun {}", dollars(overrun_of(all.spent_usd_, all.chosen_.max_usd_)))
                           : std::string{});
  }
  if (verbose) {
    out << std::format("report: {}\n", display((all.chosen_.out_ / "report.json").string()));
  }
  (void)code;
}

// ---------------------------------------------------------------------------
// telemetry: ids and counts, never a name, input, output or note

void emit_telemetry(file_result const& file, bool live, std::chrono::system_clock::time_point started) {
  if (!otel::installed() || file.root_run_id_.empty()) {
    return;
  }
  auto const text = [](std::string key, std::string value) {
    return otel::attribute{.key_ = std::move(key), .value_ = std::move(value)};
  };
  auto const count = [](std::string key, std::int64_t value) { return otel::attribute{.key_ = std::move(key), .value_ = value}; };
  auto const mode  = std::string{live ? "live" : "replay"};
  auto const now   = std::chrono::system_clock::now();
  otel::emit(
      otel::span{.trace_id_       = otel::trace_id_of(file.root_run_id_),
                 .span_id_        = otel::span_id_of("eval:" + file.root_run_id_, 0),
                 .parent_span_id_ = otel::span_id_of(file.root_run_id_, 0),
                 .name_           = "centurion.eval",
                 .kind_           = otel::span_kind::internal,
                 .start_          = started,
                 .end_            = now,
                 .status_         = file.failed_ + file.errors_ + file.skipped_ > 0 || file.failure_ ? otel::span_status::error
                                                                                                     : otel::span_status::unset,
                 .attributes_ = {text("root_run_id", file.root_run_id_), text("mode", mode),
                                 text("path_sha256", engine::crypto::sha256_hex(file.file_)),
                                 count("cases", static_cast<std::int64_t>(file.cases_.size())), count("passed", file.passed_),
                                 count("failed", file.failed_), count("errors", file.errors_), count("skipped", file.skipped_)},
                 .links_      = {}});
  // One span for each case that has a verdict, under the eval's: the case's name stays out, its digest names it.
  for (auto index = std::size_t{}; index < file.cases_.size(); ++index) {
    auto const& each = file.cases_[index];
    if (each.recorded_at_ms_ == 0) {
      continue;
    }
    auto const ended  = std::chrono::system_clock::time_point{std::chrono::milliseconds{each.recorded_at_ms_}};
    auto const begun  = ended - std::chrono::milliseconds{each.duration_ms_};
    auto       fields = otel::attributes{count("case_index", static_cast<std::int64_t>(index + 1)),
                                         text("case_key_sha256", engine::crypto::sha256_hex(each.name_)),
                                         text("verdict", each.verdict_), count("duration_ms", each.duration_ms_)};
    if (each.cost_usd_) {
      fields.push_back(otel::attribute{.key_ = "cost_usd", .value_ = *each.cost_usd_});
    }
    if (each.billing_) {
      fields.push_back(text("billing", *each.billing_));
    }
    auto links = std::vector<otel::span_link>{};
    if (each.run_id_) {
      links.push_back(
          otel::span_link{.trace_id_ = otel::trace_id_of(file.root_run_id_), .span_id_ = otel::span_id_of(*each.run_id_, 0)});
    }
    otel::emit(otel::span{.trace_id_ = otel::trace_id_of(file.root_run_id_),
                          .span_id_  = otel::span_id_of("eval-case:" + file.root_run_id_, static_cast<std::uint64_t>(index + 1)),
                          .parent_span_id_ = otel::span_id_of("eval:" + file.root_run_id_, 0),
                          .name_           = "centurion.eval.case",
                          .kind_           = otel::span_kind::internal,
                          .start_          = begun,
                          .end_            = ended,
                          .status_         = each.verdict_ == "pass" || each.verdict_ == "skipped" ? otel::span_status::unset
                                                                                                   : otel::span_status::error,
                          .attributes_     = std::move(fields),
                          .links_          = std::move(links)});
  }
  for (auto const& [verdict, number] : {std::pair{"pass", file.passed_}, std::pair{"fail", file.failed_},
                                        std::pair{"error", file.errors_}, std::pair{"skipped", file.skipped_}}) {
    if (number > 0) {
      otel::emit(otel::metric_point{.name_       = "centurion.eval.cases",
                                    .unit_       = "{case}",
                                    .instrument_ = otel::instrument::counter,
                                    .value_      = static_cast<double>(number),
                                    .attributes_ = {text("mode", mode), text("verdict", verdict)},
                                    .time_       = now});
    }
  }
}

// ---------------------------------------------------------------------------
// --new: an eval file to start from

/// True when @p name can stand as a Lua field name without brackets: an identifier that is not a keyword.
auto is_lua_identifier(std::string_view name) -> bool {
  constexpr auto keywords = std::array<std::string_view, 22>{
      "and", "break", "do",  "else", "elseif", "end",    "false",  "for",  "function", "goto",  "if",
      "in",  "local", "nil", "not",  "or",     "repeat", "return", "then", "true",     "until", "while"};
  return !name.empty() && !(name.front() >= '0' && name.front() <= '9') && std::ranges::all_of(name, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
  }) && std::ranges::find(keywords, name) == keywords.end();
}

/// The fields of the example case's input, one line each: every field the bundle's input contract requires, with a value of its
/// declared type to replace. Empty when the contract requires none.
auto example_input(std::string_view contract_json) -> std::expected<std::string, std::string> {
  auto const contract = json::document::parse(contract_json);
  if (!contract) {
    return std::unexpected("the bundle's input contract is not JSON");
  }
  auto fields = std::string{};
  if (auto const required = contract->root().at_key("required").and_then([](json::value v) { return v.get_object(); })) {
    for (auto const member : *required) {
      auto const type = member.value_.get<std::string>().value_or("any");
      // An empty Lua table is an array in JSON, so an object and an array say which they are.
      auto const value = type == "number"    ? "0"
                         : type == "boolean" ? "false"
                         : type == "object"  ? "json.object({})"
                         : type == "array"   ? "json.array({})"
                         : type == "null"    ? "json.null"
                                             : "\"example\"";
      if (!std::ranges::all_of(member.key_, [](char c) { return c >= 32 && c <= 126 && c != '"' && c != '\\'; })) {
        return std::unexpected(std::format("the input contract names the field {}, which this template cannot write",
                                           display(std::string{member.key_})));
      }
      auto const key = is_lua_identifier(member.key_) ? std::string{member.key_} : std::format("[\"{}\"]", member.key_);
      fields += std::format("{}{} = {}", fields.empty() ? "" : ", ", key, value);
    }
  }
  return fields;
}

/// The message the template's example check fails with: it tells the author what to do.
constexpr auto example_check_message = std::string_view{"replace this example check with one that tests the bundle's output"};

/// The text of a new eval file for the bundle @p name whose input contract is @p contract_json.
auto new_eval_text(std::string_view name, std::string_view contract_json) -> std::expected<std::string, std::string> {
  auto input = example_input(contract_json);
  if (!input) {
    return std::unexpected(std::move(input.error()));
  }
  return std::format(R"lua(-- Eval: the {} bundle.
local eval = {{ checks = {{}} }}

-- GRANTS: the bundle's, unless named here.

-- CASES
-- A case is a name and the input the bundle requires; any other field is for the checks to read.
eval.cases = {{
  {{ name = "example", input = {} }},
}}

-- CHECKS

-- Replace this example. A check returns true when the output is right, false when it is not, and a note that says what it
-- found. Use `scorers` for a score from 0 to 1, such as a model's judgement.
function eval.checks.replace_me(case, output)
  return false, "{}"
end

return eval
)lua",
                     name, input->empty() ? "json.object({})" : std::format("{{ {} }}", *input), example_check_message);
}

/// `centurion eval --new DIR`: writes `<entry>_eval.lua` beside the bundle in @p directory, and nothing else.
auto write_new_eval(engine::commands::context& invocation, eval_arguments const& args) -> exit_code {
  auto const usage = [&](std::string_view message) {
    invocation.err_ << "error: " << message << '\n';
    return exit_code::usage;
  };
  if (args.live_ || args.update_ || !args.models_.empty() || args.max_usd_ || args.concurrency_ || args.run_ || args.out_ ||
      args.verbose_ || !args.packages_.empty()) {
    return usage("--new writes a file and runs nothing: it takes no other option and no package");
  }
  auto const directory = fs::path{*args.new_};
  auto const manifest  = engine::runtime::read_bundle(directory, host::workflow_folders::convert_command);
  if (!manifest) {
    return usage(std::format("{} holds no bundle to write an eval for: {}", display(directory.string()),
                             display(std::string{manifest.error().message()})));
  }
  auto const entry = fs::path{manifest->entry_};
  if (entry.has_parent_path() || entry.extension() != ".lua") {
    return usage(std::format("the bundle in {} runs {}: an eval sits beside the bundle and is named after an entry file of "
                             "the form <name>.lua in the bundle's own folder",
                             display(directory.string()), display(manifest->entry_)));
  }
  auto const file  = directory / (entry.stem().string() + std::string{eval_suffix});
  auto       error = std::error_code{};
  if (fs::exists(fs::symlink_status(file, error))) {
    return usage(std::format("{} exists already: nothing was written", display(file.string())));
  }
  auto text = new_eval_text(manifest->name_, manifest->input_contract_json_);
  if (!text) {
    return usage(text.error());
  }
  if (auto written = write_text(file, *text); !written) {
    return usage(written.error());
  }
  invocation.out_ << std::format("wrote {}\nreplace the example check, then run: centurion eval {}\n", display(file.string()),
                                 display(directory.string()));
  return exit_code::ok;
}

} // namespace

auto eval(engine::commands::context& invocation, eval_arguments const& args) -> engine::commands::exit_code {
  auto const usage = [&](std::string_view message) {
    invocation.err_ << "error: " << message << '\n';
    return exit_code::usage;
  };
  if (args.new_) {
    return write_new_eval(invocation, args);
  }
  auto parsed = parse_options(args);
  if (!parsed) {
    return usage(parsed.error());
  }
  auto chosen = std::move(*parsed);

  auto files = std::vector<fs::path>{};
  for (auto const& package : chosen.packages_) {
    if (auto found = discover_in(package, files); !found) {
      return usage(found.error());
    }
  }
  std::ranges::sort(files);
  files.erase(std::ranges::unique(files).begin(), files.end());
  if (files.empty()) {
    return usage("no eval file found: an eval is a file named <name>_eval.lua");
  }

  // Load every eval before anything runs: one that does not load is a usage error, and nothing has been spent.
  auto evals = std::vector<prepared>{};
  {
    auto loader = daemon::compose_eval(":memory:", daemon::eval_runtime{});
    if (!loader) {
      return usage(display(loader.error()));
    }
    auto host = engine::runtime::runtime::open(loader->options_);
    if (!host) {
      return usage(display(std::string{host.error().message()}));
    }
    auto broken = false;
    for (auto const& file : files) {
      auto each = prepare(*host, file, chosen, invocation.principal_);
      if (!each) {
        invocation.err_ << std::format("error: {}: {}\n", display(eval_name_of(file)), each.error().message_);
        broken = true;
        continue;
      }
      if (each->cases_.empty()) {
        invocation.err_ << std::format("error: {}: the eval has no case\n", display(each->name_));
        broken = true;
        continue;
      }
      evals.push_back(std::move(*each));
    }
    if (broken) {
      return exit_code::usage;
    }
  }
  std::erase_if(evals, [&](prepared& each) { return !select_cases(each, chosen); });
  if (evals.empty()) {
    return usage(std::format("--run {} selects no eval or case", display(chosen.run_text_.value_or(""))));
  }

  // The cost bounds, before any run starts.
  auto estimate = std::optional<double>{};
  if (chosen.live_) {
    for (auto const& each : evals) {
      if (each.may_bill_ && !chosen.max_usd_) {
        return usage(std::format("{} may call a vendor billed in USD (claude or anthropic): a live eval needs --max-usd",
                                 display(each.name_)));
      }
      if (each.estimate_usd_) {
        estimate = estimate.value_or(0.0) + *each.estimate_usd_;
      }
    }
    if (!invocation.json_) {
      invocation.out_ << (estimate ? std::format("estimate from the recordings: {}", dollars(*estimate))
                                   : std::string{"estimate from the recordings: unknown"})
                      << (chosen.max_usd_ ? std::format(", ceiling {}\n", dollars(*chosen.max_usd_))
                                          : std::string{", no ceiling\n"});
    }
    if (estimate && chosen.max_usd_ && *estimate > *chosen.max_usd_) {
      return usage(
          std::format("the estimate {} is above --max-usd {}: nothing was run", dollars(*estimate), dollars(*chosen.max_usd_)));
    }
  }

  if (auto const stopped = ask_for_grants(invocation, evals, chosen.allowed_)) {
    return *stopped;
  }

  auto error = std::error_code{};
  fs::create_directories(chosen.out_, error);
  if (error) {
    return usage(std::format("cannot create {}: {}", display(chosen.out_.string()), error.message()));
  }
  auto all          = report{};
  all.chosen_       = chosen;
  all.estimate_usd_ = estimate;
  auto index        = 0;
  for (auto const& each : evals) {
    auto const started = std::chrono::system_clock::now();
    auto       ceiling = std::optional<double>{};
    if (chosen.live_ && chosen.max_usd_) {
      ceiling = std::max(0.0, *chosen.max_usd_ - all.spent_usd_);
    }
    auto result =
        run_one(each, chosen, invocation.principal_, chosen.out_ / std::format("{:02}-{}", ++index, each.slug_), ceiling);
    all.spent_usd_ += result.spent_usd_;
    all.cases_ += static_cast<std::int64_t>(result.cases_.size());
    all.passed_ += result.passed_;
    all.failed_ += result.failed_;
    all.errors_ += result.errors_;
    all.skipped_ += result.skipped_;
    all.update_failed_ = all.update_failed_ || (chosen.update_ && result.recordings_note_.has_value());
    emit_telemetry(result, chosen.live_, started);
    all.files_.push_back(std::move(result));
  }
  auto const clean = all.failed_ + all.errors_ + all.skipped_ == 0 && !all.update_failed_ &&
                     std::ranges::all_of(all.files_, [](file_result const& file) { return file.status_ == "completed"; });
  auto const code  = clean ? 0 : 1;
  auto const text  = report_json(all, code);
  if (auto written = write_text(chosen.out_ / "report.json", text + "\n"); !written) {
    invocation.err_ << "error: " << display(written.error()) << '\n';
  }
  if (invocation.json_) {
    invocation.out_ << text << '\n';
  } else {
    write_text(invocation, all, code);
  }
  return clean ? exit_code::ok : exit_code::failure;
}

} // namespace centurion::cmd::centurion
