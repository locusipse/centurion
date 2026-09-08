/**
 * @file
 * @brief Implements durable activity-worker execution for `centurion.activity`.
 *
 * The worker claims scheduled activities from `centurion.store`, invokes their asynchronous handlers through
 * `centurion.async`, and commits fenced completion or failure results for workflow replay.
 * @see centurion.activity
 * @see centurion.store
 */
module centurion.activity;

import centurion.async;
import centurion.store;
import std;

namespace centurion::activity {
namespace {

auto store_failure(std::string_view context, const store::error& failure) -> std::runtime_error {
  return std::runtime_error(std::format("{}: {}", context, failure.message()));
}

auto protobuf_error_code(std::string_view error_class) -> std::string_view {
  if (error_class == "invalid_argument") {
    return "ERROR_CODE_INVALID_ARGUMENT";
  }
  if (error_class == "not_found") {
    return "ERROR_CODE_NOT_FOUND";
  }
  if (error_class == "conflict") {
    return "ERROR_CODE_CONFLICT";
  }
  if (error_class == "failed_precondition") {
    return "ERROR_CODE_FAILED_PRECONDITION";
  }
  if (error_class == "resource_exhausted") {
    return "ERROR_CODE_RESOURCE_EXHAUSTED";
  }
  if (error_class == "unavailable") {
    return "ERROR_CODE_UNAVAILABLE";
  }
  if (error_class == "cancelled") {
    return "ERROR_CODE_CANCELLED";
  }
  return "ERROR_CODE_INTERNAL";
}

auto protobuf_timestamp(store::timestamp value) -> std::string {
  const auto day  = std::chrono::floor<std::chrono::days>(value);
  const auto date = std::chrono::year_month_day(day);
  const auto time = std::chrono::hh_mm_ss(value - day);
  return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z", static_cast<int>(date.year()),
                     static_cast<unsigned>(date.month()), static_cast<unsigned>(date.day()), time.hours().count(),
                     time.minutes().count(), time.seconds().count(), time.subseconds().count());
}

auto completed_payload(const store::activity_claim& claim, std::string_view result_json) -> std::string {
  return std::format(R"json({{"schema_version":1,"activity_id":"{}","attempt_id":"{}","lease_generation":{},"result":{}}})json",
                     claim.activity_.id_, claim.attempt_.id_, claim.activity_.lease_generation_, result_json);
}

auto failed_payload(const store::activity_claim& claim, const execution_result& result, std::optional<store::timestamp> retry_at)
    -> std::string {
  auto payload = std::format(
      R"json({{"schema_version":1,"activity_id":"{}","attempt_id":"{}","error":{{"code":"{}","message":"activity attempt failed","retryable":{}}}}})json",
      claim.activity_.id_, claim.attempt_.id_, protobuf_error_code(result.error_class_), retry_at ? "true" : "false");
  if (!retry_at) {
    return payload;
  }
  payload.pop_back();
  payload += std::format(R"json(,"retry_at":"{}"}})json", protobuf_timestamp(*retry_at));
  return payload;
}

auto internal_failure(std::string error_class, std::string message) -> execution_result {
  return execution_result{
      .status_        = execution_status::failed,
      .result_json_   = std::nullopt,
      .error_class_   = std::move(error_class),
      .error_message_ = std::move(message),
      .error_json_    = R"json({"code":"internal","retryable":false})json",
      .retry_after_   = std::nullopt,
  };
}

auto validate_result(execution_result result) -> execution_result {
  if (result.status_ == execution_status::succeeded && result.result_json_ && !result.error_json_ &&
      !result.result_json_->empty()) {
    return result;
  }
  if (result.status_ == execution_status::failed && !result.result_json_ && result.error_json_ && !result.error_class_.empty()) {
    return result;
  }
  return internal_failure("invalid_handler_result", "activity handler returned an invalid result");
}

class execution_completion {
  std::stop_source*                   _source;
  std::shared_ptr<std::atomic_size_t> _active;
  std::function<void()>               _cleanup;

public:
  execution_completion(std::stop_source& source, std::shared_ptr<std::atomic_size_t> active,
                       std::function<void()> cleanup) noexcept
      : _source(std::addressof(source)), _active(std::move(active)), _cleanup(std::move(cleanup)) {
  }

