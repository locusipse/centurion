/// @file
/// @brief `centurion delivery start`: a bundle run with the delivery chain's budget.
///
/// The command is `run start` with one difference: the run's budget is the delivery profile, set per start. In-process the
/// profile goes in `bundle_start::budget_`; through a daemon it goes in the `budget` argument of `run.start_bundle`. No
/// runtime default changes, so every other run keeps the compiled budget.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.commands;
import centurion.engine.commands.handlers.shared;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.daemon;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
namespace handlers = engine::commands::handlers;

constexpr auto mebibyte = std::uint64_t{1} << 20U;

// The profile of one delivery run: a run that waits at gates for a day, and the attempts, bytes and
// effect log that a plan of steps with fix rounds needs. Every value is inside the engine's bounds (docs/cli.md).
constexpr auto delivery_deadline    = std::chrono::hours{24};
constexpr auto delivery_attempts    = std::uint64_t{4096};
constexpr auto delivery_bytes       = 16 * mebibyte;
constexpr auto delivery_effect_log  = 256 * mebibyte;
constexpr auto delivery_concurrency = std::uint64_t{4};

// The profile as the daemon's `budget` argument.
auto budget_json() -> std::string {
  auto const budget = delivery_budget();
  auto       out    = engine::json::writer{};
  out.begin_object();
  out.key("input_bytes").value(*budget.input_bytes_);
  out.key("result_bytes").value(*budget.result_bytes_);
  out.key("evidence_bytes").value(*budget.evidence_bytes_);
  out.key("activity_concurrency").value(*budget.activity_concurrency_);
  out.key("attempt_ceiling").value(*budget.attempt_ceiling_);
  out.key("run_deadline_ms").value(static_cast<std::uint64_t>(budget.run_deadline_->count()));
  out.key("effect_log_bytes").value(*budget.effect_log_bytes_);
  out.end_object();
  return out.finish().value_or("{}");
}

} // namespace

auto delivery_budget() -> engine::runtime::run_budget {
  return engine::runtime::run_budget{
      .input_bytes_          = delivery_bytes,
      .result_bytes_         = delivery_bytes,
      .evidence_bytes_       = delivery_bytes,
      .activity_concurrency_ = delivery_concurrency,
      .attempt_ceiling_      = delivery_attempts,
      .run_deadline_         = std::chrono::duration_cast<std::chrono::milliseconds>(delivery_deadline),
      .effect_log_bytes_     = delivery_effect_log,
  };
}

auto delivery_start(engine::commands::context& invocation, delivery_start_arguments const& args) -> engine::commands::exit_code {
  auto selector = handlers::parse_selector(args.bundle_);
  if (!selector) {
    invocation.err_ << "error: " << display(selector.error()) << '\n';
    return exit_code::usage;
  }
  auto const effects_text = args.effects_.value_or("{}");
  auto       effects      = engine::runtime::parse_effects_json(effects_text);
  if (!effects) {
    invocation.err_ << "error: --effects: " << display(effects.error().message()) << '\n';
    return exit_code::usage;
  }
  auto const input_text = args.input_;
  auto const input      = engine::json::document::parse(input_text);
  if (!input) {
    invocation.err_ << "error: --input is not JSON\n";
    return exit_code::usage;
  }
  if (auto refused = handlers::refuse_local(invocation, args.local_)) {
    return *refused;
  }
  if (handlers::through_daemon(invocation, args.local_)) {
    // Client mode: the daemon starts the run with the profile in the request, and evaluates it. A daemon that retires
    // before it answers leaves the start to go ahead in-process, as the engine's `run start` does.
    auto request = engine::json::writer{};
    request.begin_object().key("bundle").value(selector->first);
    if (selector->second) {
      request.key("version").value(*selector->second);
    }
    if (args.effects_) {
      auto const parsed = engine::json::document::parse(effects_text);
      request.key("effects").value(parsed->root());
    }
    auto const budget = engine::json::document::parse(budget_json());
    request.key("budget").value(budget->root());
    request.key("input").value(input->root());
    request.key("request_key").value(args.key_ ? std::string{*args.key_} : engine::crypto::random_hex_token());
    request.end_object();
    if (auto through = handlers::start_through_daemon(invocation, "run.start_bundle", request.finish().value_or("{}"), args.wait_,
                                                      handlers::wait_timeout(args.timeout_seconds_))) {
      return *through;
    }
  }
  // A start that waits runs the database's work in this process until its run settles, so it holds the work lock first,
  // before the run exists, and past the runtime's end, which stops what it claimed.
  auto work = std::optional<daemon::work_lock>{};
  if (args.wait_) {
    auto taken = daemon::work_lock::take(invocation.options_.database_.path_, "centurion delivery start --wait, in-process");
    if (!taken) {
      return handlers::fail(invocation, taken.error());
    }
    work.emplace(std::move(*taken));
  }
  auto host = handlers::open_runtime(invocation);
  if (!host) {
    return handlers::fail(invocation, host.error());
  }
  auto run = engine::runtime::start_bundle_run(
      *host, engine::runtime::bundle_start{.name_        = selector->first,
                                           .version_     = selector->second,
                                           .input_json_  = std::string{input_text},
                                           .principal_   = invocation.principal_,
                                           .request_key_ = args.key_ ? std::string{*args.key_} : host->new_identifier(),
                                           .budget_      = delivery_budget(),
                                           .effects_     = *effects});
  if (!run) {
    return handlers::fail(invocation, run.error());
  }
  if (args.wait_) {
    // A delivery run stops at its first gate: `--wait` returns there, and the run is continued by `serve`.
    return handlers::drive(*host, invocation, run->id_, handlers::wait_timeout(args.timeout_seconds_));
  }
  handlers::print_run(invocation, *run);
  return exit_code::ok;
}

} // namespace centurion::cmd::centurion
