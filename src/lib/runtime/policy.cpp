/**
 * @file
 * @brief Implements closed runtime configuration resolution and budget settlement.
 *
 * Canonical non-secret effective values are hashed after validation. The budget
 * keeps committed usage and outstanding reservations separate, so an uncertain
 * crash cannot make capacity available to a retry.
 * @see centurion.runtime.policy
 */
module centurion.runtime.policy;

import centurion.crypto;
import std;

namespace centurion::runtime_policy {
namespace {

constexpr std::size_t maximum_bytes    = 1U * 1024U * 1024U * 1024U;
constexpr std::size_t maximum_count    = 65'536U;
constexpr auto        maximum_duration = std::chrono::hours(24);

auto parse_unsigned(std::string_view text, std::uint64_t maximum, std::string_view key)
    -> std::expected<std::uint64_t, std::string> {
  std::uint64_t value{};
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || value == 0U || value > maximum)
    return std::unexpected(std::format("{} must be a positive value within its supported ceiling", key));
  return value;
}

auto parse_duration(std::string_view text, bool allow_zero, std::string_view key)
    -> std::expected<std::chrono::milliseconds, std::string> {
  if (!text.ends_with("ms") && !text.ends_with("s"))
    return std::unexpected(std::format("{} must use ms or s units", key));
  const auto suffix_length = text.ends_with("ms") ? 2U : 1U;
  const auto count = parse_unsigned(text.substr(0U, text.size() - suffix_length), std::numeric_limits<std::uint64_t>::max(), key);
  if (!count) {
    if (allow_zero && (text == "0s" || text == "0ms"))
      return std::chrono::milliseconds::zero();
    return std::unexpected(count.error());
  }
  constexpr auto maximum_milliseconds =
      static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(maximum_duration).count());
  const auto multiplier = suffix_length == 2U ? std::uint64_t{1U} : std::uint64_t{1000U};
  if (*count > maximum_milliseconds / multiplier)
    return std::unexpected(std::format("{} exceeds the maximum duration", key));
  return std::chrono::milliseconds(*count * multiplier);
}

auto is_secret(std::string_view key) -> bool {
  return key == "api_key" || key == "credential";
}

auto known_key(std::string_view key) -> bool {
  return key == "startup_timeout" || key == "idle_grace" || key == "graceful_shutdown" || key == "force_stop_grace" ||
         key == "input_bytes" || key == "result_bytes" || key == "evidence_bytes" || key == "activity_concurrency" ||
         key == "attempt_ceiling" || key == "run_deadline" || key == "token_limit" || is_secret(key);
}

auto request_equal(const resource_request& left, const resource_request& right) -> bool {
  return left.input_bytes_ == right.input_bytes_ && left.result_bytes_ == right.result_bytes_ &&
         left.evidence_bytes_ == right.evidence_bytes_ && left.tokens_ == right.tokens_;
}

auto request_within(const resource_request& actual, const resource_request& reserved) -> bool {
  return actual.input_bytes_ <= reserved.input_bytes_ && actual.result_bytes_ <= reserved.result_bytes_ &&
         actual.evidence_bytes_ <= reserved.evidence_bytes_ &&
         (!actual.tokens_ || (reserved.tokens_ && *actual.tokens_ <= *reserved.tokens_));
}

auto subtract(std::size_t ceiling, std::size_t committed, std::size_t reserved) -> std::size_t {
  return ceiling - committed - reserved;
}

} // namespace

struct shared_budget::state {
  struct record {
    resource_request                request_;
    bool                            uncertain_{false};
    std::optional<resource_request> settled_usage_{};
  };

  mutable std::mutex                      mutex_;
  std::unordered_map<std::string, record> reservations_;
  resource_request                        committed_;
};