  ~execution_completion() {
    _source->request_stop();
    _cleanup();
    _active->fetch_sub(1, std::memory_order_acq_rel);
  }
};

auto expected_control_fence(store::activity_repository& repository, const store::activity_claim& claim,
                            const store::error& failure) -> bool {
  if (failure.code() != store::error_code::conflict)
    return false;
  auto current = repository.find(claim.activity_.id_);
  if (!current || !*current)
    return false;
  return (**current).status_ == store::activity_status::cancelled ||
         (**current).cancellation_generation_ != claim.activity_.cancellation_generation_;
}

} // namespace

// Returns an empty string when the claimed activity and the registration describe the same frozen
// contract, and otherwise the redacted reason the two cannot be the same implementation. Nothing is
// dispatched on a mismatch, so an old run is never resolved against a contract it did not record.
auto activity_worker::resolve_contract(const activity_registration& registration, const store::activity& claimed) const
    -> std::expected<std::string, error> {
  if (!claimed.contract_id_ && !registration.contract_) {
    return std::string{};
  }
  if (!claimed.contract_id_) {
    return std::format("activity {} recorded no implementation contract and cannot adopt registered contract {}",
                       claimed.activity_type_, registration.contract_->qualified_name_);
  }
  if (!registration.contract_) {
    return std::format("activity {} recorded implementation contract {} but its registration declares none",
                       claimed.activity_type_, *claimed.contract_id_);
  }
  auto recorded = _repository->find_contract(*claimed.contract_id_);
  if (!recorded) {
    return std::unexpected(error(error_code::store, std::string(recorded.error().message())));
  }
  if (!*recorded) {
    return std::format("activity {} references contract {}, which is absent from this database", claimed.activity_type_,
                       *claimed.contract_id_);
  }
  if ((**recorded).identity_ != *registration.contract_) {
    return std::format("activity {} recorded contract {} does not match the registered implementation contract",
                       claimed.activity_type_, (**recorded).identity_.qualified_name_);
  }
  return std::string{};
}

struct activity_worker::execution_state {
  store::activity_claim                claim_;
  std::optional<activity_registration> registration_;
  std::string                          refusal_class_;
  std::string                          refusal_message_;
  std::stop_source                     heartbeat_stop_;
  std::stop_source                     control_stop_;
  std::shared_ptr<std::atomic_size_t>  active_;
};

struct activity_worker::runtime_state {
  std::shared_ptr<std::atomic_size_t>                                  active_{std::make_shared<std::atomic_size_t>(0)};
  std::mutex                                                           mutex_;
  std::unordered_multimap<std::string, std::weak_ptr<execution_state>> executions_;
};

auto activity_registry::register_activity(activity_registration registration) -> std::expected<void, error> {
  if (registration.activity_type_.empty() || !registration.handler_) {
    return std::unexpected(error(error_code::invalid_registration, "activity registration requires a type and handler"));
  }
  const auto       type = registration.activity_type_;
  std::unique_lock lock(_mutex);
  if (!_registrations.emplace(type, std::move(registration)).second) {
    return std::unexpected(error(error_code::duplicate_type, std::format("activity type {} is already registered", type)));
  }
  return {};
}

auto activity_registry::find(std::string_view activity_type) const -> std::optional<activity_registration> {
  std::shared_lock lock(_mutex);
  const auto       found = _registrations.find(std::string(activity_type));
  if (found == _registrations.end()) {
    return std::nullopt;
  }
  return found->second;
}

auto activity_registry::size() const -> std::size_t {
  std::shared_lock lock(_mutex);
  return _registrations.size();
}

activity_worker::activity_worker(store::activity_repository& repository, activity_registry& registry, worker_config configuration,
                                 clock_source clock, identifier_source identifiers)
    : _repository(std::addressof(repository)), _registry(std::addressof(registry)), _configuration(std::move(configuration)),
      _clock(std::move(clock)), _identifiers(std::move(identifiers)), _runtime(std::make_shared<runtime_state>()) {
}

