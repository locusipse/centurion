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
#ifdef CENTURION_IMPULSOR_SESSION
import centurion.engine.store;
import centurion.host.colours_live;
import centurion.host.live_terminal;
#endif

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
    int descriptor_;
    ~file_guard() {
      ::close(descriptor_);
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
  host::session_run::submission candidate_;
  std::string                   worker_;
  colours::scenario             variant_;
  std::string                   reviewed_bytes_{};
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
  auto result = submitted_case{.candidate_ = {.root_name_    = std::string{field(data, "root")},
                                              .root_version_ = *version,
                                              .bundles_      = {},
                                              .spec_         = std::string{field(data, "spec")},
                                              .acceptance_   = std::string{field(data, "acceptance")}},
                               .worker_    = std::string{worker},
                               .variant_   = scenario == "ordered" ? colours::scenario::ordered : colours::scenario::parallel};
  for (auto const& entry : *bundles) {
    auto pair     = entry.get_object();
    auto manifest = field(entry, "manifest");
    auto lua      = field(entry, "lua");
    if (!pair || pair->size() != 2 || manifest.empty() || lua.empty()) {
      return std::unexpected("each bundle must provide manifest and lua text");
    }
    result.candidate_.bundles_.push_back({.manifest_ = std::string{manifest}, .entry_ = std::string{lua}});
  }
  return result;
}

auto read_approved(engine::cli::arguments const& args) -> std::expected<submitted_case, std::string> {
  auto approval = args.value("sha256");
  if (!approval || approval->size() != 64) {
    return std::unexpected("Colours requires --sha256 with the reviewed submission digest");
  }
  auto submission = read_submission(args.value("submission").value());
  if (!submission) {
    return std::unexpected(submission.error());
  }
  if (engine::crypto::sha256_hex(*submission) != *approval) {
    return std::unexpected("submission file differs from the approved SHA-256");
  }
  auto parsed = parse(*submission);
  if (parsed) {
    parsed->reviewed_bytes_ = std::move(*submission);
  }
  return parsed;
}

#ifdef CENTURION_IMPULSOR_SESSION
auto cents(engine::cli::arguments const& args, std::string_view name) -> std::optional<std::uint64_t> {
  auto input = args.value(name);
  if (!input || input->empty()) {
    return std::nullopt;
  }
  auto       amount = std::uint64_t{};
  auto const parsed = std::from_chars(input->data(), input->data() + input->size(), amount);
  if (parsed.ec != std::errc{} || parsed.ptr != input->data() + input->size()) {
    return std::nullopt;
  }
  return amount;
}
#endif

auto reviewed_profile(engine::cli::arguments const& args) -> std::optional<colours::profile> {
  auto const name = args.value("profile").value_or("codex-interactive");
  if (name == "codex-interactive") {
    return colours::profile::codex_interactive;
  }
  if (name == "codex-exec") {
    return colours::profile::codex_exec;
  }
  return std::nullopt;
}

} // namespace

/// @cond implementation
auto colours_preflight(engine::cli::arguments const& args, engine::cli::streams& io) -> int {
  auto parsed = read_approved(args);
  if (!parsed) {
    io.err_ << parsed.error() << '\n';
    return 2;
  }
  auto const profile = reviewed_profile(args);
  if (!profile) {
    io.err_ << "Choose codex-interactive or codex-exec for reviewed Colours\n";
    return 2;
  }
  auto approval = args.value("sha256").value();
  auto result   = colours::preflight(args.value("evidence").value(), std::move(parsed->candidate_), parsed->worker_,
                                     parsed->variant_, *profile);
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
                    .value(approval)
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
#ifdef CENTURION_IMPULSOR_SESSION
auto colours_run_reviewed(engine::cli::arguments const& args, engine::cli::streams& io) -> int {
  auto estimate = cents(args, "estimated-cost-cents");
  auto ceiling  = cents(args, "approved-cost-cents");
  if (!estimate || !ceiling || *estimate > *ceiling) {
    io.err_ << "Supply an approved USD-cent budget that covers the operator's estimate\n";
    return 2;
  }
  auto parsed = read_approved(args);
  if (!parsed) {
    io.err_ << parsed.error() << '\n';
    return 2;
  }
  auto const profile = reviewed_profile(args);
  if (!profile) {
    io.err_ << "Choose codex-interactive or codex-exec for reviewed Colours\n";
    return 2;
  }
  using client        = host::colours_live::client;
  auto const selected = *profile == colours::profile::codex_exec ? client::codex_exec : client::codex_interactive;
  auto const parallel = parsed->variant_ == colours::scenario::parallel;
  auto       count    = args.value("parallel-count-guest");
  auto       green    = args.value("parallel-green-guest");
  if (count.has_value() != parallel || green.has_value() != parallel) {
    io.err_ << "Parallel Colours requires both the count and green guest IDs; ordered Colours takes one guest\n";
    return 2;
  }
  auto guest_ids = std::optional<std::array<std::string, 2>>{};
  if (parallel) {
    guest_ids = std::array{std::string{*count}, std::string{*green}};
  }

  io.err_ << std::format(
                 "Colours live budget: at most {} sessions, operator estimate {} USD cents, approved ceiling {} USD cents\n",
                 parallel ? 3 : 2, *estimate, *ceiling)
          << std::flush;
  auto terminals = std::shared_ptr<host::live_terminal::registry>{};
  if (args.flag("live-terminals")) {
    terminals = std::make_shared<host::live_terminal::registry>([](std::string_view principal, std::string_view) {
      return principal == host::session_run::principal_name ? host::live_terminal::access::screen
                                                            : host::live_terminal::access::denied;
    });
  }
  auto result = host::colours_live::run_reviewed({.socket_          = args.value("socket").value(),
                                                  .guest_           = args.value("guest").value(),
                                                  .directory_       = args.value("evidence").value(),
                                                  .terminals_       = std::move(terminals),
                                                  .client_          = selected,
                                                  .parallel_guests_ = std::move(guest_ids)},
                                                 {.candidate_            = std::move(parsed->candidate_),
                                                  .worker_               = std::move(parsed->worker_),
                                                  .variant_              = parsed->variant_,
                                                  .submission_sha256_    = std::string{args.value("sha256").value()},
                                                  .submission_json_      = std::move(parsed->reviewed_bytes_),
                                                  .estimated_cost_cents_ = *estimate,
                                                  .approved_cost_cents_  = *ceiling});
  if (!result) {
    io.err_ << result.error() << '\n';
    return 1;
  }
  auto const completed = result->status_ == engine::store::run_status::completed;
  auto       report    = json::writer{}
                             .begin_object()
                             .key("mode")
                             .value("live")
                             .key("status")
                             .value(completed ? "completed" : "failed")
                             .key("run_id")
                             .value(result->id_)
                             .end_object()
                             .finish();
  if (!report) {
    io.err_ << "could not encode the live result\n";
    return 1;
  }
  io.out_ << *report << '\n';
  return completed ? 0 : 1;
}
#endif
/// @endcond

} // namespace centurion::cmd::centurion
