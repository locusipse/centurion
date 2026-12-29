/// @file
/// @brief `centurion workflow rehearse` and `centurion workflow convert`.
module;

#include <stdlib.h>
#include <unistd.h>

module centurion.cmd.centurion.application;

import std;
import centurion.daemon;
import centurion.engine.commands;
import centurion.engine.commands.handlers.shared;
import centurion.engine.extension;
import centurion.engine.runtime;
import centurion.host.rehearsal;
import centurion.host.workflow_folders;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
namespace handlers  = engine::commands::handlers;
namespace rehearsal = host::rehearsal;
namespace fs        = std::filesystem;

// A directory of the command's own, removed with it.
class scratch {
  fs::path _path;

public:
  scratch() {
    auto status = std::error_code{};
    auto name   = (fs::temp_directory_path(status) / "centurion-rehearsal-XXXXXX").string();
    if (!status && ::mkdtemp(name.data()) != nullptr) {
      _path = name;
    }
  }
  scratch(scratch const&)                    = delete;
  auto operator=(scratch const&) -> scratch& = delete;
  ~scratch() {
    if (!_path.empty()) {
      auto ignored = std::error_code{};
      fs::remove_all(_path, ignored);
    }
  }
  [[nodiscard]] auto path() const -> fs::path const& {
    return _path;
  }
};

auto text_of_file(fs::path const& file) -> std::optional<std::string> {
  auto status = std::error_code{};
  if (!fs::is_regular_file(file, status)) {
    return std::nullopt;
  }
  auto in = std::ifstream{file, std::ios::binary};
  if (!in) {
    return std::nullopt;
  }
  return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

// Rehearses over the activities this binary serves: their names are all that is taken of them, none runs.
auto walk(fs::path const& folder, std::optional<std::string> const& script, std::span<std::string_view const> with)
    -> std::expected<rehearsal::record, std::string> {
  auto const space = scratch{};
  if (space.path().empty()) {
    return std::unexpected("no temporary directory can be made");
  }
  auto composed = daemon::compose(space.path() / "surface.db");
  if (!composed) {
    return std::unexpected(composed.error());
  }
  auto const served = rehearsal::served{.activities_ = composed->extensions_->authorized_contracts(),
                                        .modules_    = composed->options_.lua_modules_};
  auto const more   = std::vector<fs::path>(with.begin(), with.end());
  return rehearsal::rehearse(folder, script, more, served, space.path());
}

} // namespace

auto workflow_rehearse(engine::commands::context& invocation, workflow_folder_arguments const& args)
    -> engine::commands::exit_code {
  auto const folder = fs::path{args.folder_};
  auto const file   = folder / "bundle.json";
  auto const text   = text_of_file(file);
  if (!text) {
    return handlers::fail(invocation, std::format("{} cannot be read", display(file.string())));
  }
  auto const manifest = engine::runtime::parse_bundle_manifest(*text, host::workflow_folders::convert_command, folder.string());
  if (!manifest && manifest.error().message().starts_with("manifest_form\n")) {
    return handlers::fail(invocation, manifest.error().message());
  }
  auto const script = text_of_file(folder / rehearsal::script_file);
  if (!script) {
    return handlers::fail(invocation,
                          std::format("{} has no {}: write its cases there", display(folder.string()), rehearsal::script_file));
  }
  auto const done = walk(folder, script, args.with_);
  if (!done) {
    return handlers::fail(invocation, display(done.error()));
  }
  auto const found = rehearsal::compare(*text, *done);
  for (auto const& each : done->cases_) {
    invocation.out_ << std::format("case {}: {}, {} steps\n", display(each.name_), each.ended_, each.steps_.size());
  }
  for (auto const& line : found.unreached_) {
    invocation.out_ << std::format("not reached: {}\n", display(line));
  }
  for (auto const& line : found.unlisted_) {
    invocation.err_ << std::format("not listed: {}\n", display(line));
  }
  for (auto const& line : found.broken_) {
    invocation.err_ << std::format("failed: {}\n", display(line));
  }
  if (!found.unlisted_.empty() || !found.broken_.empty()) {
    return handlers::fail(invocation, "the rehearsal does not agree with the manifest");
  }
  return exit_code::ok;
}

auto workflow_convert(engine::commands::context& invocation, workflow_folder_arguments const& args)
    -> engine::commands::exit_code {
  auto const folder = fs::path{args.folder_};
  auto const file   = folder / "bundle.json";
  auto const text   = text_of_file(file);
  if (!text) {
    return handlers::fail(invocation, std::format("{} cannot be read", display(file.string())));
  }
  // Refused before anything runs: only the earlier form is rewritten.
  if (auto const probe = rehearsal::convert(*text, {}); !probe) {
    return handlers::fail(invocation, display(probe.error()));
  }
  auto const script = text_of_file(folder / rehearsal::script_file);
  auto const done   = walk(folder, script, args.with_);
  if (!done) {
    return handlers::fail(invocation, display(done.error()));
  }
  auto const converted = rehearsal::convert(*text, *done);
  if (!converted) {
    return handlers::fail(invocation, display(converted.error()));
  }
  // Written beside and moved over, so a failed write leaves the old file.
  auto const written = folder / "bundle.json.new";
  auto       status  = std::error_code{};
  {
    auto out = std::ofstream{written, std::ios::binary | std::ios::trunc};
    out << converted->manifest_;
    if (!out.flush()) {
      fs::remove(written, status);
      return handlers::fail(invocation, std::format("{} cannot be written", display(written.string())));
    }
  }
  fs::rename(written, file, status);
  if (status) {
    return handlers::fail(invocation, std::format("{} cannot be replaced: {}", display(file.string()), status.message()));
  }
  auto& out = invocation.out_;
  out << std::format("converted {} to schema_version 2, version {}\n", display(file.string()), converted->version_);
  out << "fill in, where the file says TODO: purpose, requires, effects, output_contract\n";
  out << "gates[].shows is empty; say what each gate shows\n";
  out << "the version is raised: a bundle that names it in its children or its Lua needs the new one\n";
  if (done->defaults_) {
    out << std::format("there is no {}: one case with default answers ran, so the steps, gates and children of branches it "
                       "did not reach are missing\n",
                       rehearsal::script_file);
  }
  for (auto const& each : done->cases_) {
    if (each.ended_ != each.expected_) {
      invocation.err_ << std::format("warning: case {} ended {}; the lists hold what it reached: {}\n", display(each.name_),
                                     each.ended_, display(each.failure_));
    }
  }
  return exit_code::ok;
}

} // namespace centurion::cmd::centurion
