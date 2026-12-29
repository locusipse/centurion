/// @file
/// @brief `centurion delivery start`: a bundle run with the budget of a run that waits for a person.
///
/// The command is `run start` with one difference: the run's budget is the delivery profile, set per start. In-process the
/// profile goes in `bundle_start::budget_`; through a daemon it goes in the `budget` argument of `run.start_bundle`. No
/// runtime default changes, so every other run keeps the compiled budget.
///
/// `--model` and `--resume` are what the run's calls need to know and the run's own input does not carry. The command checks the
/// models against the bundle's grants, then writes them and the run to resume from to Centurion's store under the start's
/// principal and request key, before the run starts; the run's admission names the same key, so the host finds the row from
/// the root run alone. The key is made once, before the row, and the same one starts the run, in-process or through a daemon.
module centurion.cmd.centurion.application;

import std;
import centurion.engine.commands;
import centurion.engine.commands.handlers.shared;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.wire;
import centurion.daemon;
import centurion.host.start_choices;
import centurion.store;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
namespace handlers = engine::commands::handlers;

constexpr auto mebibyte = std::uint64_t{1} << 20U;

// The profile: a run that waits at gates for a day, and the attempts, bytes and
// effect log that many steps with fix rounds need. Every value is inside the engine's bounds (docs/cli.md).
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

// The bundle's grants, read from the database without opening a runtime: those of the named version, else of the published one.
// Empty when the database or the bundle cannot be read; a start that asks for models then fails.
auto grants_of(std::filesystem::path const& database, std::string const& name, std::optional<std::uint64_t> version)
    -> std::optional<std::vector<engine::store::capability_grant>> {
  auto opened = engine::store::database::open(engine::store::options{.path_ = database, .create_ = false});
  if (!opened) {
    return std::nullopt;
  }
  auto const bundles = engine::store::bundle_repository{*opened};
  auto       found   = version ? bundles.find(name, *version) : bundles.published(name);
  if (!found || !*found) {
    return std::nullopt;
  }
  return (*found)->identity_.grants_;
}

// Whether the engine already holds a request under this principal and key: a start with that key returns its run and starts
// nothing, so choices written for it would only change what an existing run is read to have chosen. The database is asked with
// a digest no request has, which answers a conflict for a key that is in use. A database that cannot be read counts as in use.
auto key_in_use(std::filesystem::path const& database, std::string_view principal, std::string_view key) -> bool {
  auto opened = engine::store::database::open(engine::store::options{.path_ = database, .create_ = false});
  if (!opened) {
    return true;
  }
  auto const identity = engine::store::request_identity{
      .scope_ = std::string{principal}, .key_ = std::string{key}, .operation_digest_ = std::string(64, '0')};
  auto const replayed = engine::store::bundle_repository{*opened}.replay_start(identity);
  return !replayed || replayed->has_value();
}