auto resolve_configuration(std::span<const configuration_entry> profile, std::span<const configuration_entry> invocation)
    -> std::expected<effective_configuration, std::string> {
  effective_configuration                                                       result;
  std::unordered_map<std::string, std::pair<std::string, configuration_source>> selected;
  const auto apply = [&](std::span<const configuration_entry> entries,
                         configuration_source                 source) -> std::expected<void, std::string> {
    std::unordered_set<std::string> seen;
    for (const auto& entry : entries) {
      if (!known_key(entry.key_))
        return std::unexpected(std::format("unknown configuration key: {}", entry.key_));
      if (!seen.insert(entry.key_).second)
        return std::unexpected(std::format("duplicate configuration key: {}", entry.key_));
      selected.insert_or_assign(entry.key_, std::pair{entry.value_, source});
    }
    return {};
  };
  if (const auto applied = apply(profile, configuration_source::profile); !applied)
    return std::unexpected(applied.error());
  if (const auto applied = apply(invocation, configuration_source::invocation); !applied)
    return std::unexpected(applied.error());

  const auto source_for = [&](std::string_view key) {
    const auto found = selected.find(std::string(key));
    return found == selected.end() ? configuration_source::defaults : found->second.second;
  };
  const auto value_for = [&](std::string_view key) -> std::optional<std::string_view> {
    const auto found = selected.find(std::string(key));
    if (found == selected.end())
      return std::nullopt;
    return found->second.first;
  };
  const auto duration = [&](std::string_view key, std::chrono::milliseconds& target,
                            bool allow_zero = false) -> std::expected<void, std::string> {
    if (const auto value = value_for(key)) {
      const auto parsed = parse_duration(*value, allow_zero, key);
      if (!parsed)
        return std::unexpected(parsed.error());
      target = *parsed;
    }
    return {};
  };
  const auto size = [&](std::string_view key, std::size_t& target, std::size_t maximum) -> std::expected<void, std::string> {
    if (const auto value = value_for(key)) {
      const auto parsed = parse_unsigned(*value, maximum, key);
      if (!parsed)
        return std::unexpected(parsed.error());
      target = static_cast<std::size_t>(*parsed);
    }
    return {};
  };
  if (const auto parsed = duration("startup_timeout", result.startup_timeout_); !parsed)
    return std::unexpected(parsed.error());
  if (const auto parsed = duration("idle_grace", result.idle_grace_, true); !parsed)
    return std::unexpected(parsed.error());
  if (const auto parsed = duration("graceful_shutdown", result.graceful_shutdown_); !parsed)
    return std::unexpected(parsed.error());
  if (const auto parsed = duration("force_stop_grace", result.force_stop_grace_); !parsed)
    return std::unexpected(parsed.error());
  if (const auto parsed = size("input_bytes", result.ceiling_.input_bytes_, maximum_bytes); !parsed)
    return std::unexpected(parsed.error());
  if (const auto parsed = size("result_bytes", result.ceiling_.result_bytes_, maximum_bytes); !parsed)
    return std::unexpected(parsed.error());
  if (const auto parsed = size("evidence_bytes", result.ceiling_.evidence_bytes_, maximum_bytes); !parsed)
    return std::unexpected(parsed.error());
  if (const auto parsed = size("activity_concurrency", result.ceiling_.activity_concurrency_, maximum_count); !parsed)
    return std::unexpected(parsed.error());
  if (const auto parsed = size("attempt_ceiling", result.ceiling_.attempt_ceiling_, maximum_count); !parsed)
    return std::unexpected(parsed.error());
  if (const auto parsed = duration("run_deadline", result.ceiling_.run_deadline_); !parsed)
    return std::unexpected(parsed.error());
  if (const auto value = value_for("token_limit")) {
    // Bounded by what the budget table's SQLite integer column can hold.
    const auto parsed =
        parse_unsigned(*value, static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()), "token_limit");
    if (!parsed)
      return std::unexpected(parsed.error());
    result.ceiling_.token_limit_ = *parsed;
  }

  constexpr std::array<std::string_view, 11U> keys{"startup_timeout", "idle_grace",   "graceful_shutdown", "force_stop_grace",
                                                   "input_bytes",     "result_bytes", "evidence_bytes",    "activity_concurrency",
                                                   "attempt_ceiling", "run_deadline", "token_limit"};
  std::string                                 canonical;
  for (const auto key : keys) {
    result.provenance_.push_back(configuration_provenance{.key_ = std::string(key), .source_ = source_for(key)});
    const auto append = [&](auto value) { canonical += std::format("{}={};", key, value); };
    if (key == "startup_timeout")
      append(result.startup_timeout_.count());
    else if (key == "idle_grace")
      append(result.idle_grace_.count());
    else if (key == "graceful_shutdown")
      append(result.graceful_shutdown_.count());
    else if (key == "force_stop_grace")
      append(result.force_stop_grace_.count());
    else if (key == "input_bytes")
      append(result.ceiling_.input_bytes_);
    else if (key == "result_bytes")
      append(result.ceiling_.result_bytes_);
    else if (key == "evidence_bytes")
      append(result.ceiling_.evidence_bytes_);
    else if (key == "activity_concurrency")
      append(result.ceiling_.activity_concurrency_);
    else if (key == "attempt_ceiling")
      append(result.ceiling_.attempt_ceiling_);
    else if (key == "run_deadline")
      append(result.ceiling_.run_deadline_.count());
    else if (result.ceiling_.token_limit_)
      append(*result.ceiling_.token_limit_);
    else
      append("none");
  }
  result.fingerprint_ = crypto::sha256_hex(canonical);
  return result;
}

