/**
 * @file
 * @brief Implements one provider attempt: credential, launch, stream, classification.
 * @see centurion.provider
 */
module centurion.provider;

import centurion.config;
import centurion.exec;
import std;

namespace centurion::provider {
namespace {

/// Splits the supervisor's chunks into whole lines for the parser. A vendor
/// line can straddle two reads, and parsing half of one would misread it.
class line_feed {
  stream_parser& _parser;
  std::string    _pending;

public:
  explicit line_feed(stream_parser& parser) : _parser(parser) {
  }

  auto feed(std::string_view chunk) -> void {
    _pending.append(chunk);
    std::size_t start = 0;
    for (auto end = _pending.find('\n', start); end != std::string::npos; end = _pending.find('\n', start)) {
      if (end > start) {
        _parser.consume(std::string_view(_pending).substr(start, end - start));
      }
      start = end + 1;
    }
    _pending.erase(0, start);
  }

  /// A final line without a newline is still a line once the stream ends.
  auto finish() -> void {
    if (!_pending.empty()) {
      _parser.consume(_pending);
      _pending.clear();
    }
  }
};

auto parser_for(std::string_view vendor) -> std::unique_ptr<stream_parser> {
  return vendor == "codex" ? codex_parser() : claude_parser();
}

auto argv_for(const config::provider_settings& settings, const request& request) -> std::vector<std::string> {
  const auto model = request.model_ ? request.model_ : settings.default_model_;
  // The fixture speaks either shape; given Claude's argv it infers Claude's.
  return settings.vendor_ == "codex" ? codex_argv(request, model) : claude_argv(request, model);
}

auto classify(const stream_verdict& stream, const exec::command_outcome& process) -> provider_class {
  if (stream.blocked_) {
    return provider_class::blocked;
  }
  if (process.termination_ == exec::termination_confirmation::unconfirmed) {
    return provider_class::termination_unconfirmed;
  }
  if (stream.terminal_) {
    return stream.terminal_error_ ? provider_class::vendor_error : provider_class::succeeded;
  }
  // No provable terminal object: a ceiling that cut the transcript is the
  // reason, ahead of however the process then ended.
  if (process.output_truncated_) {
    return provider_class::output_limit;
  }
  if (process.disposition_ == exec::disposition::timed_out) {
    return provider_class::timeout;
  }
  if (process.disposition_ == exec::disposition::cancelled) {
    return provider_class::cancelled;
  }
  return provider_class::unproven;
}

auto diagnostic_for(provider_class which, const stream_verdict& stream, const exec::command_outcome& process) -> std::string {
  switch (which) {
  case provider_class::succeeded:
    return {};
  case provider_class::blocked:
    return std::format("vendor refused: {}{}", stream.blocked_ == blocked_reason::rate_limit ? "rate limit" : "authentication",
                       stream.error_status_ ? std::format(" (HTTP {})", *stream.error_status_) : std::string{});
  case provider_class::vendor_error:
    return "vendor reported an error that is not a refusal";
  case provider_class::output_limit:
    return "transcript ceiling reached before a terminal object";
  case provider_class::timeout:
    return "deadline passed before a terminal object";
  case provider_class::termination_unconfirmed:
    return "force termination could not be confirmed; the survivor check decides";
  case provider_class::cancelled:
    return "stopped before a terminal object";
  case provider_class::unproven:
  case provider_class::spawn_failed:
    break;
  }
  return process.disposition_ == exec::disposition::signalled
             ? std::format("ended by signal {} without a terminal object", process.termination_signal_)
             : std::format("exited with status {} without a terminal object", process.exit_status_);
}

} // namespace

auto provider_class_name(provider_class which) noexcept -> std::string_view {
  switch (which) {
  case provider_class::succeeded:
    return "succeeded";
  case provider_class::blocked:
    return "blocked";
  case provider_class::unproven:
    return "unproven";
  case provider_class::vendor_error:
    return "vendor_error";
  case provider_class::timeout:
    return "timeout";
  case provider_class::output_limit:
    return "output_limit";
  case provider_class::termination_unconfirmed:
    return "termination_unconfirmed";
  case provider_class::spawn_failed:
    return "spawn_failed";
  case provider_class::cancelled:
    return "cancelled";
  }
  return "unproven";
}

struct prepared_launch::state {
  std::string                    vendor_;
  std::unique_ptr<stream_parser> parser_;
  line_feed                      feed_;
  std::optional<secret>          credential_;
  std::optional<output_redactor> redactor_; /**< Scrubs stdout as it streams, before retention or staging. */

  state(std::string vendor, std::unique_ptr<stream_parser> parser, std::optional<secret> credential)
      : vendor_(std::move(vendor)), parser_(std::move(parser)), feed_(*parser_), credential_(std::move(credential)) {
    if (credential_) {
      redactor_.emplace(*credential_);
    }
  }