// What the start asks for beyond its bundle: parsed, checked against the grants, and written to the store under the start's
// principal and key. An exit code when it cannot be done, none when there is nothing to record or it is recorded.
auto record_choices(engine::commands::context& invocation, delivery_start_arguments const& args,
                    std::pair<std::string, std::optional<std::uint64_t>> const& selector, std::string_view principal,
                    std::string_view key) -> std::optional<exit_code> {
  auto choices = store::start_choices_row{.principal_ = std::string{principal}, .request_key_ = std::string{key}};
  for (auto const models : args.models_) {
    if (auto added = host::start_choices::add_model_choice(choices.models_, models); !added) {
      invocation.err_ << "error: " << added.error() << '\n';
      return exit_code::usage;
    }
  }
  if (args.resume_) {
    choices.resume_run_id_ = std::string{*args.resume_};
  }
  if (choices.models_.empty() && !choices.resume_run_id_) {
    return std::nullopt;
  }
  if (!choices.models_.empty()) {
    // The grants decide whether a model may be asked for: a bundle whose grants cannot be read fails the start, never passes it.
    auto const grants = grants_of(invocation.options_.database_.path_, selector.first, selector.second);
    if (!grants) {
      invocation.err_ << "error: the grants of bundle " << selector.first << " cannot be read, so --model cannot be checked\n";
      return exit_code::failure;
    }
    if (auto granted = host::start_choices::check_models_granted(choices.models_, *grants); !granted) {
      invocation.err_ << "error: " << granted.error() << '\n';
      return exit_code::usage;
    }
  }
  auto writer = open_store_writer(invocation.options_.database_.path_);
  if (!writer) {
    invocation.err_ << "error: " << display(writer.error().message()) << '\n';
    return store_exit_code(writer.error());
  }
  if (key_in_use(invocation.options_.database_.path_, principal, key)) {
    // A start that recorded no choices and exists: choices added to it would change what a later resume from it reads its calls
    // to have used. A start that recorded choices keeps them: the same ones again are a retry, others a conflict below.
    auto const present = store::find_start_choices(*writer, principal, key);
    if (!present || !*present) {
      invocation.err_ << "error: --key " << key
                      << " already names a start without them, so --model and --resume cannot be added\n";
      return exit_code::usage;
    }
  }
  if (auto put = store::put_start_choices(*writer, choices); !put) {
    invocation.err_ << "error: " << display(put.error().message()) << '\n';
    return put.error().code() == store::error_code::invalid_input ? exit_code::usage : exit_code::failure;
  }
  return std::nullopt;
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

namespace {

auto start_delivery(engine::commands::context& invocation, delivery_start_arguments const& args) -> engine::commands::exit_code {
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
  if (args.wait_) {
    warn_waiting_in_holder(invocation);
  }
  // Before the choices are checked, which reads the installed bundle's grants.
  if (auto refused = load_named_workflow(invocation, args.bundle_)) {
    return *refused;
  }
  // The request key is made once, here, so the row of the start's choices and the run it starts name the same one.
  auto const by_daemon = handlers::through_daemon(invocation, args.local_);
  auto const key       = args.key_ ? std::string{*args.key_} : engine::crypto::random_hex_token();
  // Through a daemon the run's principal is the scope the connection names, which is `default` for a principal that is not one.
  auto const principal =
      by_daemon && !engine::wire::valid_scope(invocation.principal_) ? std::string{"default"} : invocation.principal_;
  if (auto failed = record_choices(invocation, args, *selector, principal, key)) {
    return *failed;
  }
  if (by_daemon) {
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
    request.key("request_key").value(std::string_view{key});
    request.end_object();
    if (auto through = handlers::start_through_daemon(invocation, "run.start_bundle", request.finish().value_or("{}"), args.wait_,
                                                      handlers::wait_timeout(args.timeout_seconds_))) {
      return *through;
    }
  }
  invocation.options_.pools_ = daemon::configured_pools();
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
  auto run = engine::runtime::start_bundle_run(*host, engine::runtime::bundle_start{.name_        = selector->first,
                                                                                    .version_     = selector->second,
                                                                                    .input_json_  = std::string{input_text},
                                                                                    .principal_   = invocation.principal_,
                                                                                    .request_key_ = key,
                                                                                    .budget_      = delivery_budget(),
                                                                                    .effects_     = *effects});
  if (!run) {
    return handlers::fail(invocation, run.error());
  }
  if (args.wait_) {
    // Such a run stops at its first gate: `--wait` returns there, and the run is continued by `serve`.
    return handlers::drive(*host, invocation, run->id_, handlers::wait_timeout(args.timeout_seconds_));
  }
  handlers::print_run(invocation, *run);
  return exit_code::ok;
}

} // namespace

auto delivery_start(engine::commands::context& invocation, delivery_start_arguments const& args) -> engine::commands::exit_code {
  auto const code = start_delivery(invocation, args);
  // After the start's runtime is gone: a run that waits for an approval says what to type.
  if (code != engine::commands::exit_code::failure && code != engine::commands::exit_code::usage) {
    say_held_starts(invocation);
  }
  return code;
}

} // namespace centurion::cmd::centurion
