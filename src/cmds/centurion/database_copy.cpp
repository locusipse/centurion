// `db backup`, `db restore` and `db rejoin`: the command line of `centurion.host.database_copy` and `database_rejoin`.
module;

#include <cstdio>
#include <unistd.h>

module centurion.cmd.centurion.application;

import std;
import centurion.daemon;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.host.database_copy;
import centurion.host.database_rejoin;

namespace centurion::cmd::centurion {
namespace {

namespace copies = host::database_copy;
namespace fs     = std::filesystem;
using engine::commands::exit_code;

constexpr auto restore_format = std::string_view{"centurion.db-restore.v1"};

auto refused(engine::commands::context& invocation, copies::failure const& why) -> exit_code {
  invocation.err_ << std::format("error: {}: {}\n", copies::code_name(why.code_), why.message_);
  return exit_code::failure;
}

auto usage(engine::commands::context& invocation, std::string_view message) -> exit_code {
  invocation.err_ << "error: " << message << '\n';
  return exit_code::usage;
}

auto descriptor(std::optional<std::uint64_t> number) -> std::optional<int> {
  // One too large for a descriptor is one that is not open.
  return number.transform([](std::uint64_t each) { return std::in_range<int>(each) ? static_cast<int>(each) : -1; });
}

auto locks(std::optional<std::uint64_t> serve, std::optional<std::uint64_t> work) -> copies::caller_locks {
  return {.serve_ = descriptor(serve), .work_ = descriptor(work)};
}

auto selected(engine::commands::context& invocation) {
  auto files = copies::select(invocation.options_.database_.path_);
  if (files) {
    files->option_ = daemon::named_option();
  }
  return files;
}

auto status(engine::commands::context& invocation) -> exit_code {
  auto const files = selected(invocation);
  if (!files) {
    return refused(invocation, files.error());
  }
  auto const owed = copies::unfinished(files->named_);
  if (!owed) {
    return refused(invocation, owed.error());
  }
  if (invocation.json_) {
    auto out = engine::json::writer{};
    out.begin_object().key("format").value(restore_format).key("unfinished");
    if (*owed) {
      out.begin_object().key("from").value((**owed).from_.string()).key("for").value((**owed).for_);
      out.key("set_aside").value((**owed).set_aside_.string()).key("standing").value((**owed).standing_).end_object();
    } else {
      out.null();
    }
    invocation.out_ << out.end_object().finish().value_or("{}") << '\n';
  } else {
    invocation.out_ << (*owed ? copies::advice(**owed, files->option_) : std::string{"no restore is unfinished"}) << '\n';
  }
  return exit_code::ok;
}

auto whole(fs::path const& folder) -> std::string {
  return folder.string();
}

/// The size of what a backup holds.
auto bytes_of(copies::manifest const& each) -> std::uint64_t {
  auto total = std::uint64_t{0};
  for (auto const& file : each.files_) {
    total += file.bytes_;
  }
  return total;
}

/// One line for each, for a person to choose from.
auto lines(std::vector<copies::manifest> const& backups) -> std::string {
  auto out = std::string{};
  for (auto const& each : backups) {
    out += std::format("  {}  for Centurion {}, made {}, {} MB, of {}\n", whole(each.folder_), each.version_, each.made_,
                       (bytes_of(each) >> 20U) + 1, each.files_[0].from_.string());
  }
  return out;
}

auto report_check(engine::commands::context& invocation, copies::selection const& files, std::string_view from) -> exit_code {
  auto const owed = copies::unfinished(files.named_);
  if (!owed) {
    return refused(invocation, owed.error());
  }
  auto const backups = from.empty() ? copies::candidates(files) : std::vector<copies::manifest>{};
  auto       listed  = std::vector<fs::path>{};
  for (auto const& each : backups) {
    listed.push_back(each.folder_);
  }
  if (!from.empty()) {
    listed.emplace_back(from);
  }
  // What a restore with no folder named would take.
  auto const chosen   = !from.empty()        ? std::optional<fs::path>{fs::path{from}}
                        : *owed              ? std::optional<fs::path>{(**owed).from_}
                        : listed.size() == 1 ? std::optional<fs::path>{listed.front()}
                                             : std::nullopt;
  auto const standing = copies::standing(files);
  auto       out      = engine::json::writer{};
  out.begin_object().key("format").value(restore_format).key("done").value(false);
  // With nothing standing there is no version of it.
  out.key("standing_version");
  if (standing == "none") {
    out.null();
  } else {
    out.value(copies::standing_version(files));
  }
  out.key("chosen");
  if (chosen) {
    out.value(chosen->string());
  } else {
    out.null();
  }
  out.key("backups").begin_array();
  auto text   = std::string{};
  auto any    = false;
  auto failed = std::optional<copies::failure>{};
  for (auto const& folder : listed) {
    auto const found   = copies::check(files, folder);
    auto const named   = std::ranges::find(backups, folder, &copies::manifest::folder_);
    auto const version = found ? found->copy_.version_ : (named == backups.end() ? std::string{"unknown"} : named->version_);
    out.begin_object().key("folder").value(folder.string()).key("version").value(version);
    out.key("made").value(found ? found->copy_.made_ : std::string{});
    out.key("bytes").value(found ? bytes_of(found->copy_) : std::uint64_t{0});
    out.key("sound").value(found.has_value());
    out.key("problem").value(found ? std::string{} : found.error().message_);
    out.key("room").value(found && found->no_room_.empty()).end_object();
    if (found) {
      any = true;
      text += std::format("{} is a sound backup of these files, for Centurion {}\n", folder.string(), version);
      if (!found->no_room_.empty()) {
        text += std::format("there is no room to put it back now: {}\n", found->no_room_);
      }
    } else {
      failed = found.error();
      text += std::format("{}: {}\n", folder.string(), found.error().message_);
    }
  }
  out.end_array().key("sound").value(any).key("standing").value(standing).end_object();
  if (invocation.json_) {
    invocation.out_ << out.finish().value_or("{}") << '\n';
  } else {
    invocation.out_ << (listed.empty() ? std::string{"there is no backup of these files\n"} : text);
  }
  // A folder that was named and cannot be put back is a failure, and so is having nothing that can be.
  if (!from.empty() && failed) {
    return refused(invocation, *failed);
  }
  return any ? exit_code::ok : exit_code::failure;
}

auto report(engine::commands::context& invocation, std::string_view from, std::string_view version, std::string_view aside)
    -> exit_code {
  auto error = std::error_code{};
  if (invocation.json_) {
    auto out = engine::json::writer{};
    out.begin_object().key("format").value(restore_format).key("done").value(true);
    out.key("restored").value(from).key("version").value(version).key("set_aside").value(aside).end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  invocation.out_ << std::format("restored {}, a backup for Centurion {}", from, version);
  if (aside.empty()) {
    invocation.out_ << "; nothing stood there\n";
    return exit_code::ok;
  }
  invocation.out_ << std::format("; what stood is in {}\n", aside);
  if (!fs::exists(fs::path{aside} / "copy.json", error)) {
    invocation.out_ << "what stood was damaged: its files are kept as they were and are not a backup\n";
  }
  return exit_code::ok;
}

// What a person types when asked at the terminal; none when there is no terminal to ask at.
auto ask(std::ostream& out, std::string_view question) -> std::optional<std::string> {
  if (::isatty(STDIN_FILENO) == 0 || ::isatty(STDERR_FILENO) == 0) {
    return std::nullopt;
  }
  out << question << "\nType yes to restore it: " << std::flush;
  auto line = std::string{};
  return std::getline(std::cin, line) ? std::optional{line} : std::optional{std::string{}};
}

// The test seam of `set_restore_prompt`.
restore_prompt_type restore_prompt;

} // namespace

/// @cond implementation
auto set_restore_prompt(restore_prompt_type prompt) -> void {
  restore_prompt = std::move(prompt);
}

auto database_backup(engine::commands::context& invocation, database_backup_arguments const& args) -> exit_code {
  auto const files = selected(invocation);
  if (!files) {
    return refused(invocation, files.error());
  }
  auto const made = copies::backup(*files, version(), locks(args.serve_, args.work_));
  if (!made) {
    return refused(invocation, made.error());
  }
  // The backup stands whatever becomes of the older ones. In JSON mode what became of them goes to stderr.
  auto const older = copies::prune(*files, *made, locks(args.serve_, args.work_));
  auto&      said  = invocation.json_ ? invocation.err_ : invocation.out_;
  auto const tell  = [&] {
    if (!older) {
      said << std::format("the older backups were kept: {}\n", older.error().message_);
      return;
    }
    for (auto const& each : *older) {
      if (each.removed_ && each.why_.empty()) {
        said << std::format("removed {}, which this backup replaces\n", each.backup_.folder_.string());
      } else {
        said << std::format("{} {}: {}\n", each.removed_ ? "removed" : "kept", each.backup_.folder_.string(), each.why_);
      }
    }
    if (std::ranges::any_of(*older, [](copies::older_backup const& each) { return !each.removed_; })) {
      said << "to delete a kept backup, remove its folder, named above, when no restore is unfinished and nobody goes back to "
              "its version or needs what "
              "only it holds\n";
    }
  };
  if (invocation.json_) {
    auto listed = older ? *older : std::vector<copies::older_backup>{};
    if (!older) {
      for (auto& each : copies::kept(*files)) {
        if (!each.set_aside_ && each.folder_ != made->folder_) {
          listed.push_back({.backup_ = std::move(each), .why_ = older.error().message_});
        }
      }
    }
    invocation.out_ << copies::to_json(*made, &listed) << '\n';
    tell();
    return exit_code::ok;
  }
  for (auto const& each : made->files_) {
    if (each.sha256_.empty()) {
      invocation.out_ << std::format("there is no file at {}; the backup holds none\n", each.from_.string());
    } else {
      invocation.out_ << std::format("backed up {}\n", each.from_.string());
    }
  }
  invocation.out_ << std::format("into {}, for Centurion {}\n", made->folder_.string(), made->version_);
  if (made->version_ == "unknown") {
    invocation.out_ << "which Centurion used these files last is not known, so it is restored only when named\n";
  }
  tell();
  return exit_code::ok;
}

auto database_rejoin(engine::commands::context& invocation, database_rejoin_arguments const& args) -> exit_code {
  auto const files = selected(invocation);
  if (!files) {
    return refused(invocation, files.error());
  }
  auto const found = host::database_rejoin::rejoin(*files, args.check_, CENTURION_VERSION, locks(args.serve_, args.work_));
  if (!found) {
    return refused(invocation, found.error());
  }
  if (invocation.json_) {
    invocation.out_ << host::database_rejoin::to_json(*found) << '\n';
  } else {
    invocation.out_ << std::format("database:   {}\nstore:      {}\n", found->database_, found->store_);
    if (!found->remembered_.empty()) {
      invocation.out_ << std::format("remembered: {}\n", found->remembered_);
    }
    for (auto const& each : found->unfinished_) {
      invocation.out_ << std::format("unfinished: {}  {}@{}  principal {}  {}\n", each.id_, display(each.workflow_),
                                     each.version_, each.principal_.empty() ? "unknown" : display(each.principal_), each.state_);
    }
    if (found->at_remembered_ == "nothing") {
      invocation.out_ << std::format("there is nothing at {} to compare with\n", found->remembered_);
    } else if (found->at_remembered_ == "not_engine_database") {
      invocation.out_ << std::format("what is at {} is not a database of the engine, so it holds no runs\n", found->remembered_);
    }
    if (found->missing_ != 0) {
      invocation.out_ << std::format("{} of the runs that the store names {} not in this database\n", found->missing_,
                                     found->missing_ == 1 ? "is" : "are");
    }
    if (found->uncompared_ != 0) {
      auto const with = found->remembered_.empty() ? std::string{"there is no other path to compare with"}
                                                   : std::format("nothing at {} holds runs", found->remembered_);
      invocation.out_ << std::format("warning: {} unfinished run{} here could not be compared with anything ({}): no other "
                                     "copy of this home may go on with them. Copy a home only after its daemon has stopped, "
                                     "with every file beside the database\n",
                                     found->uncompared_, found->uncompared_ == 1 ? "" : "s", with);
    }
    if (found->label_unknown_) {
      invocation.out_ << "the version that used the database last is not known: backups are labelled unknown\n";
    }
    if (found->state_ == "no_store") {
      invocation.out_ << (found->uncompared_ == 0 ? "there is no store: nothing to do\n"
                                                  : "there is no store: nothing is written\n");
    } else if (found->state_ == "unnamed") {
      invocation.out_ << (found->uncompared_ == 0 ? "the store names no database yet: nothing to do\n"
                                                  : "the store names no database yet: nothing is written\n");
    } else if (found->state_ == "belongs") {
      invocation.out_ << "the store belongs to this database: nothing to do\n";
    } else if (!found->refusal_) {
      invocation.out_ << (found->done_ ? "the store now belongs to this database\n"
                                       : "the store would be made to belong to this database\n");
    }
  }
  if (found->refusal_) {
    invocation.err_ << std::format("error: {}: {}\n", found->refusal_->code_, found->refusal_->message_);
    return exit_code::failure;
  }
  return exit_code::ok;
}

auto database_restore(engine::commands::context& invocation, database_restore_arguments const& args) -> exit_code {
  if (args.status_) {
    if (args.check_ || args.yes_ || !args.from_.empty()) {
      return usage(invocation, "--status takes no other option");
    }
    return status(invocation);
  }
  auto const files = selected(invocation);
  if (!files) {
    return refused(invocation, files.error());
  }
  if (args.check_) {
    return report_check(invocation, *files, args.from_);
  }
  auto const owed = copies::unfinished(files->named_);
  if (!owed) {
    return refused(invocation, owed.error());
  }
  auto from = fs::path{args.from_};
  if (from.empty() && *owed) {
    from = (**owed).from_;
  }
  if (from.empty()) {
    auto const backups = copies::candidates(*files);
    if (backups.empty()) {
      auto others = std::string{};
      for (auto const& each : copies::kept(*files)) {
        if (!each.set_aside_) {
          others +=
              std::format("\n  {}: {}", each.folder_.string(),
                          each.version_ == "unknown" ? "which Centurion it is for is not known" : "it was made of other files");
        }
      }
      auto const folder = copies::backups_folder(*files).string();
      return refused(invocation,
                     {.code_    = copies::code::no_backup,
                      .message_ = others.empty()
                                      ? std::format("there is no backup of these files in {}", folder)
                                      : std::format("no backup in {} is taken without being named; name one with --from:{}",
                                                    folder, others)});
    }
    if (backups.size() > 1) {
      return refused(invocation,
                     {.code_    = copies::code::several,
                      .message_ = std::format("several backups could be meant; name one with --from:\n{}", lines(backups))});
    }
    from = backups.front().folder_;
  }
  // Checked before the question, so that nobody is asked about one that cannot be put back.
  auto const found = copies::check(*files, from);
  if (!found) {
    return refused(invocation, found.error());
  }
  auto const of = found->copy_.version_;
  if (of != version() && !args.yes_) {
    auto const question = std::format("This backup is from {}, but this is Centurion {}.", of, version());
    auto const answer   = restore_prompt ? restore_prompt(question) : ask(invocation.err_, question);
    if (!answer || *answer != "yes") {
      return refused(invocation, {.code_    = copies::code::unconfirmed,
                                  .message_ = std::format("{} Nothing was changed; give --yes to restore it", question)});
    }
  }
  auto const aside = copies::restore(*files, from, version(), locks(args.serve_, args.work_));
  if (!aside) {
    return refused(invocation, aside.error());
  }
  return report(invocation, found->copy_.folder_.string(), of, aside->string());
}
/// @endcond

} // namespace centurion::cmd::centurion
