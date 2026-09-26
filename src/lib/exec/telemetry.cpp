/**
 * @file
 * @brief Redacted telemetry and audit evidence for a supervised command.
 */
module centurion.exec;

import etc.json;
import std;

namespace centurion::exec {

namespace {

/** @brief Whether a character can appear inside an unquoted path on the wire. */
auto is_path_character(char value) noexcept -> bool {
  const auto byte = static_cast<unsigned char>(value);
  // Deliberately generous: a path may contain almost anything except the
  // delimiters that end a token in a diagnostic. Being generous here means the
  // sweep takes MORE of a path, which errs toward redaction.
  return byte > 0x20U && value != '"' && value != '\'' && value != ',' && value != ';' && value != ')' && value != ']';
}

/**
 * @brief Whether a character ends the token before it.
 *
 * Only a `/` that STARTS a token begins an absolute path. A `/` in the middle
 * of one is a relative path's separator, and treating it as a path start would
 * swallow the component before it — `bin/tool` became `bintool` before this
 * distinction existed.
 */
auto is_token_boundary(char value) noexcept -> bool {
  return std::isspace(static_cast<unsigned char>(value)) != 0 || value == '"' || value == '\'' || value == '(' || value == '[' ||
         value == '=' || value == ':' || value == ',';
}

/** @brief The final component of a path-like token, or the token when it has none. */
auto final_component(std::string_view token) -> std::string_view {
  // Trailing separators first, so `/a/b/` reduces to `b` rather than nothing.
  while (token.size() > 1U && token.back() == '/') {
    token.remove_suffix(1U);
  }
  const auto slash = token.find_last_of('/');
  if (slash == std::string_view::npos) {
    return token;
  }
  const auto tail = token.substr(slash + 1U);
  // A path that is only separators reduces to the root marker rather than to
  // an empty string, which would silently delete the token from a message.
  return tail.empty() ? std::string_view{"/"} : tail;
}

/** @brief The stored spelling of a disposition. */
auto disposition_name(disposition how) noexcept -> std::string_view {
  switch (how) {
  case disposition::exited:
    return "exited";
  case disposition::signalled:
    return "signalled";
  case disposition::timed_out:
    return "timed_out";
  case disposition::cancelled:
    return "cancelled";
  }
  return "exited";
}

/** @brief The stored spelling of a ceiling. */
auto limit_name(resource_limit limit) noexcept -> std::string_view {
  switch (limit) {
  case resource_limit::cpu_time:
    return "cpu_time";
  case resource_limit::address_space:
    return "address_space";
  case resource_limit::descriptors:
    return "descriptors";
  case resource_limit::processes:
    return "processes";
  }
  return "cpu_time";
}

} // namespace

auto redact_host_paths(std::string_view text) -> std::string {
  std::string redacted;
  redacted.reserve(text.size());
  std::size_t offset = 0U;
  while (offset < text.size()) {
    const bool starts_token = offset == 0U || is_token_boundary(text[offset - 1U]);
    if (text[offset] != '/' || !starts_token) {
      redacted.push_back(text[offset]);
      ++offset;
      continue;
    }
    // An absolute path starts here. Take the whole token, then keep only its
    // final component.
    auto end = offset;
    while (end < text.size() && is_path_character(text[end])) {
      ++end;
    }
    const auto token = text.substr(offset, end - offset);
    redacted.append(final_component(token));
    offset = end;
  }
  return redacted;
}

auto telemetry_for(const command_request& request, const command_outcome& outcome) -> command_telemetry {
  command_telemetry telemetry;
  // Basename only: the directories above it describe the host, not the command.
  telemetry.executable_name_ = std::string(final_component(request.executable_.string()));
  telemetry.argument_count_  = request.arguments_.size();
  // The values are never copied here. Only the count, and the digest the
  // caller already computed for the ledger.
  telemetry.working_directory_name_ =
      request.working_directory_.empty() ? std::string{} : std::string(final_component(request.working_directory_.string()));
  telemetry.disposition_ = std::string(disposition_name(outcome.disposition_));
  if (outcome.disposition_ == disposition::exited) {
    telemetry.exit_status_ = outcome.exit_status_;
  }
  if (outcome.termination_signal_ != 0) {
    telemetry.termination_signal_ = outcome.termination_signal_;
  }
  // Sizes, not contents: how much a command printed is operationally useful
  // and discloses nothing about what it printed.
  telemetry.standard_output_bytes_ = outcome.standard_output_.size();
  telemetry.standard_error_bytes_  = outcome.standard_error_.size();
  telemetry.output_truncated_      = outcome.output_truncated_;
  telemetry.error_truncated_       = outcome.error_truncated_;
  telemetry.duration_ms_           = outcome.duration_.count();
  for (const auto& limit : outcome.limits_) {
    if (limit.applied_) {
      telemetry.applied_limits_.push_back(limit.limit_);
    } else {
      telemetry.unapplied_limits_.push_back(limit.limit_);
    }
  }
  return telemetry;
}

auto telemetry_json(const command_telemetry& telemetry) -> std::string {
  etc::json::writer out;
  out.begin_object();
  // Fixed key order so the same command produces the same bytes, which is what
  // lets audit evidence be compared and digested.
  out.key("argument_count").value(static_cast<std::int64_t>(telemetry.argument_count_));
  out.key("argument_digest").value(telemetry.argument_digest_);
  out.key("disposition").value(telemetry.disposition_);
  out.key("duration_ms").value(telemetry.duration_ms_);
  out.key("error_truncated").value(telemetry.error_truncated_);
  out.key("executable_name").value(telemetry.executable_name_);

  out.key("exit_status");
  if (telemetry.exit_status_) {
    out.value(static_cast<std::int64_t>(*telemetry.exit_status_));
  } else {
    out.null();
  }

  out.key("limits_applied");
  out.begin_array();
  for (const auto limit : telemetry.applied_limits_) {
    out.value(limit_name(limit));
  }
  out.end_array();

  out.key("limits_unapplied");
  out.begin_array();
  for (const auto limit : telemetry.unapplied_limits_) {
    out.value(limit_name(limit));
  }
  out.end_array();

  out.key("output_truncated").value(telemetry.output_truncated_);
  out.key("standard_error_bytes").value(static_cast<std::int64_t>(telemetry.standard_error_bytes_));
  out.key("standard_output_bytes").value(static_cast<std::int64_t>(telemetry.standard_output_bytes_));

  out.key("termination_signal");
  if (telemetry.termination_signal_) {
    out.value(static_cast<std::int64_t>(*telemetry.termination_signal_));
  } else {
    out.null();
  }

  out.key("working_directory_name").value(telemetry.working_directory_name_);
  out.end_object();
  auto rendered = out.finish();
  if (!rendered) {
    // Only reachable if this function's begin/end calls are unbalanced, which
    // is a programming error rather than anything the input can cause. It
    // still returns VALID JSON that says so: an empty string would be
    // indistinguishable from an absent field at every downstream reader.
    return R"({"telemetry_error":"could not render command telemetry"})";
  }
  return *rendered;
}

auto redacted_message(const error& failure) -> std::string {
  return redact_host_paths(failure.message_);
}

} // namespace centurion::exec
