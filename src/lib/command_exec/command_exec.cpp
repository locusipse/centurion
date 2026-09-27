/**
 * @file
 * @brief Implementation of the stock `command.exec` activity.
 */
module centurion.command_exec;

import centurion.crypto;
import centurion.recorded_launch;
import etc.json;
import std;

namespace centurion::command_exec {

namespace {

constexpr std::array<std::string_view, 3> invocation_keys{"entry", "arguments", "workspace_root"};
constexpr std::array<std::string_view, 3> invocation_keys_v2{"entry", "arguments", "workspace"};

/** @brief How dangerous repetition is, ascending. Used only to compare strictness. */
auto strictness(exec::policy_effect effect) noexcept -> int {
  switch (effect) {
  case exec::policy_effect::pure:
    return 0;
  case exec::policy_effect::idempotent:
    return 1;
  case exec::policy_effect::reconcilable:
    return 2;
  case exec::policy_effect::at_most_once:
    return 3;
  case exec::policy_effect::unsafe:
    return 4;
  }
  return 4;
}

/** @brief The declaration a descriptor's own contract corresponds to. */
auto contract_effect(descriptor_kind kind) noexcept -> exec::policy_effect {
  return kind == descriptor_kind::read ? exec::policy_effect::idempotent : exec::policy_effect::reconcilable;
}

/** @brief The stored spelling of a stream's encoding fidelity. */
auto encoding_name(exec::stream_encoding encoding) noexcept -> std::string_view {
  return encoding == exec::stream_encoding::utf8 ? "utf8" : "lossy_utf8";
}

/** @brief The stored spelling of a disposition. */
auto disposition_name(exec::disposition how) noexcept -> std::string_view {
  switch (how) {
  case exec::disposition::exited:
    return "exited";
  case exec::disposition::signalled:
    return "signalled";
  case exec::disposition::timed_out:
    return "timed_out";
  case exec::disposition::cancelled:
    return "cancelled";
  }
  return "exited";
}

/**
 * @brief A failed result the activity runtime will record as given.
 * @param error_class Stable `command_exec.*` classification.
 * @param message Redacted diagnostic.
 * @return A terminal, non-retryable failure.
 *
 * The runtime rewrites a failed result without `error_json` into an
 * `internal` failure, so the class must be carried in BOTH fields or every
 * refusal reads as a Centurion bug. None is retried: each names a fixed
 * mistake — bad input, a disallowed entry, an unrunnable binary — that will
 * not correct itself, and retrying would only burn attempts.
 */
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

} // namespace

auto descriptor_type(descriptor_kind kind) noexcept -> std::string_view {
  return kind == descriptor_kind::read ? "command.exec.read" : "command.exec.write";
}

auto descriptor_effect(descriptor_kind kind) noexcept -> store::activity_effect {
  return kind == descriptor_kind::read ? store::activity_effect::idempotent : store::activity_effect::reconcilable;
}

auto admits(descriptor_kind descriptor, exec::policy_effect entry) noexcept -> bool {
  // The contract must be at least as strict as the declaration. The reverse
  // direction only gives up automatic retries, which costs throughput rather
  // than correctness.
  //
  // This one comparison also excludes `at_most_once` and `unsafe` from BOTH
  // descriptors, because neither is as strict as either contract — `write` is
  // `reconcilable`, which is the strictest thing the stock activity promises.
  // That is the intended outcome and not a coincidence to rely on quietly:
  // admitting either would promise a recovery contract this activity does not
  // implement. An explicit guard for them was removed as dead logic once this
  // comparison was shown to refuse them on its own.
  return strictness(entry) <= strictness(contract_effect(descriptor));
}

auto parse_invocation(std::string_view input_json, std::uint32_t version) -> std::expected<invocation, std::string> {
  auto parsed = etc::json::document::parse(input_json);
  if (!parsed) {
    return std::unexpected(std::string{"command.exec input is not valid JSON"});
  }
  auto object = parsed->root().get_object();
  if (!object) {
    return std::unexpected(std::string{"command.exec input must be a JSON object"});
  }

  // Closed, for the same reason the policy is: a misspelled `arguments` would
  // otherwise run the command with none, silently.
  const auto& keys = version >= 2 ? invocation_keys_v2 : invocation_keys;
  for (const auto& member : *object) {
    if (std::ranges::find(keys, member.key_) == keys.end()) {
      return std::unexpected(std::format("unknown key '{}' in command.exec@{} input", member.key_, version));
    }
  }
  const auto member_of = [&](std::string_view key) -> std::optional<etc::json::value> {
    for (const auto& member : *object) {
      if (member.key_ == key) {
        return member.value_;
      }
    }
    return std::nullopt;
  };

  invocation request;
  const auto entry = member_of("entry");
  if (!entry) {
    return std::unexpected(std::string{"command.exec input requires 'entry'"});
  }
  auto entry_name = entry->get<std::string>();
  if (!entry_name.has_value() || entry_name->empty()) {
    return std::unexpected(std::string{"command.exec 'entry' must be a non-empty string"});
  }
  request.entry_name_ = std::move(*entry_name);

  if (const auto arguments = member_of("arguments")) {
    auto array = arguments->get_array();
    if (!array) {
      return std::unexpected(std::string{"command.exec 'arguments' must be an array"});
    }
    for (auto token : *array) {
      auto text = token.get<std::string>();
      if (!text.has_value()) {
        return std::unexpected(std::string{"every command.exec argument must be a string"});
      }
      request.arguments_.push_back(std::move(*text));
    }
  }

  if (const auto root = member_of("workspace_root")) {
    auto text = root->get<std::string>();
    if (!text.has_value() || text->empty()) {
      return std::unexpected(std::string{"command.exec 'workspace_root' must be a non-empty string"});
    }
    request.workspace_root_ = std::filesystem::path(*text);
  }
  if (const auto workspace = member_of("workspace")) {
    auto text = workspace->get<std::string>();
    if (!text.has_value() || text->empty()) {
      return std::unexpected(std::string{"command.exec 'workspace' must be a registered workspace id"});
    }
    request.workspace_id_ = std::move(*text);
  }

  return request;
}

auto build_request(descriptor_kind descriptor, const handler_settings& settings, const invocation& request)
    -> std::expected<exec::command_request, std::string> {
  const auto* entry = exec::find_entry(settings.policy_, request.entry_name_);
  if (entry == nullptr) {
    // Named, because a policy author reading this needs to know WHICH entry is
    // missing. The name is the consumer's own, not a host path or a secret.
    return std::unexpected(std::format("command policy grants no entry '{}'", request.entry_name_));
  }
  if (!admits(descriptor, entry->effect_)) {
    return std::unexpected(std::format("entry '{}' declares effect '{}', which {} does not contract for", entry->name_,
                                       exec::policy_effect_name(entry->effect_), descriptor_type(descriptor)));
  }

  auto binary = exec::resolve_binary(*entry, settings.daemon_directory_);
  if (!binary) {
    return std::unexpected(binary.error().message_);
  }

  // The entry's verb path FIRST, then the caller's arguments. A caller appends
  // and can never replace, so an entry for `task show` cannot become
  // `task delete`.
  std::vector<std::string> argv = entry->verb_;
  argv.insert(argv.end(), request.arguments_.begin(), request.arguments_.end());

  std::filesystem::path working_directory;
  if (entry->workspace_cwd_) {
    if (!request.workspace_root_) {
      return std::unexpected(
          std::format("entry '{}' runs in the workspace root, which this invocation did not name", entry->name_));
    }
    working_directory = *request.workspace_root_;
  } else {
    // A command that does not want the workspace still needs somewhere to
    // start, and the daemon's own directory is a stable, existing choice that
    // discloses nothing the entry did not already name.
    working_directory = settings.daemon_directory_;
  }

  return exec::command_request{
      .executable_        = *binary,
      .arguments_         = std::move(argv),
      .working_directory_ = std::move(working_directory),
      .environment_       = {},
      .deadline_          = settings.deadline_,
      .termination_grace_ = std::chrono::seconds{5},
      .output_limit_      = settings.output_limit_,
      .limits_            = exec::default_limits(exec::workload_kind::command),
      .transcript_        = std::nullopt,
      .scratch_           = std::nullopt,
  };
}

auto result_json(const exec::command_outcome& outcome) -> std::string {
  // Encoded rather than copied: the result must satisfy `result_json`'s
  // json_valid CHECK however the command behaved, and the markers tell a
  // reader whether each stream is faithful or repaired.
  const auto out = exec::encode_stream(outcome.standard_output_, outcome.output_truncated_);
  const auto err = exec::encode_stream(outcome.standard_error_, outcome.error_truncated_);

  etc::json::writer writer;
  writer.begin_object();
  // Fixed key order, so two runs of the same command produce comparable bytes.
  writer.key("disposition").value(disposition_name(outcome.disposition_));
  writer.key("duration_ms").value(static_cast<std::int64_t>(outcome.duration_.count()));
  writer.key("exit_status").value(static_cast<std::int64_t>(outcome.exit_status_));
  writer.key("standard_error").value(err.text_);
  writer.key("standard_error_encoding").value(encoding_name(err.encoding_));
  writer.key("standard_error_truncated").value(outcome.error_truncated_);
  writer.key("standard_output").value(out.text_);
  writer.key("standard_output_encoding").value(encoding_name(out.encoding_));
  writer.key("standard_output_truncated").value(outcome.output_truncated_);
  writer.key("termination_signal").value(static_cast<std::int64_t>(outcome.termination_signal_));
  writer.end_object();

  auto rendered = writer.finish();
  if (!rendered) {
    // Reachable only if the key/value calls above are unbalanced, which is a
    // programming error. Still valid JSON that says so: an empty string would
    // fail the column's CHECK and lose the outcome entirely.
    return R"({"command_exec_error":"could not render the command result"})";
  }
  return *rendered;
}

namespace {

/** @brief The input schema one invocation is validated against, as frozen text. */
constexpr std::string_view input_schema = R"json({"entry":"string","arguments":["string"],"workspace_root":"string?"})json";

/** @brief Version 2's input schema: a registered workspace id instead of a path. */
constexpr std::string_view input_schema_v2 = R"json({"entry":"string","arguments":["string"],"workspace":"string?"})json";

/** @brief The result schema this activity produces, as frozen text. */
constexpr std::string_view result_schema =
    R"json({"disposition":"string","duration_ms":"integer","exit_status":"integer","standard_error":"string",)json"
    R"json("standard_error_encoding":"string","standard_error_truncated":"boolean","standard_output":"string",)json"
    R"json("standard_output_encoding":"string","standard_output_truncated":"boolean","termination_signal":"integer"})json";

/** @brief Adapts the shared implementation to the extension registry's handler interface. */
class stock_handler final : public extension::activity_handler {
  descriptor_kind                   _kind;
  std::shared_ptr<handler_settings> _settings;
  std::uint32_t                     _version;

public:
  stock_handler(descriptor_kind kind, std::shared_ptr<handler_settings> settings, std::uint32_t version)
      : _kind(kind), _settings(std::move(settings)), _version(version) {
  }

