/**
 * @file
 * @brief Implements the provider activity handler: ownership, workspace, recorded launch.
 * @see centurion.provider
 */
module centurion.provider;

import centurion.activity;
import centurion.async;
import centurion.config;
import centurion.exec;
import centurion.extension;
import centurion.recorded_launch;
import centurion.store;
import std;

namespace centurion::provider {
namespace {

/// JSON string escaping for values this module writes.
auto json_quoted(std::string_view text) -> std::string {
  std::string out = "\"";
  for (const char character : text) {
    switch (character) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (static_cast<unsigned char>(character) < 0x20U) {
        out += std::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(character)));
      } else {
        out += character;
      }
    }
  }
  return out + "\"";
}

auto optional_number(const std::optional<std::uint64_t>& value) -> std::string {
  return value ? std::format("{}", *value) : std::string{"null"};
}

/// A refusal the activity runtime records as given: the class in both fields.
auto refusal(std::string_view error_class, std::string message) -> activity::execution_result {
  return activity::execution_result{
      .status_        = activity::execution_status::failed,
      .result_json_   = std::nullopt,
      .error_class_   = std::string(error_class),
      .error_message_ = std::move(message),
      .error_json_    = std::format(R"json({{"code":"{}","retryable":false}})json", error_class),
      .retry_after_   = std::nullopt,
  };
}

auto usage_json(const stream_usage& usage) -> std::string {
  return std::format(
      R"json({{"input_tokens":{},"output_tokens":{},"cache_read_tokens":{},"cache_creation_tokens":{},"cost_usd":{}}})json",
      optional_number(usage.input_tokens_), optional_number(usage.output_tokens_), optional_number(usage.cache_read_tokens_),
      optional_number(usage.cache_creation_tokens_), usage.cost_usd_ ? std::format("{}", *usage.cost_usd_) : std::string{"null"});
}

/** @brief The staged transcript's reference and fidelity, or `null` when none was staged. */
auto transcript_json(const provider_outcome& outcome) -> std::string {
  if (!outcome.process_ || !outcome.process_->transcript_) {
    return "null";
  }
  const auto& staged = *outcome.process_->transcript_;
  return std::format(R"json({{"bytes":{},"digest":"{}","encoding":"{}","object_key":{},"partial":{},"truncated":{}}})json",
                     staged.bytes_, staged.digest_, staged.encoding_ == exec::stream_encoding::utf8 ? "utf8" : "lossy_utf8",
                     json_quoted(staged.object_key_), staged.partial_ ? "true" : "false", staged.truncated_ ? "true" : "false");
}

auto terminal_class_for(provider_class which) -> store::command_terminal_class {
  switch (which) {
  case provider_class::succeeded:
    return store::command_terminal_class::completed;
  case provider_class::timeout:
    return store::command_terminal_class::timed_out;
  case provider_class::cancelled:
    return store::command_terminal_class::cancelled;
  case provider_class::spawn_failed:
    return store::command_terminal_class::spawn_failed;
  default:
    return store::command_terminal_class::failed;
  }
}

/**
 * @brief The principal that owns an activity's run: its root run's bundle admission.
 *
 * Under ADR-0068 only a bundle definition can be granted process.provider.agent,
 * so every run that reaches this handler was admitted by a principal. A run
 * with no admission has no owner, and is refused rather than served.
 */
auto owner_of(store::database& database, std::string_view run_id) -> std::expected<std::optional<std::string>, std::string> {
  store::workflow_repository workflows(database);
  auto                       run = workflows.run(run_id);
  if (!run) {
    return std::unexpected(std::string(run.error().message()));
  }
  if (!*run) {
    return std::optional<std::string>{};
  }
  store::bundle_repository bundles(database);
  auto                     admission = bundles.admission((*run)->root_run_id_);
  if (!admission) {
    return std::unexpected(std::string(admission.error().message()));
  }
  return *admission ? std::optional<std::string>{(*admission)->principal_} : std::optional<std::string>{};
}

