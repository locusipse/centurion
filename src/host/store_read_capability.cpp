/// @file
/// @brief The `store.read` capability.
module centurion.host.store_read_capability;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.store;
import centurion.host.store_capability;
import centurion.store;

namespace centurion::host::store_read_capability {
namespace {

namespace cap   = engine::capability;
namespace json  = engine::json;
namespace async = engine::async;
namespace st    = engine::store;
namespace sc    = store_capability;

constexpr auto pool_workers  = std::size_t{2};
constexpr auto pool_capacity = std::size_t{16};

constexpr auto input_schema = std::string_view{
    R"({"type":"object","required":["record","keys"],"additionalProperties":false,"properties":{"record":{"enum":["gate_answer","steering_note","model_calls"]},"keys":{"type":"array","minItems":1,"maxItems":32,"uniqueItems":true,"items":{"type":"string","minLength":1,"maxLength":192}}}})"};
constexpr auto result_schema = std::string_view{
    R"({"type":"object","required":["record","run_id","items","missing"],"additionalProperties":false,"properties":{"record":{"enum":["gate_answer","steering_note","model_calls"]},"run_id":{"type":"string"},"items":{"type":"array","items":{"type":"object","required":["key","sha256","value"],"additionalProperties":false,"properties":{"key":{"type":"string"},"sha256":{"type":"string","pattern":"^[0-9a-f]{64}$"},"value":{"type":"object"}}}},"missing":{"type":"array","items":{"type":"string"}}}})"};
constexpr auto limits_schema = std::string_view{
    R"({"type":"object","required":["records"],"additionalProperties":false,"properties":{"records":{"type":"array","minItems":1,"uniqueItems":true,"items":{"enum":["gate_answer","steering_note","model_calls"]}}}})"};

auto refuse(std::string code, std::string message, bool retryable = false) -> cap::call_outcome {
  return std::unexpected(
      cap::capability_failure{.code_ = std::move(code), .message_ = std::move(message), .retryable_ = retryable});
}

/// The rows a read found, in the order of the keys, and the keys it did not find.
struct found {
  std::string                                                                                    key_;
  std::variant<store::stored_gate_answer, store::stored_steering_note, store::model_call_totals> row_;
};

auto write_item(json::writer& out, found const& item) -> void {
  out.begin_object().key("key").value(std::string_view{item.key_});
  if (auto const* answer = std::get_if<store::stored_gate_answer>(&item.row_)) {
    out.key("sha256")
        .value(std::string_view{answer->sha256_})
        .key("value")
        .begin_object()
        .key("gate_key")
        .value(std::string_view{answer->gate_key_})
        .key("interaction_id")
        .value(std::string_view{answer->content_.interaction_id_})
        .key("decision")
        .value(std::string_view{answer->content_.decision_})
        .key("reason")
        .value(std::string_view{answer->content_.reason_})
        .key("by")
        .value(std::string_view{answer->content_.by_principal_})
        .key("answered_at_ms")
        .value(answer->answered_at_ms_)
        .end_object();
  } else if (auto const* totals = std::get_if<store::model_call_totals>(&item.row_)) {
    // A root run's calls summed: the real calls' count and cost, and the replayed calls apart (ADR-0126 section 2). The
    // digest is over the value, so a call that ended since gives a different one.
    auto value = json::writer{};
    value.begin_object()
        .key("calls")
        .value(totals->calls_)
        .key("replayed_calls")
        .value(totals->replayed_calls_)
        .key("cost_usd")
        .value(totals->cost_usd_)
        .key("unpriced_calls")
        .value(totals->unpriced_calls_)
        .end_object();
    auto const text = value.finish().value_or("{}");
    out.key("sha256").value(std::string_view{engine::crypto::sha256_hex(text)}).key("value");
    auto const parsed = json::document::parse(text);
    out.value(parsed->root());
  } else {
    auto const& note = std::get<store::stored_steering_note>(item.row_);
    out.key("sha256")
        .value(std::string_view{note.sha256_})
        .key("value")
        .begin_object()
        .key("note")
        .value(std::string_view{note.content_.note_})
        .key("by")
        .value(std::string_view{note.content_.by_principal_})
        .key("sent_at_ms")
        .value(note.sent_at_ms_)
        .end_object();
  }
  out.end_object();
}

auto result_document(sc::record_kind kind, std::string_view run_id, std::vector<found> const& items,
                     std::vector<std::string> const& missing) -> std::expected<json::document, std::string> {
  json::writer out;
  out.begin_object().key("record").value(sc::record_name(kind)).key("run_id").value(run_id).key("items").begin_array();
  for (auto const& item : items) {
    write_item(out, item);
  }
  out.end_array().key("missing").begin_array();
  for (auto const& key : missing) {
    out.value(std::string_view{key});
  }
  out.end_array().end_object();
  auto text = out.finish();
  if (!text) {
    return std::unexpected("the result could not be encoded");
  }
  auto document = json::document::parse(*text);
  if (!document) {
    return std::unexpected("the result could not be encoded");
  }
  return std::move(*document);
}

/// A gate answer's key split into its gate and its attempt.
struct answer_key {
  std::string_view gate_key_;
  std::string_view answer_id_;
};

auto split_answer_key(std::string_view key) -> std::optional<answer_key> {
  auto const slash = key.find('/');
  if (slash == std::string_view::npos || slash == 0 || slash + 1 == key.size()) {
    return std::nullopt;
  }
  auto const parts = answer_key{key.substr(0, slash), key.substr(slash + 1)};
  if (!store::validate_gate_key(parts.gate_key_) || parts.answer_id_.size() > 128) {
    return std::nullopt;
  }
  return parts;
}

class store_read_capability final : public cap::capability {
  cap::capability_descriptor                _descriptor{.name_                 = std::string{capability_name},
                                                        .version_              = 1,
                                                        .input_schema_digest_  = input_schema_sha256(),
                                                        .output_schema_digest_ = result_schema_sha256(),
                                                        .limits_schema_digest_ = limits_schema_sha256(),
                                                        .default_              = cap::call_default::run_again,
                                                        .implementation_       = std::string{implementation}};
  sc::options                               _settings;
  std::once_flag                            _started;
  std::unique_ptr<async::blocking_executor> _pool;

