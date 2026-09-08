/**
 * @file
 * @brief Implements `centurion.extension`'s descriptor registry and activity-registration adapter.
 *
 * Adaptation into `centurion::activity::activity_registration` re-derives every admission decision on each
 * dispatched attempt from a snapshot taken under the registry lock, so authorization changes and capacity
 * exhaustion are honored per attempt rather than frozen at adaptation time.
 * @see centurion.extension
 * @see centurion.activity
 */
module centurion.extension;

import centurion.activity;
import centurion.async;
import centurion.store;
import etc.error;
import etc.json;
import std;

namespace centurion::extension {
namespace {

auto refused(std::string error_class, std::string message) -> activity::execution_result {
  return activity::execution_result{
      .status_        = activity::execution_status::failed,
      .result_json_   = std::nullopt,
      .error_class_   = std::move(error_class),
      .error_message_ = std::move(message),
      .error_json_    = R"json({"code":"failed_precondition","retryable":false})json",
      .retry_after_   = std::nullopt,
  };
}

auto capacity_exhausted() -> activity::execution_result {
  return activity::execution_result{
      .status_        = activity::execution_status::failed,
      .result_json_   = std::nullopt,
      .error_class_   = "capacity_exhausted",
      .error_message_ = "extension concurrency ceiling reached",
      .error_json_    = R"json({"code":"resource_exhausted","retryable":true})json",
      .retry_after_   = std::chrono::milliseconds(1000),
  };
}

/**
 * @brief Read the caller-declared `requested_capabilities` array from canonical activity input.
 *
 * Missing input, a missing field, or a non-array field are all treated as an empty request: only an
 * explicit non-string element is a malformed request, since the field is optional caller-supplied data,
 * not a required schema member.
 */
auto requested_capabilities(std::string_view input_json) -> std::expected<std::vector<std::string>, std::string> {
  auto document = etc::json::document::parse(input_json);
  if (!document) {
    return std::vector<std::string>{};
  }
  auto field = document->at_pointer("/requested_capabilities");
  if (!field) {
    return std::vector<std::string>{};
  }
  auto elements = field->get_array();
  if (!elements) {
    return std::vector<std::string>{};
  }
  std::vector<std::string> capabilities;
  for (const auto& element : *elements) {
    auto text = element.get<std::string>();
    if (!text) {
      return std::unexpected("requested_capabilities must be an array of strings");
    }
    capabilities.push_back(std::move(*text));
  }
  return capabilities;
}

auto is_subset(const std::vector<std::string>& requested, const std::vector<std::string>& authorized) -> bool {
  return std::ranges::all_of(requested, [&authorized](const std::string& capability) {
    return std::ranges::find(authorized, capability) != authorized.end();
  });
}

/**
 * @brief Run one handler instance's `execute` as a free coroutine and capture its outcome or exception.
 *
 * This must be a free function, not a capturing lambda: a lambda coroutine's captures live in the closure
 * object, and an immediately-invoked closure temporary is destroyed at the end of its full expression, long
 * before a scope-spawned coroutine actually resumes on its executor. A free coroutine's parameters are
 * copied into its own frame, so the references below stay valid for the coroutine's entire lifetime.
 * @param handler_instance Per-attempt handler owning this execution.
 * @param owned_work Structured scope passed through to the handler for its own owned children.
 * @param context Claimed activity, fenced attempt, and cancellation token.
 * @param outcome Set to the handler's result when `execute` returns normally.
 * @param thrown Set to the active exception when `execute` throws.
 */
auto run_handler_execution(activity_handler& handler_instance, async::task_scope& owned_work, activity::activity_context context,
                           std::optional<activity::execution_result>& outcome, std::exception_ptr& thrown) -> async::task<void> {
  try {
    outcome = co_await handler_instance.execute(owned_work, context);
  } catch (...) {
    thrown = std::current_exception();
  }
}

auto capability_array(std::vector<std::string> capabilities) -> std::string {
  std::ranges::sort(capabilities);
  const auto duplicates = std::ranges::unique(capabilities);
  capabilities.erase(duplicates.begin(), duplicates.end());
  std::string encoded("[");
  for (const auto& capability : capabilities) {
    if (encoded.size() > 1U) {
      encoded.push_back(',');
    }
    encoded.push_back('"');
    for (const auto character : capability) {
      if (character == '"' || character == '\\') {
        encoded.push_back('\\');
      }
      encoded.push_back(character);
    }
    encoded.push_back('"');
  }
  encoded.push_back(']');
  return encoded;
}

} // namespace

auto contract_identity(const activity_descriptor& descriptor) -> store::activity_contract_identity {
  return store::activity_contract_identity{
      .namespace_                  = descriptor.namespace_,
      .name_                       = descriptor.name_,
      .version_                    = descriptor.contract_version_,
      .qualified_name_             = descriptor.qualified_name(),
      .input_schema_digest_        = descriptor.input_schema_digest_,
      .result_schema_digest_       = descriptor.result_schema_digest_,
      .result_nullable_            = descriptor.result_nullable_,
      .effect_                     = descriptor.effect_,
      .required_capabilities_json_ = capability_array(descriptor.required_capabilities_),
      .max_concurrent_attempts_    = descriptor.max_concurrent_attempts_,
  };
}

auto activity_descriptor::qualified_name() const -> std::string {
  return std::format("{}.{}@{}", namespace_, name_, contract_version_);
}

auto registry::register_extension(activity_descriptor descriptor, activity_factory factory, async::executor& executor)
    -> std::expected<void, error> {
  if (descriptor.namespace_.empty() || descriptor.name_.empty() || descriptor.contract_version_ == 0 ||
      descriptor.input_schema_digest_.empty() || descriptor.result_schema_digest_.empty()) {
    return std::unexpected(
        error(error_code::invalid_descriptor, "extension descriptor requires a namespace, name, version, and schema digests"));
  }
  if (descriptor.max_concurrent_attempts_ == 0) {
    return std::unexpected(error(error_code::invalid_descriptor, "extension descriptor requires a positive concurrency ceiling"));
  }
  if (!factory) {
    return std::unexpected(error(error_code::invalid_factory, "extension registration requires a per-attempt factory"));
  }

  const auto       qualified = descriptor.qualified_name();
  std::unique_lock lock(_mutex);
  const auto       found = _entries.find(qualified);
  if (found != _entries.end()) {
    if (found->second.descriptor_ == descriptor) {
      return std::unexpected(
          error(error_code::duplicate_descriptor, std::format("extension {} is already registered", qualified)));
    }
    return std::unexpected(error(error_code::incompatible_descriptor,
                                 std::format("extension {} is already registered with an inconsistent descriptor", qualified)));
  }
  _entries.emplace(qualified, entry{
                                  .descriptor_              = std::move(descriptor),
                                  .factory_                 = std::move(factory),
                                  .executor_                = std::addressof(executor),
                                  .authorized_capabilities_ = std::nullopt,
                                  .live_instances_          = std::make_shared<std::atomic_size_t>(0),
                              });
  return {};
}

auto registry::authorize(std::string_view qualified_name, std::vector<std::string> granted_capabilities)
    -> std::expected<void, error> {
  std::unique_lock lock(_mutex);
  const auto       found = _entries.find(std::string(qualified_name));
  if (found == _entries.end()) {
    return std::unexpected(error(error_code::unknown_extension, std::format("no extension is registered as {}", qualified_name)));
  }
  auto required = found->second.descriptor_.required_capabilities_;
  std::ranges::sort(required);
  auto granted = granted_capabilities;
  std::ranges::sort(granted);
  if (required != granted) {
    return std::unexpected(
        error(error_code::invalid_authorization,
              std::format("authorization for {} must grant exactly its required capabilities", qualified_name)));
  }
  found->second.authorized_capabilities_ = std::move(granted_capabilities);
  return {};
}

auto registry::find_descriptor(std::string_view qualified_name) const -> std::optional<activity_descriptor> {
  std::shared_lock lock(_mutex);
  const auto       found = _entries.find(std::string(qualified_name));
  if (found == _entries.end()) {
    return std::nullopt;
  }
  return found->second.descriptor_;
}

auto registry::is_authorized(std::string_view qualified_name) const -> bool {
  std::shared_lock lock(_mutex);
  const auto       found = _entries.find(std::string(qualified_name));
  return found != _entries.end() && found->second.authorized_capabilities_.has_value();
}

auto registry::size() const -> std::size_t {
  std::shared_lock lock(_mutex);
  return _entries.size();
}

auto registry::active_instances(std::string_view qualified_name) const -> std::size_t {
  std::shared_lock lock(_mutex);
  const auto       found = _entries.find(std::string(qualified_name));
  if (found == _entries.end()) {
    return 0;
  }
  return found->second.live_instances_->load(std::memory_order_acquire);
}

auto registry::contract(std::string_view qualified_name) const -> std::optional<store::activity_contract_identity> {
  std::shared_lock lock(_mutex);
  const auto       found = _entries.find(std::string(qualified_name));
  if (found == _entries.end()) {
    return std::nullopt;
  }
  return contract_identity(found->second.descriptor_);
}

auto registry::authorized_contracts() const -> std::vector<store::activity_contract_identity> {
  std::vector<store::activity_contract_identity> contracts;
  std::shared_lock                               lock(_mutex);
  for (const auto& [name, registered] : _entries) {
    if (registered.authorized_capabilities_) {
      contracts.push_back(contract_identity(registered.descriptor_));
    }
  }
  return contracts;
}

auto registry::diagnose(const store::activity_contract& recorded) const -> contract_diagnostic {
  contract_diagnostic finding{
      .contract_id_    = recorded.id_,
      .qualified_name_ = recorded.identity_.qualified_name_,
      .availability_   = contract_availability::available,
      .detail_         = {},
  };
  std::shared_lock lock(_mutex);
  const auto       found = _entries.find(recorded.identity_.qualified_name_);
  if (found == _entries.end()) {
    finding.availability_ = contract_availability::unregistered;
    finding.detail_       = std::format("no implementation is registered as {}", recorded.identity_.qualified_name_);
    return finding;
  }
  if (contract_identity(found->second.descriptor_) != recorded.identity_) {
    finding.availability_ = contract_availability::incompatible;
    finding.detail_       = std::format("registered {} froze a different schema, effect, capability, or concurrency contract",
                                        recorded.identity_.qualified_name_);
    return finding;
  }
  if (!found->second.authorized_capabilities_) {
    finding.availability_ = contract_availability::unauthorized;
    finding.detail_ = std::format("{} is registered but has no recorded capability grant", recorded.identity_.qualified_name_);
    return finding;
  }
  finding.detail_ =
      std::format("{} is registered, authorized, and matches the recorded contract", recorded.identity_.qualified_name_);
  return finding;
}

auto record_contracts(const registry& source, store::activity_repository& repository,
                      const std::function<std::string()>& identifiers, store::timestamp recorded_at)
    -> std::expected<std::vector<std::string>, store::error> {
  std::vector<std::string> recorded;
  for (auto& identity : source.authorized_contracts()) {
    auto row = repository.record_contract(store::record_activity_contract_request{
        .id_ = identifiers(), .identity_ = std::move(identity), .recorded_at_ = recorded_at});
    if (!row) {
      return std::unexpected(std::move(row.error()));
    }
    recorded.push_back(std::move(row->id_));
  }
  std::ranges::sort(recorded);
  return recorded;
}

auto missing_contracts(const registry& source, const store::activity_repository& repository,
                       const std::vector<std::string>& resolvable_contract_ids)
    -> std::expected<std::vector<contract_diagnostic>, store::error> {
  auto blocked = repository.unavailable_contracts(resolvable_contract_ids);
  if (!blocked) {
    return std::unexpected(std::move(blocked.error()));
  }
  std::vector<contract_diagnostic> findings;
  findings.reserve(blocked->size());
  for (const auto& entry : *blocked) {
    auto finding                = source.diagnose(entry.contract_);
    finding.blocked_activities_ = entry.blocked_activities_;
    finding.blocked_runs_       = entry.blocked_runs_;
    findings.push_back(std::move(finding));
  }
  return findings;
}

auto registry::adapt(std::string qualified_name) const -> std::expected<activity::activity_registration, error> {
  store::activity_effect            frozen_effect{};
  store::activity_contract_identity frozen_contract;
  {
    std::shared_lock lock(_mutex);
    const auto       found = _entries.find(qualified_name);
    if (found == _entries.end()) {
      return std::unexpected(
          error(error_code::unknown_extension, std::format("no extension is registered as {}", qualified_name)));
    }
    frozen_effect   = found->second.descriptor_.effect_;
    frozen_contract = contract_identity(found->second.descriptor_);
  }

  const registry*            self = this;
  activity::activity_handler handler =
      [self, qualified_name](activity::activity_context context) -> async::task<activity::execution_result> {
    activity_descriptor                     descriptor;
    activity_factory                        factory;
    async::executor*                        target_executor{};
    std::optional<std::vector<std::string>> authorized;
    std::shared_ptr<std::atomic_size_t>     live_instances;
    {
      std::shared_lock lock(self->_mutex);
      const auto       found = self->_entries.find(qualified_name);
      if (found == self->_entries.end()) {
        co_return refused("unknown_extension", "extension was unregistered after adaptation");
      }
      descriptor      = found->second.descriptor_;
      factory         = found->second.factory_;
      target_executor = found->second.executor_;
      authorized      = found->second.authorized_capabilities_;
      live_instances  = found->second.live_instances_;
    }

    if (!authorized) {
      co_return refused("unauthorized", std::format("extension {} is registered but not authorized", qualified_name));
    }
    if (context.claim_.activity_.effect_ != descriptor.effect_) {
      co_return refused("effect_mismatch", "scheduled effect class does not match the frozen extension descriptor");
    }
    auto requested = requested_capabilities(context.claim_.activity_.input_json_);
    if (!requested) {
      co_return refused("invalid_input", requested.error());
    }
    if (!is_subset(*requested, *authorized)) {
      co_return refused("capability_mismatch", "requested capabilities exceed the extension's authorized grant");
    }

    std::size_t observed = live_instances->load(std::memory_order_acquire);
    while (observed < descriptor.max_concurrent_attempts_) {
      if (live_instances->compare_exchange_weak(observed, observed + 1, std::memory_order_acq_rel)) {
        break;
      }
    }
    if (observed >= descriptor.max_concurrent_attempts_) {
      co_return capacity_exhausted();
    }
    struct instance_guard {
      std::shared_ptr<std::atomic_size_t> counter_;
      ~instance_guard() {
        counter_->fetch_sub(1, std::memory_order_acq_rel);
      }
    } release{live_instances};

    auto handler_instance = factory();
    if (!handler_instance) {
      co_return refused("invalid_factory", "extension factory produced no handler instance");
    }

    async::task_scope                         owned_work(*target_executor);
    std::optional<activity::execution_result> outcome;
    std::exception_ptr                        thrown;
    auto spawned = owned_work.spawn(run_handler_execution(*handler_instance, owned_work, context, outcome, thrown));
    if (!spawned) {
      co_return refused("scope_stopped", "extension executor scope refused the dispatched attempt");
    }
    while (owned_work.active() != 0) {
      co_await async::sleep_for(std::chrono::milliseconds::zero());
    }

    if (thrown) {
      try {
        std::rethrow_exception(thrown);
      } catch (const std::exception& failure) {
        co_return refused("handler_exception", failure.what());
      } catch (...) {
        co_return refused("handler_exception", "extension handler threw a non-standard exception");
      }
    }
    if (!outcome) {
      co_return refused("handler_exception", "extension handler completed without an outcome");
    }
    if (outcome->status_ == activity::execution_status::succeeded && !descriptor.result_nullable_) {
      const bool is_null = !outcome->result_json_ || *outcome->result_json_ == "null";
      if (is_null) {
        co_return refused("invalid_result", "null result is not valid for a non-nullable extension contract");
      }
    }
    co_return std::move(*outcome);
  };

  return activity::activity_registration{
      .activity_type_ = std::move(qualified_name),
      .effect_        = frozen_effect,
      .handler_       = std::move(handler),
      .contract_      = std::move(frozen_contract),
  };
}

} // namespace centurion::extension