/** @brief Whether the activity's root run froze a token ceiling (ADR-0070). */
auto root_token_ceiling(store::database& database, std::string_view run_id) -> std::expected<bool, std::string> {
  store::workflow_repository workflows(database);
  auto                       run = workflows.run(run_id);
  if (!run)
    return std::unexpected(std::string(run.error().message()));
  if (!*run)
    return false;
  store::activity_repository activities(database);
  auto                       budget = activities.resource_budget((*run)->root_run_id_);
  if (!budget)
    return std::unexpected(std::string(budget.error().message()));
  return *budget && (*budget)->token_ceiling_.has_value();
}

auto now() -> store::timestamp {
  return std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now());
}

class provider_handler final : public extension::activity_handler {
  std::shared_ptr<const host_settings> _host;

public:
  explicit provider_handler(std::shared_ptr<const host_settings> host) : _host(std::move(host)) {
  }

  auto execute(async::task_scope& /*owned_work*/, activity::activity_context context)
      -> async::task<activity::execution_result> override {
    const auto& host    = *_host;
    auto        request = parse_request(host.settings_.vendor_, context.claim_.activity_.input_json_);
    if (!request) {
      co_return refusal("provider.invalid_input", request.error());
    }
    if (!host.readiness_.available_) {
      co_return refusal(host.readiness_.version_ ? "provider.version_unsupported" : "provider.spawn_failed",
                        host.readiness_.diagnostic_);
    }

    auto database = store::database::open(host.database_);
    if (!database) {
      co_return refusal("provider.ledger_unavailable", std::string(database.error().message()));
    }
    auto owner = owner_of(*database, context.claim_.activity_.run_id_);
    if (!owner) {
      co_return refusal("provider.ledger_unavailable", owner.error());
    }
    if (!*owner) {
      co_return refusal("provider.unowned_run", "a provider activity runs only in a run a principal admitted");
    }
    // Resolved AS the owner: another principal's workspace is not found, and
    // the answer is the same as for one that does not exist.
    store::workspace_repository workspaces(*database);
    auto                        workspace = workspaces.get(**owner, request->workspace_id_);
    if (!workspace || !*workspace || (*workspace)->status_ != store::workspace_status::active) {
      co_return refusal("provider.unknown_workspace",
                        "the workspace is not registered, active, and owned by this run's principal");
    }

    // The token budget (ADR-0070), before anything can spawn. An untrusted
    // vendor's usage cannot be settled, so it is refused wherever a ceiling
    // or a limit is in play; a trusted one reserves against the ceiling.
    store::activity_repository activities(*database);
    const auto&                attempt_id = context.claim_.attempt_.id_;
    auto                       bounded    = root_token_ceiling(*database, context.claim_.activity_.run_id_);
    if (!bounded) {
      co_return refusal("provider.ledger_unavailable", bounded.error());
    }
    std::optional<std::uint64_t> held;
    if (*bounded || request->token_limit_) {
      if (!host.usage_trusted_) {
        co_return refusal("provider.usage_untrusted",
                          "this vendor's usage is not trusted, so a token ceiling or limit cannot be enforced for it");
      }
      if (*bounded) {
        auto reserved = activities.reserve_tokens(
            store::token_reservation_request{.attempt_id_ = attempt_id, .requested_ = request->token_limit_, .at_ = now()});
        if (!reserved) {
          co_return refusal("provider.ledger_unavailable", std::string(reserved.error().message()));
        }
        if (reserved->admission_ == store::token_admission::exhausted) {
          co_return refusal("provider.budget_exhausted", "the run's token ceiling has no room for this attempt");
        }
        if (reserved->admission_ == store::token_admission::reserved) {
          held = reserved->tokens_reserved_;
        }
      }
    }
    // Settles what `held` reserved, once; a failure to record it fails the
    // attempt rather than leaving the charge silently wrong.
    const auto settle = [&](std::uint64_t used, store::token_settlement_basis basis,
                            std::string evidence) -> std::optional<activity::execution_result> {
      if (!held) {
        return std::nullopt;
      }
      auto settled = activities.settle_tokens(store::token_settlement_request{.attempt_id_    = attempt_id,
                                                                              .tokens_used_   = used,
                                                                              .basis_         = basis,
                                                                              .evidence_json_ = std::move(evidence),
                                                                              .settled_at_    = now()});
      if (!settled) {
        return refusal("provider.ledger_unavailable", std::string(settled.error().message()));
      }
      return std::nullopt;
    };
    // Nothing spawned, so nothing was spent: the supervisor's own answer.
    const auto not_spawned = [&](std::string_view stage) {
      return settle(0U, store::token_settlement_basis::reported,
                    std::format(R"json({{"spawned":false,"stage":"{}"}})json", stage));
    };

    const auto      attempt_root = host.attempts_root_ / context.claim_.attempt_.id_;
    std::error_code created;
    std::filesystem::create_directories(attempt_root, created);
    if (created) {
      if (auto failed = not_spawned("attempt_directory")) {
        co_return std::move(*failed);
      }
      co_return refusal("provider.spawn_failed", "cannot create the attempt directory");
    }

    auto prepared = prepare_provider(host.settings_, *request,
                                     launch_setting{.workspace_root_    = (*workspace)->canonical_daemon_path_,
                                                    .attempt_root_      = attempt_root,
                                                    .default_deadline_  = host.default_deadline_,
                                                    .termination_grace_ = host.termination_grace_,
                                                    .output_limit_      = host.output_limit_,
                                                    .transcript_ = host.transcripts_root_.empty()
                                                                       ? std::nullopt
                                                                       : std::optional{exec::transcript_staging{
                                                                             .directory_  = host.transcripts_root_,
                                                                             .object_key_ = std::format("{}.jsonl", attempt_id)}},
                                                    .stop_       = context.cancellation_});
    if (!prepared) {
      std::error_code ignored;
      std::filesystem::remove_all(attempt_root, ignored);
      if (auto failed = not_spawned("prepare")) {
        co_return std::move(*failed);
      }
      co_return refusal(std::format("provider.{}", provider_class_name(prepared.error().class_)), prepared.error().diagnostic_);
    }
    auto& launch = **prepared;

    auto recorded = co_await recorded_launch::launch(
        recorded_launch::launch_record{.database_          = host.database_,
                                       .activity_id_       = context.claim_.activity_.id_,
                                       .attempt_id_        = context.claim_.attempt_.id_,
                                       .workspace_id_      = request->workspace_id_,
                                       .kind_              = store::command_kind::provider_agent,
                                       .policy_entry_name_ = provider_policy_entry(host.settings_.vendor_),
                                       .policy_digest_     = host.policy_digest_,
                                       .network_access_    = store::default_network_access(store::command_kind::provider_agent)},
        launch.request_, launch.observer_,
        [&launch](const exec::command_outcome& process) {
          // The class needs the parsed stream, which finish() completes;
          // classify a copy so the real finish below still owns the outcome.
          auto       copy  = process;
          const auto which = launch.finish(std::move(copy)).class_;
          // Unconfirmed is not how the child ended but whether its group is
          // gone (ADR-0072): the row keeps the real ending, and the flag
          // carries the doubt.
          if (which == provider_class::termination_unconfirmed) {
            return process.disposition_ == exec::disposition::timed_out   ? store::command_terminal_class::timed_out
                   : process.disposition_ == exec::disposition::cancelled ? store::command_terminal_class::cancelled
                                                                          : store::command_terminal_class::failed;
          }
          return terminal_class_for(which);
        },
        [&launch]() -> std::optional<std::string> {
          const auto& usage = launch.verdict().usage_;
          return usage ? std::optional{usage_json(*usage)} : std::nullopt;
        },
        host.run_);
    // An unconfirmed termination keeps the attempt's scratch for recovery,
    // which removes it after the survivor check (ADR-0072, scenario 2803).
    if (!recorded || !recorded->process_ || recorded->process_->termination_ != exec::termination_confirmation::unconfirmed) {
      std::error_code ignored;
      std::filesystem::remove_all(attempt_root, ignored);
    }

    if (!recorded) {
      co_return refusal("provider.ledger_unavailable", recorded.error());
    }
    if (recorded->workspace_busy_) {
      if (auto failed = not_spawned("workspace_busy")) {
        co_return std::move(*failed);
      }
      co_return refusal("provider.workspace_busy", "another launch holds this workspace");
    }
    auto outcome = recorded->spawn_error_ ? launch.finish(std::unexpected(*recorded->spawn_error_))
                                          : launch.finish(std::move(*recorded->process_));

    // D12: reported usage settles; no usage settles the reserved maximum once
    // the group is known gone; an unconfirmed termination stays reserved for
    // the survivor check (6589, 6940).
    if (held) {
      const auto evidence = std::format(R"json({{"class":"{}","execution_id":"{}"}})json", provider_class_name(outcome.class_),
                                        recorded->execution_id_);
      if (const auto charge = charge_for(outcome, *held)) {
        if (auto failed = !outcome.process_ ? not_spawned("spawn")
                                            : settle(charge->tokens_,
                                                     charge->reported_ ? store::token_settlement_basis::reported
                                                                       : store::token_settlement_basis::reserved_maximum,
                                                     evidence)) {
          co_return std::move(*failed);
        }
      }
    }
    if (outcome.class_ != provider_class::succeeded) {
      co_return refusal(std::format("provider.{}", provider_class_name(outcome.class_)), outcome.diagnostic_);
    }
    co_return activity::execution_result{
        .status_      = activity::execution_status::succeeded,
        .result_json_ = std::format(R"json({{"final_text":{},"session_id":{},"transcript_artifact":{},"usage":{}}})json",
                                    json_quoted(outcome.stream_.final_text_.value_or("")),
                                    outcome.stream_.session_id_ ? json_quoted(*outcome.stream_.session_id_) : std::string{"null"},
                                    transcript_json(outcome),
                                    outcome.stream_.usage_ ? usage_json(*outcome.stream_.usage_) : std::string{"null"}),
        .error_class_ = {},
        .error_message_ = {},
        .error_json_    = std::nullopt,
        .retry_after_   = std::nullopt,
    };
  }
};

} // namespace

