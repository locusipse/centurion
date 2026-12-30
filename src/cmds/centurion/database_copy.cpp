// `db copy` and `db restore`: the command line of `centurion.host.database_copy`.
module;

module centurion.cmd.centurion.application;

import std;
import centurion.engine.commands;
import centurion.engine.json;
import centurion.host.database_copy;

namespace centurion::cmd::centurion {
namespace {

namespace copies = host::database_copy;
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
  return copies::select(invocation.options_.database_.path_);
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
    invocation.out_ << (*owed ? copies::advice(**owed) : std::string{"no restore is unfinished"}) << '\n';
  }
  return exit_code::ok;
}

auto report_check(engine::commands::context& invocation, copies::checked const& found) -> exit_code {
  auto const folder = found.copy_.folder_.string();
  if (invocation.json_) {
    auto out = engine::json::writer{};
    out.begin_object().key("format").value(restore_format).key("done").value(false);
    out.key("restored").value(folder).key("set_aside").value("").key("sound").value(true);
    out.key("room").value(found.no_room_.empty()).key("standing").value(found.standing_).end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  invocation.out_ << std::format("{} is a sound copy of these files\n", folder);
  if (!found.no_room_.empty()) {
    invocation.out_ << std::format("there is no room to put it back now: {}\n", found.no_room_);
  }
  if (found.standing_ == "damaged") {
    invocation.out_ << "the database that stands is damaged, and a restore will refuse to replace it\n";
  }
  return exit_code::ok;
}

auto report(engine::commands::context& invocation, std::string_view from, std::string_view aside) -> exit_code {
  auto error = std::error_code{};
  if (invocation.json_) {
    auto out = engine::json::writer{};
    out.begin_object().key("format").value(restore_format).key("done").value(true);
    out.key("restored").value(from).key("set_aside").value(aside).end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
  } else if (aside.empty()) {
    invocation.out_ << std::format("restored {}; nothing stood there\n", from);
  } else {
    invocation.out_ << std::format("restored {}; what stood is in {}\n", from, aside);
    if (!std::filesystem::exists(std::filesystem::path{aside} / "copy.json", error)) {
      invocation.out_ << "what stood was damaged: its files are kept as they were and are not a copy\n";
    }
  }
  return exit_code::ok;
}

} // namespace

/// @cond implementation
auto database_copy(engine::commands::context& invocation, database_copy_arguments const& args) -> exit_code {
  if (args.to_.empty() || args.of_.empty()) {
    return usage(invocation, "give --to, a new folder, and --of, the Centurion that has been using the files");
  }
  auto const files = selected(invocation);
  if (!files) {
    return refused(invocation, files.error());
  }
  auto const made = copies::copy(*files, args.to_, args.of_, version(), locks(args.serve_, args.work_));
  if (!made) {
    return refused(invocation, made.error());
  }
  if (invocation.json_) {
    invocation.out_ << copies::to_json(*made) << '\n';
    return exit_code::ok;
  }
  for (auto const& each : made->files_) {
    if (each.sha256_.empty()) {
      invocation.out_ << std::format("there is no file at {}; the copy holds none\n", each.from_.string());
    } else {
      invocation.out_ << std::format("copied {}\n", each.from_.string());
    }
  }
  invocation.out_ << std::format("into {}, for Centurion {}\n", made->folder_.string(), made->of_);
  return exit_code::ok;
}

auto database_restore(engine::commands::context& invocation, database_restore_arguments const& args) -> exit_code {
  auto const writes = !args.standing_.empty() || !args.keep_aside_.empty();
  if (args.status_) {
    if (args.check_ || writes || !args.from_.empty() || !args.for_.empty()) {
      return usage(invocation, "--status takes no other option");
    }
    return status(invocation);
  }
  if (args.from_.empty() || args.for_.empty()) {
    return usage(invocation, "give --from, the copy, and --for, the Centurion it is to be given to");
  }
  if (!args.check_ && (args.standing_.empty() || args.keep_aside_.empty())) {
    return usage(invocation, "give --standing, the Centurion that has been using what stands, and --keep-aside, a new folder "
                             "for it; or --check");
  }
  auto const files = selected(invocation);
  if (!files) {
    return refused(invocation, files.error());
  }
  if (args.check_) {
    auto const found = copies::check(*files, args.from_, args.for_);
    return found ? report_check(invocation, *found) : refused(invocation, found.error());
  }
  auto const aside = copies::restore(*files,
                                     {.from_       = args.from_,
                                      .for_        = std::string{args.for_},
                                      .standing_   = std::string{args.standing_},
                                      .keep_aside_ = args.keep_aside_,
                                      .written_by_ = std::string{version()}},
                                     locks(args.serve_, args.work_));
  if (!aside) {
    return refused(invocation, aside.error());
  }
  return report(invocation, std::filesystem::weakly_canonical(args.from_).string(), aside->string());
}
/// @endcond

} // namespace centurion::cmd::centurion