  // The pool is made on the first call, so a runtime that never reads holds no threads.
  auto pool() -> async::blocking_executor& {
    std::call_once(_started, [this] {
      _pool = std::make_unique<async::blocking_executor>(
          async::blocking_executor_config{.worker_count_ = pool_workers, .queue_capacity_ = pool_capacity});
    });
    return *_pool;
  }

  // One read on a connection of its own. A store that does not exist has nothing recorded: every key is missing.
  auto read(sc::record_kind kind, std::string_view root_run_id, std::string_view caller_run_id,
            std::vector<std::string> const& keys) -> cap::call_outcome {
    if (_settings.identity_.empty()) {
      return refuse("store_unavailable", "the host names no engine database for the store");
    }
    auto opened = store::open_reader(*_settings.file_, _settings.identity_);
    if (!opened) {
      return refuse("store_unavailable", std::string{opened.error().message()},
                    opened.error().code() != store::error_code::version_skew);
    }
    auto items   = std::vector<found>{};
    auto missing = std::vector<std::string>{};
    if (!*opened) {
      missing = keys;
    } else {
      // A command shows a warning and reads. A workflow acts on what it reads, so it does not read a store that belongs to
      // another engine database.
      if (!(*opened)->warning_.empty()) {
        return refuse("store_mismatch", (*opened)->warning_);
      }
      auto& connection = (*opened)->connection_;
      for (auto const& key : keys) {
        if (kind == sc::record_kind::model_calls) {
          // The one key is `total`: what the root's tree of calls came to so far.
          if (key != "total") {
            missing.push_back(key);
            continue;
          }
          auto rows = store::model_calls(connection, root_run_id);
          if (!rows) {
            return refuse("store_unavailable", std::string{rows.error().message()}, true);
          }
          items.push_back(found{.key_ = key, .row_ = store::summarize_model_calls(*rows).total_});
        } else if (kind == sc::record_kind::gate_answer) {
          // The key was checked before the read. The answer must belong to a gate the caller itself opened.
          auto const parts = *split_answer_key(key);
          auto       row   = store::get_gate_answer(connection, root_run_id, caller_run_id, parts.gate_key_, parts.answer_id_);
          if (!row) {
            return refuse("store_unavailable", std::string{row.error().message()}, true);
          }
          if (*row) {
            items.push_back(found{.key_ = key, .row_ = std::move(**row)});
          } else {
            missing.push_back(key);
          }
        } else {
          auto row = store::get_steering_note(connection, root_run_id, key);
          if (!row) {
            return refuse("store_unavailable", std::string{row.error().message()}, true);
          }
          // A note is for one run of the tree; another run's note is not found by this one.
          if (*row && (*row)->content_.target_run_id_ == caller_run_id) {
            items.push_back(found{.key_ = key, .row_ = std::move(**row)});
          } else {
            missing.push_back(key);
          }
        }
      }
    }
    auto value_doc    = result_document(kind, root_run_id, items, missing);
    auto recorded_doc = result_document(kind, root_run_id, items, missing);
    if (!value_doc || !recorded_doc) {
      return refuse("store_unavailable", "the store result could not be encoded");
    }
    return cap::capability_result{.value_ = std::move(*value_doc), .recorded_ = std::move(*recorded_doc)};
  }

public:
  explicit store_read_capability(sc::options settings) : _settings(std::move(settings)) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  auto call(cap::capability_context context, json::value input, json::value limits) -> async::task<cap::call_outcome> override {
    // Admission: an installed bundle only, for the run's code and for whoever fixed its grants, as store.put does.
    if (context.caller_.origin_ != st::workflow_origin::file || context.granted_by_.origin_ != st::workflow_origin::file) {
      co_return refuse("store_admission_refused", "only an installed bundle may read the store");
    }
    auto const limits_text = json::minify(limits);
    auto const granted     = limits_text
                                 ? validate_limits(*limits_text)
                                 : std::expected<sc::limits, std::string>{std::unexpected{std::string{"the grant is not valid"}}};
    if (!granted) {
      co_return refuse("store_admission_refused", "the store.read grant is not valid");
    }

    auto const object = input.get_object();
    if (!object || object->size() != 2) {
      co_return refuse("invalid_input", "the input must have exactly record and keys");
    }
    for (auto const member : *object) {
      if (member.key_ != "record" && member.key_ != "keys") {
        co_return refuse("invalid_input", "the input must have exactly record and keys");
      }
    }
    auto const name = input.at_key("record").and_then([](json::value const& v) { return v.get<std::string>(); });
    auto const list = input.at_key("keys").and_then([](json::value const& v) { return v.get_array(); });
    if (!name || !list) {
      co_return refuse("invalid_input", "record must be a string and keys a list of strings");
    }
    auto const kind = sc::record_kind_named(*name);
    if (!kind || !sc::workflow_reads(*kind)) {
      co_return refuse("invalid_input", "record is not a kind a workflow reads");
    }
    if (!std::ranges::contains(granted->records_, *kind)) {
      co_return refuse("record_not_granted", "the grant does not allow reading this kind of record");
    }
    if (list->size() < 1 || list->size() > max_keys) {
      co_return refuse("invalid_input", std::format("keys must be 1 to {} keys", max_keys));
    }
    auto keys = std::vector<std::string>{};
    for (auto const item : *list) {
      auto text = item.get<std::string>();
      if (!text || text->empty() || text->size() > max_key_bytes) {
        co_return refuse("invalid_input", std::format("each key must be a string of 1 to {} bytes", max_key_bytes));
      }
      if (std::ranges::contains(keys, *text)) {
        co_return refuse("invalid_input", "keys must not repeat");
      }
      if (*kind == sc::record_kind::gate_answer && !split_answer_key(*text)) {
        co_return refuse("invalid_input", "a gate answer key is the gate key, a slash and the answer id");
      }
      keys.push_back(std::move(*text));
    }
    if (!_settings.file_) {
      co_return refuse("store_unavailable", "no store is configured");
    }
    if (_settings.probe_) {
      _settings.probe_->reads_.fetch_add(1);
    }
    co_await async::resume_on(pool());
    co_return read(*kind, context.root_run_id_, context.run_id_, keys);
  }
};

} // namespace

/// @cond implementation
auto gate_answer_key(std::string_view gate_key, std::string_view answer_id) -> std::string {
  return std::format("{}/{}", gate_key, answer_id);
}

auto input_schema_json() -> std::string_view {
  return input_schema;
}
auto result_schema_json() -> std::string_view {
  return result_schema;
}
auto limits_schema_json() -> std::string_view {
  return limits_schema;
}
auto input_schema_sha256() -> std::string {
  return engine::crypto::sha256_hex(input_schema);
}
auto result_schema_sha256() -> std::string {
  return engine::crypto::sha256_hex(result_schema);
}
auto limits_schema_sha256() -> std::string {
  return engine::crypto::sha256_hex(limits_schema);
}

auto validate_limits(std::string_view limits_json) -> std::expected<store_capability::limits, std::string> {
  return sc::validate_limits_for(limits_json, sc::workflow_reads);
}

auto make(store_capability::options settings) -> std::shared_ptr<engine::capability::capability> {
  return std::make_shared<store_read_capability>(std::move(settings));
}
/// @endcond

} // namespace centurion::host::store_read_capability