auto configuration_source_name(configuration_source source) -> std::string_view {
  switch (source) {
  case configuration_source::defaults:
    return "defaults";
  case configuration_source::profile:
    return "profile";
  case configuration_source::invocation:
    return "invocation";
  }
  return "defaults";
}

auto configuration_provenance_of(const effective_configuration& configuration, std::string_view key) -> configuration_source {
  const auto found = std::ranges::find_if(configuration.provenance_, [key](const auto& item) { return item.key_ == key; });
  return found == configuration.provenance_.end() ? configuration_source::defaults : found->source_;
}

auto policy_snapshot_json(const effective_configuration& configuration) -> std::string {
  std::string provenance;
  for (const auto& item : configuration.provenance_) {
    if (!provenance.empty())
      provenance.push_back(',');
    const auto source = configuration_source_name(item.source_);
    std::format_to(std::back_inserter(provenance), R"json("{}":"{}")json", item.key_, source);
  }
  return std::format(
      R"json({{"fingerprint":"{}","force_stop_grace_ms":{},"graceful_shutdown_ms":{},"idle_grace_ms":{},"provenance":{{{}}},"startup_timeout_ms":{},"version":1}})json",
      configuration.fingerprint_, configuration.force_stop_grace_.count(), configuration.graceful_shutdown_.count(),
      configuration.idle_grace_.count(), provenance, configuration.startup_timeout_.count());
}

auto budget_snapshot_json(const effective_configuration& configuration) -> std::string {
  // `tokens` only when a ceiling is set (ADR-0070), so a run without one is
  // frozen with exactly the six keys every earlier run was.
  const auto tokens = configuration.ceiling_.token_limit_
                          ? std::format(R"json(,"tokens":{})json", *configuration.ceiling_.token_limit_)
                          : std::string{};
  return std::format(
      R"json({{"activity_concurrency":{},"attempt_ceiling":{},"evidence_bytes":{},"input_bytes":{},"result_bytes":{},"run_deadline_ms":{}{}}})json",
      configuration.ceiling_.activity_concurrency_, configuration.ceiling_.attempt_ceiling_,
      configuration.ceiling_.evidence_bytes_, configuration.ceiling_.input_bytes_, configuration.ceiling_.result_bytes_,
      configuration.ceiling_.run_deadline_.count(), tokens);
}

shared_budget::shared_budget(resource_ceiling ceiling) : _ceiling(std::move(ceiling)), _state(std::make_unique<state>()) {
}

shared_budget::~shared_budget() = default;

auto shared_budget::reserve(std::string attempt_id, resource_request request) -> std::expected<budget_reservation, std::string> {
  if (attempt_id.empty())
    return std::unexpected("attempt identity must not be empty");
  if (request.input_bytes_ > _ceiling.input_bytes_ || request.result_bytes_ > _ceiling.result_bytes_ ||
      request.evidence_bytes_ > _ceiling.evidence_bytes_)
    return std::unexpected("requested resource exceeds the frozen ceiling");
  if (request.tokens_ && !_ceiling.token_limit_)
    return std::unexpected("requested tokens have no frozen token ceiling");
  if (request.tokens_ && *request.tokens_ > *_ceiling.token_limit_)
    return std::unexpected("requested tokens exceed the frozen ceiling");

  std::lock_guard lock(_state->mutex_);
  if (const auto found = _state->reservations_.find(attempt_id); found != _state->reservations_.end()) {
    if (!request_equal(found->second.request_, request))
      return std::unexpected("attempt identity already has a different reservation");
    return budget_reservation{.attempt_id_ = std::move(attempt_id), .request_ = std::move(request)};
  }
  std::size_t   reserved_input{};
  std::size_t   reserved_result{};
  std::size_t   reserved_evidence{};
  std::uint64_t reserved_tokens{};
  for (const auto& [_, record] : _state->reservations_) {
    if (record.settled_usage_)
      continue;
    reserved_input += record.request_.input_bytes_;
    reserved_result += record.request_.result_bytes_;
    reserved_evidence += record.request_.evidence_bytes_;
    reserved_tokens += record.request_.tokens_.value_or(0U);
  }
  const auto pending =
      std::ranges::count_if(_state->reservations_, [](const auto& entry) { return !entry.second.settled_usage_; });
  if (pending >= static_cast<std::ptrdiff_t>(_ceiling.activity_concurrency_) ||
      _state->reservations_.size() + 1U > _ceiling.attempt_ceiling_ ||
      request.input_bytes_ > subtract(_ceiling.input_bytes_, _state->committed_.input_bytes_, reserved_input) ||
      request.result_bytes_ > subtract(_ceiling.result_bytes_, _state->committed_.result_bytes_, reserved_result) ||
      request.evidence_bytes_ > subtract(_ceiling.evidence_bytes_, _state->committed_.evidence_bytes_, reserved_evidence) ||
      (request.tokens_ && *request.tokens_ > *_ceiling.token_limit_ - _state->committed_.tokens_.value_or(0U) - reserved_tokens))
    return std::unexpected("shared run budget is exhausted");
  _state->reservations_.emplace(attempt_id, state::record{.request_ = request});
  return budget_reservation{.attempt_id_ = std::move(attempt_id), .request_ = std::move(request)};
}

