/// @file
/// @brief The `store.document` capability: the spec version read, written to Centurion's store, and the stored batch read.
module centurion.host.spec_capability;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.log;
import centurion.engine.store;
import centurion.engine.telemetry;
import centurion.host.agent_run;
import centurion.host.spec_annotations;
import centurion.host.store_capability;
import centurion.host.workspace_changes;
import centurion.store;

namespace centurion::host::spec_capability {
namespace {

namespace cap    = engine::capability;
namespace json   = engine::json;
namespace async  = engine::async;
namespace st     = engine::store;
namespace policy = spec_annotations;

constexpr engine::log::logger spec_log{"centurion.spec"};
namespace store = centurion::store;

constexpr auto pool_workers  = std::size_t{2};
constexpr auto pool_capacity = std::size_t{16};

auto refuse(std::string code, std::string message) -> cap::call_outcome {
  return std::unexpected(cap::capability_failure{.code_ = std::move(code), .message_ = std::move(message), .retryable_ = false});
}

// What a call returns: the result text as the call's value and as what the effect log records. A by-product: the store is the
// record, and nothing reads the effect log for it.
auto result_of(std::string const& text) -> cap::call_outcome {
  auto value    = json::document::parse(text);
  auto recorded = json::document::parse(text);
  if (!value || !recorded) {
    return refuse("spec_result_refused", "the spec result could not be encoded");
  }
  return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
}

class spec_annotations_capability final : public cap::capability {
  cap::capability_descriptor                _descriptor{.name_                 = std::string{policy::capability_name},
                                                        .version_              = 1,
                                                        .input_schema_digest_  = policy::input_schema_sha256(),
                                                        .output_schema_digest_ = policy::result_schema_sha256(),
                                                        .limits_schema_digest_ = policy::limits_schema_sha256(),
                                                        .default_              = cap::call_default::run_again,
                                                        .implementation_       = std::string{policy::implementation}};
  agent_run::options                        _settings;
  store_capability::options                 _store;
  std::once_flag                            _started;
  std::unique_ptr<async::blocking_executor> _pool;

  // The pool is made on the first call, so a runtime that never reads a spec holds no threads.
  auto pool() -> async::blocking_executor& {
    std::call_once(_started, [this] {
      _pool = std::make_unique<async::blocking_executor>(
          async::blocking_executor_config{.worker_count_ = pool_workers, .queue_capacity_ = pool_capacity});
    });
    return *_pool;
  }

  // The version is written on a connection of its own: open (creating and migrating), write the version and its answers in one
  // transaction, commit, close. `store_unavailable` and `record_conflict` are results; an `answered` the store refuses (the batch
  // is not this conductor's, or the answers are not one for each comment) is an input outside the contract.
  //
  // The writer names itself (ADR-0102 section 5): when the calling run's bundle maps to a workflow actor (the conductor's,
  // `centurion-delivery-conductor`, is created by migration 0009), the version is written with an action record that names
  // that actor under `revise_loop`, in state `recorded`; the loop's answers are part of the version, so the record names
  // their actor too. A bundle no actor maps from writes the version without one.
  auto write_version(std::string_view root_run_id, std::string_view conductor_run_id, std::string_view bundle,
                     policy::call const& input, policy::spec_text const& file) -> cap::call_outcome {
    if (_store.identity_.empty()) {
      return result_of(policy::error_json("store_unavailable"));
    }
    // The host is the one writer that always migrates (ADR-0094 section 0). A store that belongs to another engine database
    // is never written: the call fails `store_mismatch` and the run ends.
    auto opened = store::open_writer(*_store.file_, _store.identity_);
    if (!opened) {
      if (opened.error().code() == store::error_code::store_mismatch) {
        return refuse("store_mismatch", std::string{opened.error().message()});
      }
      return result_of(policy::error_json("store_unavailable"));
    }
    auto const record   = store::spec_version_record{.path_       = file.path_,
                                                     .blob_       = file.blob_,
                                                     .bytes_      = static_cast<std::int64_t>(file.text_.size()),
                                                     .line_count_ = static_cast<std::int64_t>(file.lines_),
                                                     .text_       = file.text_};
    auto       answered = std::optional<store::spec_answered>{};
    if (input.answered_) {
      answered = store::spec_answered{.batch_id_ = input.answered_->batch_id_, .answers_ = {}};
      for (auto const& each : input.answered_->answers_) {
        answered->answers_.push_back(store::spec_answer{.comment_id_ = each.id_, .verdict_ = each.verdict_, .text_ = each.text_});
      }
    }
    if (_store.probe_) {
      _store.probe_->puts_.fetch_add(1);
    }
    auto writer = store::actor_for_bundle(*opened, bundle);
    if (!writer) {
      return result_of(policy::error_json("store_unavailable"));
    }
    auto put = *writer ? store::put_spec_version(*opened, root_run_id, conductor_run_id, input.revision_, record, answered,
                                                 store::action_attempt{.actor_id_    = (**writer).actor_id_,
                                                                       .action_      = "revise_loop",
                                                                       .principal_   = std::nullopt,
                                                                       .request_key_ = std::nullopt})
                       : store::put_spec_version(*opened, root_run_id, conductor_run_id, input.revision_, record, answered);
    if (!put) {
      switch (put.error().code()) {
      case store::error_code::record_conflict:
        return result_of(policy::error_json("record_conflict"));
      case store::error_code::invalid_input:
        return refuse("spec_input_refused", std::string{put.error().message()});
      default:
        return result_of(policy::error_json("store_unavailable"));
      }
    }
    if (answered) {
      // ADR-0105 section 5: a spec batch answered, with ids and a count only; the answers' text stays in the store.
      spec_log.in(engine::telemetry::run_trace(root_run_id, conductor_run_id))
          .info("spec batch answered", {{"run_id", conductor_run_id},
                                        {"root_run_id", root_run_id},
                                        {"batch_id", answered->batch_id_},
                                        {"answers", answered->answers_.size()},
                                        {"revision", input.revision_}});
    }
    if (_store.probe_) {
      auto expected = _store.probe_->fail_after_commit_.load();
      while (expected > 0 && !_store.probe_->fail_after_commit_.compare_exchange_weak(expected, expected - 1)) {
      }
      if (expected > 0) {
        return std::unexpected(
            cap::capability_failure{.code_      = "store_unavailable",
                                    .message_   = "the spec write was committed and the call failed after it (test seam)",
                                    .retryable_ = true});
      }
    }
    return result_of(policy::version_json(root_run_id, input.revision_, file, put->created_));
  }