auto provider_policy_entry(std::string_view vendor) -> std::string {
  return std::format("provider.agent.{}", vendor);
}

auto provider_policy_json(const config::provider_settings& settings) -> std::string {
  std::string credential;
  switch (settings.credential_.source_) {
  case config::credential_source::none:
    credential = R"json({"source":"none"})json";
    break;
  case config::credential_source::environment:
    credential = std::format(R"json({{"source":"env","variable":{}}})json", json_quoted(settings.credential_.variable_));
    break;
  case config::credential_source::file:
    credential = std::format(R"json({{"file":{},"source":"file"}})json", json_quoted(settings.credential_.file_.string()));
    break;
  }
  std::string path = "[";
  for (const auto& directory : settings.path_) {
    path += (path.size() > 1 ? "," : "") + json_quoted(directory.string());
  }
  path += "]";
  // Keys in lexical order, so one configuration has exactly one rendering.
  return std::format(
      R"json({{"command":{},"credential":{},"default_deadline_ms":{},"default_model":{},"path":{},"state_dir":{},"usage_trusted":{},"vendor":{},"version_range":{{"at_least":{},"below":{}}}}})json",
      json_quoted(settings.command_.string()), credential,
      settings.default_deadline_ ? std::format("{}", settings.default_deadline_->count()) : std::string{"null"},
      settings.default_model_ ? json_quoted(*settings.default_model_) : std::string{"null"}, path,
      json_quoted(settings.state_dir_.string()),
      settings.usage_trusted_ ? (*settings.usage_trusted_ ? "true" : "false") : std::string{"null"},
      json_quoted(settings.vendor_), json_quoted(settings.version_range_.at_least_), json_quoted(settings.version_range_.below_));
}

auto extension_factory(host_settings settings) -> extension::activity_factory {
  auto shared = std::make_shared<const host_settings>(std::move(settings));
  return [shared]() -> std::unique_ptr<extension::activity_handler> { return std::make_unique<provider_handler>(shared); };
}

} // namespace centurion::provider