auto activity_worker::create(store::activity_repository& repository, activity_registry& registry, worker_config configuration,
                             clock_source clock, identifier_source identifiers) -> std::expected<activity_worker, error> {
  if (configuration.worker_id_.empty() || configuration.heartbeat_interval_ <= std::chrono::milliseconds::zero() ||
      configuration.lease_duration_ <= configuration.heartbeat_interval_ || !clock || !identifiers) {
    return std::unexpected(
        error(error_code::invalid_configuration,
              "activity worker requires an identity, clock, ID source, and lease longer than heartbeat interval"));
  }
  return activity_worker(repository, registry, std::move(configuration), std::move(clock), std::move(identifiers));
}

auto activity_worker::dispatch_one(async::task_scope& scope) -> std::expected<bool, error> {
  const auto now     = _clock();
  auto       claimed = _repository->claim_next(store::claim_activity_request{
      .worker_id_                  = _configuration.worker_id_,
      .attempt_id_                 = _identifiers(),
      .now_                        = now,
      .lease_expires_at_           = now + _configuration.lease_duration_,
      .result_bytes_reservation_   = _configuration.result_bytes_reservation_,
      .evidence_bytes_reservation_ = _configuration.evidence_bytes_reservation_,
      .resolvable_contracts_ =
          _configuration.resolvable_contracts_ ? std::optional{_configuration.resolvable_contracts_()} : std::nullopt,
  });
  if (!claimed) {
    return std::unexpected(error(error_code::store, std::string(claimed.error().message())));
  }
  if (!*claimed) {
    return false;
  }

  auto registration = _registry->find((**claimed).activity_.activity_type_);
  if (registration && registration->effect_ != (**claimed).activity_.effect_) {
    registration.reset();
  }
  std::string refusal_class;
  std::string refusal_message;
  if (registration) {
    auto resolved = resolve_contract(*registration, (**claimed).activity_);
    if (!resolved) {
      return std::unexpected(std::move(resolved.error()));
    }
    if (!resolved->empty()) {
      registration.reset();
      refusal_class   = "unavailable_contract";
      refusal_message = std::move(*resolved);
    }
  }
  auto state = std::make_shared<execution_state>(execution_state{
      .claim_           = std::move(**claimed),
      .registration_    = std::move(registration),
      .refusal_class_   = std::move(refusal_class),
      .refusal_message_ = std::move(refusal_message),
      .heartbeat_stop_  = {},
      .control_stop_    = {},
      .active_          = _runtime->active_,
  });
  {
    std::scoped_lock lock(_runtime->mutex_);
    _runtime->executions_.emplace(state->claim_.activity_.run_id_, state);
  }
  state->active_->fetch_add(1, std::memory_order_acq_rel);
  if (!scope.spawn(heartbeat(state))) {
    std::scoped_lock lock(_runtime->mutex_);
    std::erase_if(_runtime->executions_, [state](const auto& entry) {
      const auto execution = entry.second.lock();
      return !execution || execution == state;
    });
    state->active_->fetch_sub(1, std::memory_order_acq_rel);
    return std::unexpected(error(error_code::scope_stopped, "activity scope stopped before heartbeat dispatch"));
  }
  if (!scope.spawn(execute(state))) {
    state->heartbeat_stop_.request_stop();
    std::scoped_lock lock(_runtime->mutex_);
    std::erase_if(_runtime->executions_, [state](const auto& entry) {
      const auto execution = entry.second.lock();
      return !execution || execution == state;
    });
    state->active_->fetch_sub(1, std::memory_order_acq_rel);
    return std::unexpected(error(error_code::scope_stopped, "activity scope stopped before execution dispatch"));
  }
  return true;
}

