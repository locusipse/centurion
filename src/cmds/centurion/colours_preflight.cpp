/// @file
/// @brief Read a reviewed Colours submission and grade two replay runs.
module;

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

module centurion.cmd.centurion.application;

import std;
import centurion.engine.cli;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.host.colours_session;
import centurion.host.session_run;

namespace centurion::cmd::centurion {
namespace {

namespace json    = engine::json;
namespace colours = host::colours_session;

auto read_submission(std::filesystem::path const& path) -> std::expected<std::string, std::string> {
  constexpr auto max_bytes = 12U * 1024U * 1024U;
  auto const     fd = path.native().contains('\0') ? -1 : ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) {
    return std::unexpected("could not open the submission file");
  }
  struct file_guard {
    int descriptor;
    ~file_guard() {
      ::close(descriptor);
    }
  };
  auto const  release = file_guard{fd};
  struct stat status{};
  if (::fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size <= 0 ||
      static_cast<std::uintmax_t>(status.st_size) > max_bytes) {
    return std::unexpected("submission must be a bounded regular JSON file");
  }
  auto buffer = std::array<char, 8192>{};
  auto source = std::string{};
  for (;;) {
    auto const count = ::read(fd, buffer.data(), buffer.size());
    if (count == 0) {
      return source;
    }
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count < 0 || source.size() + static_cast<std::size_t>(count) > max_bytes) {
      return std::unexpected("could not read the bounded submission file");
    }
    source.append(buffer.data(), static_cast<std::size_t>(count));
  }
}

auto field(json::value object, std::string_view key) -> std::string_view {
  return object.at_key(key).and_then([](json::value member) { return member.get<std::string_view>(); }).value_or("");
}

struct submitted_case {
  host::session_run::submission candidate;
  std::string                   worker;
  colours::scenario             variant;
};

auto parse(std::string_view source) -> std::expected<submitted_case, std::string> {
  auto parsed = json::document::parse(source);
  if (!parsed) {
    return std::unexpected("invalid submission JSON");
  }
  auto data     = parsed->root();
  auto object   = data.get_object();
  auto version  = data.at_key("root_version").and_then([](json::value member) { return member.get<std::uint64_t>(); });
  auto bundles  = data.at_key("bundles").and_then([](json::value member) { return member.get_array(); });
  auto scenario = field(data, "scenario");
  auto worker   = field(data, "worker");
  if (!object || object->size() != 7 || !version || !bundles || bundles->size() == 0 || bundles->size() > 16 ||
      (scenario != "ordered" && scenario != "parallel") || worker.empty()) {
    return std::unexpected("expected a Colours scenario, root, worker, bundles, spec and acceptance");
  }
  auto result = submitted_case{.candidate = {.root_name_    = std::string{field(data, "root")},
                                             .root_version_ = *version,
                                             .bundles_      = {},
                                             .spec_         = std::string{field(data, "spec")},
                                             .acceptance_   = std::string{field(data, "acceptance")}},
                               .worker    = std::string{worker},
                               .variant   = scenario == "ordered" ? colours::scenario::ordered : colours::scenario::parallel};
  for (auto const& entry : *bundles) {
    auto pair     = entry.get_object();
    auto manifest = field(entry, "manifest");
    auto lua      = field(entry, "lua");
    if (!pair || pair->size() != 2 || manifest.empty() || lua.empty()) {
      return std::unexpected("each bundle must provide manifest and lua text");
    }
    result.candidate.bundles_.push_back({.manifest_ = std::string{manifest}, .entry_ = std::string{lua}});
  }
  return result;
}

} // namespace

/// @cond implementation
auto colours_preflight(engine::cli::arguments const& args, engine::cli::streams& io) -> int {
  auto approval = args.value("sha256");
  if (!approval || approval->size() != 64) {
    io.err_ << "Colours preflight requires --sha256 with the reviewed submission digest\n";
    return 2;
  }
  auto submission = read_submission(args.value("submission").value());
  if (!submission) {
    io.err_ << submission.error() << '\n';
    return 2;
  }
  if (engine::crypto::sha256_hex(*submission) != *approval) {
    io.err_ << "submission file differs from the approved SHA-256\n";
    return 2;
  }
  auto parsed = parse(*submission);
  if (!parsed) {
    io.err_ << parsed.error() << '\n';
    return 2;
  }
  auto result = colours::preflight(args.value("evidence").value(), std::move(parsed->candidate), parsed->worker, parsed->variant);
  if (!result) {
    io.err_ << result.error() << '\n';
    return 1;
  }
  auto report = json::writer{}
                    .begin_object()
                    .key("mode")
                    .value("replay")
                    .key("status")
                    .value("passed")
                    .key("submission_sha256")
                    .value(*approval)
                    .key("candidate_sha256")
                    .value(result->candidate_sha256_)
                    .key("positive_run_id")
                    .value(result->positive_run_id_)
                    .key("negative_run_id")
                    .value(result->negative_run_id_)
                    .end_object()
                    .finish();
  if (!report) {
    io.err_ << "could not encode the preflight report\n";
    return 1;
  }
  io.out_ << *report << '\n';
  return 0;
}
/// @endcond

} // namespace centurion::cmd::centurion
