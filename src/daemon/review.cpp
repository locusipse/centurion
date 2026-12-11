/// @file
/// @brief The capability `spec.review` and the activity `centurion.review@1` (ADR-0102 section 4): a reviewer workflow sends
/// a batch, marks a version ready or answers a gate through the same handlers as `centuriond`'s write operations, as the
/// workflow actor its bundle maps to.
///
/// The actor is the calling run's bundle, from the capability call context (engine ADR-0036), never an input or a scope.
/// What the actor may do is the action grants a person gave it (ADR-0101 section 5), read from Centurion's store at each
/// call; the capability's own grant has no limits. The engine is reached as the principal that owns the calling run's root,
/// through the runtime `bind_review` bound, on that runtime's store executor, so the engine's ownership check applies.
module centurion.daemon;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.wire;
import centurion.host.telemetry;
import centurion.store;

namespace centurion::daemon {

namespace {

namespace cap   = engine::capability;
namespace json  = engine::json;
namespace async = engine::async;
namespace wire  = engine::wire;

// The closed contract of a call, its result and its grant. The digests name them in the capability's descriptor.
constexpr auto input_schema = std::string_view{
    R"({"oneOf":[{"op":"send","run_id":"string","conductor_run_id?":"string","blob":"string","comments":"array"},)"
    R"({"op":"ready","run_id":"string","conductor_run_id?":"string","blob":"string"},)"
    R"({"op":"answer","target":"string","gate?":"string","decision":"approve|reject","reason?":"string"}]})"};
constexpr auto result_schema =
    std::string_view{R"({"oneOf":["the operation's result object",{"error":"string","reason":"string","message":"string"}]})"};
constexpr auto limits_schema = std::string_view{R"({})"};

/// One op: the write operation it runs and the keys its input may hold besides `op`.
struct review_op {
  std::string_view                name_;
  std::string_view                operation_;
  std::array<std::string_view, 5> keys_;
};

constexpr auto ops = std::array<review_op, 3>{
    review_op{"send", spec_send_operation, {"run_id", "conductor_run_id", "blob", "comments", ""}},
    review_op{"ready", spec_ready_operation, {"run_id", "conductor_run_id", "blob", "", ""}},
    review_op{"answer", gate_answer_operation, {"target", "gate", "decision", "reason", ""}},
};

auto refuse(std::string code, std::string message, bool retryable = false) -> cap::call_outcome {
  return std::unexpected(
      cap::capability_failure{.code_ = std::move(code), .message_ = std::move(message), .retryable_ = retryable});
}

auto result_of(std::string const& text) -> cap::call_outcome {
  auto value    = json::document::parse(text);
  auto recorded = json::document::parse(text);
  if (!value || !recorded) {
    return refuse("review_result_refused", "the review result could not be encoded");
  }
  return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
}

/// A refusal the workflow reads: the protocol's code, `details.reason` when it has one, and the message.
auto error_result(wire::failure const& failure) -> cap::call_outcome {
  auto reason = std::string{};
  if (auto details = json::document::parse(failure.details_json_)) {
    reason = details->root().at_key("reason").and_then([](json::value item) { return item.get<std::string>(); }).value_or("");
  }
  auto out = json::writer{};
  out.begin_object()
      .key("error")
      .value(wire::to_string(failure.code_))
      .key("reason")
      .value(std::string_view{reason})
      .key("message")
      .value(std::string_view{failure.message_})
      .end_object();
  auto text = out.finish();
  if (!text) {
    return refuse("review_result_refused", "the review refusal could not be encoded");
  }
  return result_of(*text);
}

/// A checked call: the operation to run and its args, with the request key in place.
struct checked_call {
  std::string_view operation_;
  std::string      args_json_;
};

/// The call's input, closed per op, as the operation's args under @p request_key.
auto args_of(json::value input, std::string_view request_key) -> std::expected<checked_call, std::string> {
  auto members = input.get_object();
  if (!members) {
    return std::unexpected("the input is not an object");
  }
  auto const named = input.at_key("op").and_then([](json::value item) { return item.get<std::string>(); });
  if (!named) {
    return std::unexpected("op is required: send, ready or answer");
  }
  auto const op = std::ranges::find(ops, std::string_view{*named}, &review_op::name_);
  if (op == ops.end()) {
    return std::unexpected(std::format("op {:?} is not send, ready or answer", std::string_view{*named}.substr(0, 32)));
  }
  auto out = json::writer{};
  out.begin_object();
  for (auto const member : *members) {
    if (member.key_ == "op") {
      continue;
    }
    // The request key is the capability's, never the workflow's, and every other key is the op's own.
    if (member.key_.empty() || !std::ranges::contains(op->keys_, member.key_)) {
      return std::unexpected(std::format("op {} takes no input {:?}", op->name_, member.key_.substr(0, 64)));
    }
    out.key(member.key_).value(member.value_);
  }
  out.key("request_key").value(request_key).end_object();
  auto text = out.finish();
  if (!text) {
    return std::unexpected("the input could not be encoded");
  }
  return checked_call{.operation_ = op->operation_, .args_json_ = std::move(*text)};
}

/// Whether a grant's limits are none: absent, or an empty object.
auto no_limits(std::string_view limits_json) -> bool {
  if (limits_json.empty()) {
    return true;
  }
  auto document = json::document::parse(limits_json);
  if (!document) {
    return false;
  }
  auto members = document->root().get_object();
  return members && members->size() == 0;
}

class review_capability final : public cap::capability {
  cap::capability_descriptor             _descriptor{.name_                 = std::string{review_capability_name},
                                                     .version_              = 1,
                                                     .input_schema_digest_  = engine::crypto::sha256_hex(input_schema),
                                                     .output_schema_digest_ = engine::crypto::sha256_hex(result_schema),
                                                     .limits_schema_digest_ = engine::crypto::sha256_hex(limits_schema),
                                                     .default_              = cap::call_default::run_again,
                                                     .implementation_       = "real"};
  std::optional<std::filesystem::path>   _store_file;
  std::string                            _identity;
  std::atomic<engine::runtime::runtime*> _host{nullptr};

  // Runs the operation for the call on the bound runtime's store executor, where the engine's repositories are used.
  auto act(engine::runtime::runtime& host, cap::capability_context const& context, checked_call const& call)
      -> cap::call_outcome {
    // The engine is reached as the principal that owns the calling run's root (ADR-0102 section 4): its first owner.
    auto owners = host.workflows().run_principals(context.root_run_id_);
    if (!owners) {
      return refuse("review_unavailable", std::string{owners.error().message()}, true);
    }
    if (owners->empty()) {
      return refuse("review_unavailable", std::format("the calling run's root {} has no owner", context.root_run_id_));
    }
    if (!_store_file) {
      return refuse("review_unavailable", "no Centurion store is configured for this database");
    }
    auto opened = store::open_writer(*_store_file, _identity);
    if (!opened) {
      return refuse(opened.error().code() == store::error_code::store_mismatch ? "store_mismatch" : "review_unavailable",
                    std::string{opened.error().message()}, opened.error().code() != store::error_code::store_mismatch);
    }
    auto       on  = in_process_engine(host, owners->front());
    auto const who = write_caller{.principal_ = owners->front(), .bundle_ = context.caller_.name_};
    auto       ran = write_operation(*opened, who, *on, call.operation_, call.args_json_);
    if (!ran) {
      if (ran.error().code_ == wire::status::unavailable) {
        return refuse("review_unavailable", ran.error().message_, true);
      }
      return error_result(ran.error());
    }
    return result_of(*ran);
  }

public:
  review_capability(std::optional<std::filesystem::path> store_file, std::string identity)
      : _store_file(std::move(store_file)), _identity(std::move(identity)) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  /// Binds this capability to @p host; false when it is already bound, to this runtime or another.
  auto bind(engine::runtime::runtime& host) -> bool {
    auto* expected = static_cast<engine::runtime::runtime*>(nullptr);
    return _host.compare_exchange_strong(expected, &host);
  }

  /// Releases the binding to @p host, when it is the bound one.
  auto release(engine::runtime::runtime& host) -> void {
    auto* expected = &host;
    _host.compare_exchange_strong(expected, nullptr);
  }

  auto call(cap::capability_context context, json::value input, json::value limits) -> async::task<cap::call_outcome> override {
    // Admission (ADR-0101 section 3): a workflow actor is an installed bundle, and its grants were fixed by one. A script
    // run, or a run whose grants a script fixed, is no workflow actor.
    if (context.caller_.origin_ != engine::store::workflow_origin::file ||
        context.granted_by_.origin_ != engine::store::workflow_origin::file) {
      co_return refuse("review_admission_refused", "only an installed bundle acts as a reviewer workflow");
    }
    if (auto const text = json::minify(limits); !text || !no_limits(*text)) {
      co_return refuse("review_admission_refused", "the spec.review grant takes no limits");
    }
    // The request key is the activity's and the call's place in it, so a retried activity makes the same request and the
    // engine and the store replay it.
    auto const key =
        std::format("review-{}", engine::crypto::sha256_hex(std::format("{}\n{}", context.activity_id_, context.position_)));
    auto const call = args_of(input, key);
    if (!call) {
      co_return refuse("review_input_refused", call.error());
    }
    auto* host = _host.load();
    if (host == nullptr) {
      co_return refuse("review_unavailable",
                       "spec.review acts only in a process that serves the database and bound it, such as centuriond");
    }
    if (auto* on = host->store_executor(); on != nullptr) {
      co_await async::resume_on(*on);
    }
    co_return act(*host, context, *call);
  }
};

// The activity's code: one call of the capability. Its request key makes a repeat replay, so the default (run again) is safe.
constexpr auto review_source = std::string_view{R"lua(return capability.call("spec.review", input))lua"};

} // namespace

auto add_review(engine::extension::registry& registry, engine::runtime::runtime_options& options)
    -> std::expected<void, std::string> {
  auto const descriptor =
      engine::extension::activity_descriptor{.namespace_               = "centurion",
                                             .name_                    = "review",
                                             .contract_version_        = 1,
                                             .input_schema_digest_     = engine::crypto::sha256_hex(input_schema),
                                             .result_schema_digest_    = engine::crypto::sha256_hex(result_schema),
                                             .result_nullable_         = false,
                                             .effect_                  = engine::store::activity_effect::idempotent,
                                             .required_capabilities_   = {std::string{review_capability_name}},
                                             .max_concurrent_attempts_ = 2};
  if (auto registered = registry.register_lua_activity(
          descriptor,
          engine::extension::lua_activity_source{.surface_ = "lua-5.5-activity-v1", .source_ = std::string{review_source}});
      !registered) {
    return std::unexpected(std::string{registered.error().message()});
  }
  if (auto authorized = registry.authorize(descriptor.qualified_name(), {std::string{review_capability_name}}); !authorized) {
    return std::unexpected(std::string{authorized.error().message()});
  }
  // The store beside the database, as the host's capabilities name it (ADR-0093 section 3).
  auto const database = std::filesystem::path{options.database_.path_};
  options.capabilities_.push_back(
      std::make_shared<review_capability>(store::environment_location(database), store::identity_of(database)));
  // The grant takes no limits: what a reviewer workflow may do is its action grants in the store (ADR-0101 section 5),
  // never a run's grant, which whoever starts the run writes.
  options.grant_policy_ = [inner = std::move(options.grant_policy_)](
                              std::string_view                                 principal,
                              std::span<const engine::store::capability_grant> grants) -> std::expected<void, std::string> {
    for (auto const& grant : grants) {
      if (grant.capability_ == review_capability_name && !no_limits(grant.limits_json_)) {
        return std::unexpected("spec.review limits refused: the grant takes no limits");
      }
    }
    return inner ? inner(principal, grants) : std::expected<void, std::string>{};
  };
  return {};
}

auto bind_review(engine::runtime::runtime& host) -> std::expected<review_binding, std::string> {
  auto const found =
      std::dynamic_pointer_cast<review_capability>(host::telemetry::unwrap(host.capabilities().find(review_capability_name)));
  if (!found) {
    return review_binding{};
  }
  if (!found->bind(host)) {
    return std::unexpected("spec.review is already bound to a runtime");
  }
  return review_binding{[found, &host] { found->release(host); }};
}

} // namespace centurion::daemon