  // The stored batch of this root run and conductor, as the canonical text it was written in. A batch the store does not hold,
  // or whose rows no longer match their canonical form, is `batch_missing`.
  auto read_batch(std::string_view root_run_id, std::string_view conductor_run_id, std::string_view id) -> cap::call_outcome {
    if (_store.identity_.empty()) {
      return result_of(policy::error_json("store_unavailable"));
    }
    auto opened = store::open_reader(*_store.file_, _store.identity_);
    if (!opened) {
      return result_of(policy::error_json("store_unavailable"));
    }
    if (!*opened) {
      return result_of(policy::error_json("batch_missing"));
    }
    // A batch is read only from the store of the engine database this host serves.
    if (!(*opened)->warning_.empty()) {
      return refuse("store_mismatch", (*opened)->warning_);
    }
    auto found = store::get_spec_batch((*opened)->connection_, root_run_id, conductor_run_id, id);
    if (!found || !*found) {
      return result_of(policy::error_json("batch_missing"));
    }
    // The binding to the gate is built from the call: the conductor is the run that opened the gate the batch answers, so the
    // run id of the call is the batch's `gate_run_id`, and a row that names another run's gate is not this caller's batch. The
    // caller compares the gate's key (`answer.key`, which `wf.gate` returns).
    if ((*found)->content_.gate_run_id_ != conductor_run_id) {
      return result_of(policy::error_json("batch_missing"));
    }
    return result_of((*found)->canonical_);
  }

public:
  spec_annotations_capability(agent_run::options settings, store_capability::options store)
      : _settings(std::move(settings)), _store(std::move(store)) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  auto call(cap::capability_context context, json::value input, json::value limits) -> async::task<cap::call_outcome> override {
    // Admission: the same allowlist as agent.run, for the run's code and for whoever fixed its grants.
    if (context.caller_.origin_ != st::workflow_origin::file || context.granted_by_.origin_ != st::workflow_origin::file) {
      co_return refuse("spec_admission_refused", "only an installed bundle may read a spec");
    }
    auto const limits_text = json::minify(limits);
    auto const granted     = limits_text ? policy::validate_limits(*limits_text)
                                         : std::expected<policy::limits, std::string>{std::unexpected("the grant is not valid")};
    if (!granted) {
      co_return refuse("spec_admission_refused", "the store.document grant is not valid");
    }
    auto const input_text = json::minify(input);
    auto const checked    = input_text ? policy::validate_input(*input_text)
                                       : std::expected<policy::call, std::string>{std::unexpected("the input is not valid JSON")};
    if (!checked) {
      co_return refuse("spec_input_refused", checked.error());
    }

    if (checked->operation_ == policy::operation::batch) {
      if (!_store.file_) {
        co_return result_of(policy::error_json("store_unavailable"));
      }
      co_await async::resume_on(pool());
      co_return read_batch(context.root_run_id_, context.run_id_, checked->batch_id_);
    }

    auto const worktree = agent_run::worktree_path(context.root_run_id_, _settings);
    if (!worktree) {
      co_return result_of(policy::error_json("no_worktree"));
    }
    co_await async::resume_on(pool());
    auto const file = policy::read(
        workspace_changes::request{.worktree_   = *worktree,
                                   .repository_ = granted->repository_,
                                   .git_        = _settings.git_,
                                   .stop_       = context.cancellation_,
                                   .deadline_   = context.deadline_.value_or(std::chrono::steady_clock::time_point::max())},
        *checked);
    if (!file) {
      co_return result_of(policy::error_json(file.error()));
    }
    // The result must fit before anything is written: a version whose result is too large to return is not recorded, so a
    // later revision cannot meet a record the workflow never saw.
    if (policy::version_json(context.root_run_id_, checked->revision_, *file, false) == policy::error_json("spec_too_large")) {
      co_return result_of(policy::error_json("spec_too_large"));
    }
    if (!_store.file_) {
      co_return result_of(policy::error_json("store_unavailable"));
    }
    co_return write_version(context.root_run_id_, context.run_id_, context.caller_.name_, *checked, *file);
  }
};

} // namespace

/// @cond implementation
auto make(agent_run::options settings, store_capability::options store) -> std::shared_ptr<engine::capability::capability> {
  return std::make_shared<spec_annotations_capability>(std::move(settings), std::move(store));
}
/// @endcond

} // namespace centurion::host::spec_capability