  /** @brief Scrub the credential from everything the vendor said. */
  auto scrub(provider_outcome& outcome) const -> void {
    if (!credential_) {
      return;
    }
    const auto clean          = [this](std::string& text) { text = redact(text, *credential_); };
    const auto clean_optional = [&clean](std::optional<std::string>& text) {
      if (text) {
        clean(*text);
      }
    };
    clean_optional(outcome.stream_.final_text_);
    clean_optional(outcome.stream_.session_id_);
    clean(outcome.diagnostic_);
    if (outcome.process_) {
      clean(outcome.process_->standard_output_);
      clean(outcome.process_->standard_error_);
    }
  }
};

prepared_launch::prepared_launch(std::string vendor, std::unique_ptr<stream_parser> parser, std::optional<secret> credential)
    : _state(std::make_unique<state>(std::move(vendor), std::move(parser), std::move(credential))) {
  // Decision 1152: stdout is scrubbed before the supervisor keeps or stages
  // it, so a transcript never holds the credential a vendor echoed.
  if (_state->redactor_) {
    observer_.redact_output = [owned = _state.get()](std::string_view chunk, bool final) {
      return owned->redactor_->feed(chunk, final);
    };
  }
}

prepared_launch::~prepared_launch() = default;

auto prepared_launch::verdict() const -> const stream_verdict& {
  return _state->parser_->verdict();
}

auto prepared_launch::offer(std::string_view chunk) -> bool {
  _state->feed_.feed(chunk);
  // The first refusal ends the run: the verdict cannot change, and the
  // vendor would otherwise retry for minutes.
  return !_state->parser_->verdict().blocked_.has_value();
}

auto prepared_launch::finish(std::expected<exec::command_outcome, exec::error> process) -> provider_outcome {
  _state->feed_.finish();
  provider_outcome outcome;
  outcome.stream_ = _state->parser_->verdict();
  if (!process) {
    outcome.class_      = provider_class::spawn_failed;
    outcome.diagnostic_ = exec::redacted_message(process.error());
    _state->scrub(outcome);
    return outcome;
  }
  // The terminal object must be PROVABLE: present in the transcript that was
  // retained, which is the evidence (tech spec D4/D6). The live parser was
  // offered every byte, including any past the ceiling, so its terminal
  // fields are re-derived from what was kept. Refusal detection keeps the
  // live answer: stopping early was right whatever the ceiling later cut.
  if (process->output_truncated_) {
    const auto live = outcome.stream_;
    auto       kept = parser_for(_state->vendor_);
    consume_transcript(*kept, process->standard_output_);
    outcome.stream_               = kept->verdict();
    outcome.stream_.blocked_      = live.blocked_;
    outcome.stream_.error_status_ = live.error_status_;
  }
  outcome.class_      = classify(outcome.stream_, *process);
  outcome.diagnostic_ = diagnostic_for(outcome.class_, outcome.stream_, *process);
  outcome.process_    = std::move(*process);
  _state->scrub(outcome);
  return outcome;
}

auto charge_for(const provider_outcome& outcome, std::uint64_t reserved) -> std::optional<token_charge> {
  if (outcome.stream_.usage_) {
    const auto&      usage = *outcome.stream_.usage_;
    const std::array counts{usage.input_tokens_, usage.output_tokens_, usage.cache_read_tokens_, usage.cache_creation_tokens_};
    if (std::ranges::any_of(counts, [](const auto& count) { return count.has_value(); })) {
      std::uint64_t total{};
      for (const auto& count : counts) {
        total += count.value_or(0U);
      }
      return token_charge{.tokens_ = total, .reported_ = true};
    }
  }
  if (!outcome.process_) {
    // Nothing was spawned, so nothing was spent: the supervisor's own answer.
    return token_charge{.tokens_ = 0U, .reported_ = true};
  }
  if (outcome.class_ == provider_class::termination_unconfirmed) {
    return std::nullopt;
  }
  return token_charge{.tokens_ = reserved, .reported_ = false};
}

auto prepare_provider(const config::provider_settings& settings, const request& request, const launch_setting& launch)
    -> std::expected<std::unique_ptr<prepared_launch>, provider_outcome> {
  auto credential = read_credential(settings.credential_);
  if (!credential) {
    // Credentials missing is a refusal like any other (tech spec D8), and
    // nothing is started without them.
    provider_outcome refused;
    refused.class_           = provider_class::blocked;
    refused.stream_.blocked_ = blocked_reason::authentication;
    refused.diagnostic_      = credential.error();
    return std::unexpected(std::move(refused));
  }

  auto environment   = provider_environment(settings, *credential);
  auto prepared      = std::make_unique<prepared_launch>(settings.vendor_, parser_for(settings.vendor_), std::move(*credential));
  prepared->request_ = exec::command_request{
      .executable_        = settings.command_,
      .arguments_         = argv_for(settings, request),
      .working_directory_ = launch.workspace_root_,
      .environment_       = std::move(environment),
      .deadline_          = request.deadline_.value_or(settings.default_deadline_.value_or(launch.default_deadline_)),
      .termination_grace_ = launch.termination_grace_,
      .output_limit_      = launch.output_limit_,
      .limits_            = exec::default_limits(exec::workload_kind::provider_agent),
      .transcript_        = launch.transcript_,
      .scratch_           = attempt_scratch_for(launch.attempt_root_)};
  prepared->observer_.stop = launch.stop_;
  // The observer refers into the prepared launch, which is never moved.
  prepared->observer_.on_output = [raw = prepared.get()](std::string_view chunk) { return raw->offer(chunk); };
  return prepared;
}

auto run_provider(const config::provider_settings& settings, const request& request, const launch_setting& launch)
    -> provider_outcome {
  auto prepared = prepare_provider(settings, request, launch);
  if (!prepared) {
    return std::move(prepared.error());
  }
  return (*prepared)->finish(exec::run((*prepared)->request_, (*prepared)->observer_));
}

} // namespace centurion::provider