auto activity_worker::execute(std::shared_ptr<execution_state> state) -> async::task<void> {
  execution_completion completion(state->heartbeat_stop_, state->active_, [runtime = _runtime, state] {
    std::scoped_lock lock(runtime->mutex_);
    std::erase_if(runtime->executions_, [state](const auto& entry) {
      const auto execution = entry.second.lock();
      return !execution || execution == state;
    });
  });
  const auto           cancellation = co_await async::current_stop_token();
  std::stop_callback   linked_stop(cancellation, [state] { state->control_stop_.request_stop(); });
  execution_result     result;
  if (!state->registration_) {
    result = state->refusal_class_.empty()
                 ? internal_failure("unregistered_activity", "activity type is not registered with its durable effect contract")
                 : internal_failure(state->refusal_class_, state->refusal_message_);
  } else {
    const auto dispatch_time = _clock();
    auto       dispatched    = _repository->record_dispatch(store::activity_dispatch{
        .activity_id_      = state->claim_.activity_.id_,
        .attempt_id_       = state->claim_.attempt_.id_,
        .worker_id_        = state->claim_.attempt_.worker_id_,
        .lease_generation_ = state->claim_.activity_.lease_generation_,
        .state_            = store::dispatch_state::dispatched,
        .observed_at_      = dispatch_time,
    });
    if (!dispatched) {
      if (expected_control_fence(*_repository, state->claim_, dispatched.error()))
        co_return;
      throw store_failure("record activity dispatch", dispatched.error());
    }
    try {
      result = co_await state->registration_->handler_(
          activity_context{.claim_ = state->claim_, .cancellation_ = state->control_stop_.get_token()});
      result = validate_result(std::move(result));
    } catch (const std::exception& failure) {
      result = internal_failure("handler_exception", failure.what());
    } catch (...) {
      result = internal_failure("handler_exception", "activity handler threw a non-standard exception");
    }
  }

  if (cancellation.stop_requested() || state->control_stop_.stop_requested()) {
    co_return;
  }

  const auto finished_at = _clock();
  if (result.status_ == execution_status::succeeded) {
    auto completed = _repository->complete(store::complete_activity_request{
        .activity_id_        = state->claim_.activity_.id_,
        .attempt_id_         = state->claim_.attempt_.id_,
        .worker_id_          = state->claim_.attempt_.worker_id_,
        .lease_generation_   = state->claim_.activity_.lease_generation_,
        .result_json_        = *result.result_json_,
        .evidence_json_      = "0",
        .event_id_           = _identifiers(),
        .correlation_id_     = state->claim_.activity_.run_id_,
        .event_payload_json_ = completed_payload(state->claim_, *result.result_json_),
        .completed_at_       = finished_at,
    });
    if (!completed) {
      if (expected_control_fence(*_repository, state->claim_, completed.error()))
        co_return;
      throw store_failure("complete activity", completed.error());
    }
    co_return;
  }

  const auto retry_at = result.retry_after_ ? std::optional<store::timestamp>(finished_at + *result.retry_after_) : std::nullopt;
  auto       failed   = _repository->fail(store::fail_activity_request{
      .activity_id_        = state->claim_.activity_.id_,
      .attempt_id_         = state->claim_.attempt_.id_,
      .worker_id_          = state->claim_.attempt_.worker_id_,
      .lease_generation_   = state->claim_.activity_.lease_generation_,
      .error_class_        = result.error_class_,
      .error_message_      = result.error_message_,
      .error_json_         = *result.error_json_,
      .timer_id_           = retry_at ? std::optional<std::string>(_identifiers()) : std::nullopt,
      .retry_at_           = retry_at,
      .event_id_           = _identifiers(),
      .correlation_id_     = state->claim_.activity_.run_id_,
      .event_payload_json_ = failed_payload(state->claim_, result, retry_at),
      .failed_at_          = finished_at,
  });
  if (!failed) {
    if (expected_control_fence(*_repository, state->claim_, failed.error()))
      co_return;
    throw store_failure("fail activity", failed.error());
  }
}

auto activity_worker::active() const noexcept -> std::size_t {
  return _runtime->active_->load(std::memory_order_acquire);
}

auto activity_worker::request_stop_run(std::string_view run_id) noexcept -> std::size_t {
  std::vector<std::shared_ptr<execution_state>> executions;
  {
    std::scoped_lock lock(_runtime->mutex_);
    const auto [first, last] = _runtime->executions_.equal_range(std::string(run_id));
    for (auto iterator = first; iterator != last; ++iterator)
      if (auto execution = iterator->second.lock())
        executions.push_back(std::move(execution));
    std::erase_if(_runtime->executions_, [](const auto& entry) { return entry.second.expired(); });
  }
  std::size_t stopped = 0;
  for (const auto& execution : executions) {
    stopped += execution->control_stop_.request_stop() ? 1U : 0U;
    execution->heartbeat_stop_.request_stop();
  }
  return stopped;
}