auto shared_budget::settle(const budget_reservation& reservation, resource_request actual_usage)
    -> std::expected<void, std::string> {
  std::lock_guard lock(_state->mutex_);
  const auto      found = _state->reservations_.find(reservation.attempt_id_);
  if (found == _state->reservations_.end())
    return std::unexpected("settlement does not name an admitted attempt");
  if (!request_equal(found->second.request_, reservation.request_) || !request_within(actual_usage, reservation.request_))
    return std::unexpected("settlement does not match its reservation");
  if (found->second.settled_usage_) {
    if (!request_equal(*found->second.settled_usage_, actual_usage))
      return std::unexpected("repeated settlement changed observed usage");
    return {};
  }
  _state->committed_.input_bytes_ += actual_usage.input_bytes_;
  _state->committed_.result_bytes_ += actual_usage.result_bytes_;
  _state->committed_.evidence_bytes_ += actual_usage.evidence_bytes_;
  if (actual_usage.tokens_)
    _state->committed_.tokens_ = _state->committed_.tokens_.value_or(0U) + *actual_usage.tokens_;
  found->second.settled_usage_ = std::move(actual_usage);
  return {};
}

auto shared_budget::mark_uncertain(const budget_reservation& reservation) -> std::expected<void, std::string> {
  std::lock_guard lock(_state->mutex_);
  const auto      found = _state->reservations_.find(reservation.attempt_id_);
  if (found == _state->reservations_.end() || found->second.settled_usage_ ||
      !request_equal(found->second.request_, reservation.request_))
    return std::unexpected("uncertain reservation does not match an admitted attempt");
  found->second.uncertain_ = true;
  return {};
}

auto shared_budget::snapshot() const -> budget_snapshot {
  std::lock_guard lock(_state->mutex_);
  std::size_t     reserved_input{};
  std::size_t     reserved_result{};
  std::size_t     reserved_evidence{};
  std::uint64_t   reserved_tokens{};
  std::size_t     pending{};
  for (const auto& [_, record] : _state->reservations_) {
    if (record.settled_usage_)
      continue;
    ++pending;
    reserved_input += record.request_.input_bytes_;
    reserved_result += record.request_.result_bytes_;
    reserved_evidence += record.request_.evidence_bytes_;
    reserved_tokens += record.request_.tokens_.value_or(0U);
  }
  return budget_snapshot{
      .available_activities_     = _ceiling.activity_concurrency_ - pending,
      .remaining_input_bytes_    = subtract(_ceiling.input_bytes_, _state->committed_.input_bytes_, reserved_input),
      .remaining_result_bytes_   = subtract(_ceiling.result_bytes_, _state->committed_.result_bytes_, reserved_result),
      .remaining_evidence_bytes_ = subtract(_ceiling.evidence_bytes_, _state->committed_.evidence_bytes_, reserved_evidence),
      .remaining_tokens_ = _ceiling.token_limit_
                               ? std::optional(*_ceiling.token_limit_ - _state->committed_.tokens_.value_or(0U) - reserved_tokens)
                               : std::nullopt,
      .pending_reservations_ = pending,
  };
}

} // namespace centurion::runtime_policy