  auto execute(async::task_scope& /*owned_work*/, activity::activity_context context)
      -> async::task<activity::execution_result> override {
    // Delegates to the same registration the activity registry uses, so the
    // two paths cannot diverge: there is one implementation and this is an
    // adapter to a second interface, not a second implementation.
    auto shared = _settings;
    co_return co_await registration(_kind, *shared, _version).handler_(std::move(context));
  }
};

} // namespace

auto descriptor(descriptor_kind kind, std::uint32_t version) -> extension::activity_descriptor {
  return extension::activity_descriptor{
      .namespace_            = "command",
      .name_                 = kind == descriptor_kind::read ? "exec.read" : "exec.write",
      .contract_version_     = version,
      .input_schema_digest_  = crypto::sha256_hex(version >= 2 ? input_schema_v2 : input_schema),
      .result_schema_digest_ = crypto::sha256_hex(result_schema),
      .result_nullable_      = false,
      .effect_               = descriptor_effect(kind),
      // No capability is required: the ALLOWLIST is the grant. A capability
      // here would be a second, parallel authorization that could disagree
      // with the policy about what a consumer may run.
      .required_capabilities_ = {},
      // The per-workspace lease already serialises commands that share a
      // workspace (ADR-0059), so this ceiling bounds host-wide concurrency
      // rather than standing in for that exclusion.
      .max_concurrent_attempts_ = 4,
  };
}

auto extension_factory(descriptor_kind kind, handler_settings settings, std::uint32_t version) -> extension::activity_factory {
  auto shared = std::make_shared<handler_settings>(std::move(settings));
  return [kind, shared, version]() -> std::unique_ptr<extension::activity_handler> {
    return std::make_unique<stock_handler>(kind, shared, version);
  };
}

auto registration(descriptor_kind kind, handler_settings settings, std::uint32_t version) -> activity::activity_registration {
  auto shared = std::make_shared<handler_settings>(std::move(settings));
  return activity::activity_registration{
      .activity_type_ = std::string(descriptor_type(kind)),
      .effect_        = descriptor_effect(kind),
      .handler_       = [kind, shared, version](activity::activity_context context) -> async::task<activity::execution_result> {
        auto request = parse_invocation(context.claim_.activity_.input_json_, version);
        if (!request) {
          co_return refusal("command_exec.invalid_input", request.error());
        }

        // v2 names a registered workspace: resolved as the run's owner, it
        // supplies the cwd and is leased for the launch (decision 1155).
        std::optional<std::string> leased_workspace;
        if (request->workspace_id_) {
          if (!shared->ledger_) {
            co_return refusal("command_exec.ledger_unavailable", "a named workspace needs the execution ledger to lease it");
          }
          auto database = store::database::open(*shared->ledger_);
          if (!database) {
            co_return refusal("command_exec.ledger_unavailable", std::string(database.error().message()));
          }
          auto workspace =
              recorded_launch::resolve_owned_workspace(*database, context.claim_.activity_.run_id_, *request->workspace_id_);
          if (!workspace) {
            co_return refusal(workspace.error().refusal_ == recorded_launch::workspace_refusal::unowned_run
                                  ? "command_exec.unowned_run"
                              : workspace.error().refusal_ == recorded_launch::workspace_refusal::unknown_workspace
                                  ? "command_exec.unknown_workspace"
                                  : "command_exec.ledger_unavailable",
                              workspace.error().message_);
          }
          request->workspace_root_ = workspace->canonical_daemon_path_;
          leased_workspace         = *request->workspace_id_;
        }

        auto built = build_request(kind, *shared, *request);
        if (!built) {
          co_return refusal("command_exec.not_permitted", built.error());
        }

        // The activity's cancellation reaches the child: a cancelled run ends
        // the command's group rather than waiting out its deadline.
        exec::launch_observer observer;
        observer.stop = context.cancellation_;

        std::expected<exec::command_outcome, exec::error> outcome = std::unexpected(exec::error{});
        if (shared->ledger_) {
          // Recorded: the ledger row exists before the child does, and the
          // outcome is written on every terminal path (ADR-0059).
          auto recorded = co_await recorded_launch::launch(
              recorded_launch::launch_record{.database_          = *shared->ledger_,
                                             .activity_id_       = context.claim_.activity_.id_,
                                             .attempt_id_        = context.claim_.attempt_.id_,
                                             .workspace_id_      = leased_workspace,
                                             .kind_              = store::command_kind::command,
                                             .policy_entry_name_ = "command.exec",
                                             .policy_digest_     = shared->policy_digest_,
                                             .network_access_    = store::default_network_access(store::command_kind::command)},
              *built, observer, [](const exec::command_outcome& ran) {
                if (ran.disposition_ == exec::disposition::timed_out) {
                  return store::command_terminal_class::timed_out;
                }
                if (ran.disposition_ == exec::disposition::cancelled) {
                  return store::command_terminal_class::cancelled;
                }
                return ran.disposition_ == exec::disposition::exited && ran.exit_status_ == 0
                           ? store::command_terminal_class::completed
                           : store::command_terminal_class::failed;
              });
          if (!recorded) {
            co_return refusal("command_exec.ledger_unavailable", recorded.error());
          }
          if (recorded->workspace_busy_) {
            // Refused without queueing (tech spec D13): nothing ran.
            co_return refusal("command_exec.workspace_busy", "another launch holds this workspace");
          }
          if (recorded->spawn_error_) {
            outcome = std::unexpected(*recorded->spawn_error_);
          } else {
            outcome = std::move(*recorded->process_);
          }
        } else {
          // Off the executor's thread: the runtime's thread_executor has one
          // thread shared with workflow evaluation and every other activity,
          // and a command may run for its whole deadline.
          outcome = co_await async::offload([&built, &observer] { return exec::run(*built, observer); });
        }
        if (!outcome) {
          // The command could not be RUN, which is not the same as the command
          // failing — ADR-0058 keeps those apart, and so does this: the
          // diagnostic is redacted because it names the executable by path.
          co_return refusal("command_exec.spawn_failed", exec::redacted_message(outcome.error()));
        }

        // A command that ran and failed is a RESULT. The exit status is in the
        // result JSON, and the activity succeeded in doing what it was asked:
        // running the command and reporting what happened.
        co_return activity::execution_result{
            .status_        = activity::execution_status::succeeded,
            .result_json_   = result_json(*outcome),
            .error_class_   = {},
            .error_message_ = {},
            .error_json_    = std::nullopt,
            .retry_after_   = std::nullopt,
        };
      },
      .contract_ = std::nullopt,
  };
}

} // namespace centurion::command_exec