activity_supervisor::activity_supervisor(store::activity_repository& repository, activity_worker& worker,
                                         supervisor_config configuration, clock_source clock, async::executor& executor)
    : _repository(std::addressof(repository)), _worker(std::addressof(worker)), _configuration(configuration),
      _clock(std::move(clock)), _work_scope(std::make_unique<async::task_scope>(executor)) {
}

auto activity_supervisor::create(store::activity_repository& repository, activity_worker& worker, supervisor_config configuration,
                                 clock_source clock, async::executor& executor) -> std::expected<activity_supervisor, error> {
  if (configuration.max_concurrency_ == 0 || configuration.poll_interval_ <= std::chrono::milliseconds::zero() || !clock) {
    return std::unexpected(
        error(error_code::invalid_configuration, "activity supervisor requires positive concurrency and polling intervals"));
  }
  return activity_supervisor(repository, worker, configuration, std::move(clock), executor);
}

auto activity_supervisor::run() -> async::task<std::expected<void, error>> {
  if (_started) {
    co_return std::unexpected(error(error_code::invalid_configuration, "activity supervisor can only run once"));
  }
  _started                 = true;
  const auto cancellation  = co_await async::current_stop_token();
  const auto stop_children = [this]() -> async::task<std::optional<error>> {
    _work_scope->request_stop();
    std::stop_source drain_wait;
    while (_work_scope->active() != 0U) {
      // Yield behind queued child cancellation without advancing deterministic time.
      co_await async::sleep_for(std::chrono::milliseconds::zero(), drain_wait.get_token());
    }
    auto result = _work_scope->snapshot();
    if (!result.failures_.empty()) {
      co_return error(error_code::store, "an activity worker child terminated with an observed exception");
    }
    co_return std::nullopt;
  };

  while (!cancellation.stop_requested()) {
    const auto now       = _clock();
    auto       recovered = _repository->recover_expired(now);
    if (!recovered) {
      co_await stop_children();
      co_return std::unexpected(error(error_code::store, std::string(recovered.error().message())));
    }
    auto fired = _repository->fire_due_timers(now);
    if (!fired) {
      co_await stop_children();
      co_return std::unexpected(error(error_code::store, std::string(fired.error().message())));
    }
    if (!_work_scope->snapshot().failures_.empty()) {
      auto child_error = co_await stop_children();
      co_return std::unexpected(std::move(*child_error));
    }

    while (_worker->active() < _configuration.max_concurrency_) {
      auto dispatched = _worker->dispatch_one(*_work_scope);
      if (!dispatched) {
        co_await stop_children();
        co_return std::unexpected(std::move(dispatched.error()));
      }
      if (!*dispatched) {
        break;
      }
    }

    const auto waited = co_await async::sleep_for(_configuration.poll_interval_);
    if (waited == async::wait_status::cancelled) {
      break;
    }
  }

  if (auto child_error = co_await stop_children()) {
    co_return std::unexpected(std::move(*child_error));
  }
  co_return std::expected<void, error>{};
}

auto activity_worker::heartbeat(std::shared_ptr<execution_state> state) -> async::task<void> {
  const auto         parent_token = co_await async::current_stop_token();
  std::stop_callback linked_stop(parent_token, [&state] { state->heartbeat_stop_.request_stop(); });
  while (true) {
    const auto wait = co_await async::sleep_for(_configuration.heartbeat_interval_, state->heartbeat_stop_.get_token());
    if (wait == async::wait_status::cancelled) {
      co_return;
    }
    const auto now     = _clock();
    auto       renewed = _repository->heartbeat(store::activity_heartbeat{
        .activity_id_      = state->claim_.activity_.id_,
        .attempt_id_       = state->claim_.attempt_.id_,
        .worker_id_        = state->claim_.attempt_.worker_id_,
        .lease_generation_ = state->claim_.activity_.lease_generation_,
        .now_              = now,
        .lease_expires_at_ = now + _configuration.lease_duration_,
    });
    if (!renewed) {
      if (expected_control_fence(*_repository, state->claim_, renewed.error()))
        co_return;
      throw store_failure("heartbeat activity", renewed.error());
    }
  }
}

} // namespace centurion::activity
