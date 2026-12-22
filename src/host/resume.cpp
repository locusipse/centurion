/// @file
/// @brief Resuming a run from an earlier run's calls.
module centurion.host.resume;

import std;
import centurion.capability;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.engine.log;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.capabilities.agent_contract;
import centurion.capabilities.agent_run;
import centurion.host.model_override;
import centurion.host.recording;
import centurion.host.start_choices;
import centurion.capabilities.telemetry;
import centurion.capabilities.turn_contract;
import centurion.capabilities.workspace_changes;
import centurion.capabilities.workspace_take;
import centurion.store;

namespace centurion::host::resume {
namespace {

namespace cap  = engine::capability;
namespace json = engine::json;
namespace st   = engine::store;

constexpr engine::log::logger resume_log{"centurion.resume"};

/// The capability of a take of an isolated call's kept work: it sets the root's shared worktree as a shared agent call does.
constexpr auto take_capability = std::string_view{"workspace.take"};

/// One step of a call's place in its run tree: a group's command key and the child's item key, or, last, the calling activity's
/// command key and the call's place in its attempt.
struct segment {
  std::string key_;
  std::string item_;
  bool        group_{false};
  auto        operator==(segment const&) const -> bool = default;
};
using position = std::vector<segment>;

/// Why a call was not answered from the earlier run, and in words.
struct miss {
  std::string reason_;
  std::string detail_;
};

/// A call of the earlier run that answers one of this run's.
struct hit {
  std::string                          source_run_;
  std::string                          source_activity_;
  std::string                          output_;
  std::optional<store::call_state_row> state_{};
  std::string                          kept_ref_{};   ///< An isolated call that kept its worktree: the ref in the earlier store.
  std::string                          kept_store_{}; ///< The earlier store that holds it.
};

auto string_at(json::value root, std::string_view key) -> std::optional<std::string> {
  auto found = root.at_key(key).and_then([](json::value const& each) { return each.get<std::string>(); });
  return found ? std::optional<std::string>{std::move(*found)} : std::nullopt;
}

/// A connection to the engine database with the repositories this wrapper reads.
struct view {
  st::database            database_;
  st::workflow_repository workflows_;
  st::activity_repository activities_;
  st::effect_repository   effects_;
  st::bundle_repository   bundles_;

  explicit view(st::database opened)
      : database_(std::move(opened)), workflows_(database_), activities_(database_), effects_(database_), bundles_(database_) {
  }
  view(view const&)                    = delete;
  auto operator=(view const&) -> view& = delete;
};

auto open_view(std::filesystem::path const& database) -> std::expected<std::unique_ptr<view>, std::string> {
  auto opened = st::database::open(st::options{.path_ = database, .create_ = false});
  if (!opened) {
    return std::unexpected(std::string{opened.error().message()});
  }
  return std::make_unique<view>(std::move(*opened));
}

template <typename T> auto text_of(std::expected<T, st::error> const& result) -> std::string {
  return std::string{result.error().message()};
}

/// The groups of the ancestor runs of @p run, outermost first, each with the item the child came from.
auto groups_of(view& v, std::string run) -> std::expected<position, std::string> {
  auto out = position{};
  while (true) {
    auto const found = v.workflows_.run(run);
    if (!found) {
      return std::unexpected(text_of(found));
    }
    if (!*found) {
      return std::unexpected("a run of the call's tree is not recorded");
    }
    auto const& parent = (*found)->parent_run_id_;
    auto const& group  = (*found)->parent_command_key_;
    if (!parent || !group) {
      break;
    }
    auto const items = v.workflows_.child_items(*parent, *group);
    if (!items) {
      return std::unexpected(text_of(items));
    }
    auto const item = std::ranges::find_if(*items, [&](st::child_item const& each) { return each.child_run_id_ == run; });
    if (item == items->end()) {
      return std::unexpected("a child run is in none of its parent's groups");
    }
    out.insert(out.begin(), segment{*group, item->item_key_, true});
    run = *parent;
  }
  return out;
}

/// The place of a call in its run tree: each group of an ancestor run with the item the child came from, then the activity's
/// command key and the call's place in its attempt.
auto position_of(view& v, cap::capability_context const& context) -> std::expected<position, std::string> {
  auto const activity = v.activities_.find(context.activity_id_);
  if (!activity) {
    return std::unexpected(text_of(activity));
  }
  if (!*activity) {
    return std::unexpected("the calling activity is not recorded");
  }
  auto out = groups_of(v, context.run_id_);
  if (out) {
    out->push_back(segment{(*activity)->command_key_, std::to_string(context.position_), false});
  }
  return out;
}

/// The run of the earlier run's tree that stands where the call's run does: walking down the groups of @p where.
auto source_run_of(view& v, std::string source_root, position const& where)
    -> std::expected<std::optional<std::string>, std::string> {
  auto run = std::move(source_root);
  for (std::size_t index = 0; index + 1 < where.size(); ++index) {
    auto const items = v.workflows_.child_items(run, where[index].key_);
    if (!items) {
      return std::unexpected(text_of(items));
    }
    auto const item =
        std::ranges::find_if(*items, [&](st::child_item const& each) { return each.item_key_ == where[index].item_; });
    if (item == items->end() || !item->child_run_id_) {
      return std::optional<std::string>{};
    }
    run = *item->child_run_id_;
  }
  return std::optional{std::move(run)};
}

/// Whether a miss at @p missed leaves the call at @p later free to be answered: only another item of the group the miss is in.
auto exempt(position const& missed, position const& later) -> bool {
  for (std::size_t index = 0; index < std::min(missed.size(), later.size()); ++index) {
    if (missed[index] == later[index]) {
      continue;
    }
    return missed[index].group_ && later[index].group_ && missed[index].key_ == later[index].key_;
  }
  return false;
}

auto ended(st::run_status status) -> bool {
  using enum st::run_status;
  return status == completed || status == failed || status == cancelled || status == nondeterministic;
}

/// What the calls of one run of the earlier tree are, by position within the run.
using run_calls = std::map<std::pair<std::string, std::uint64_t>, st::capability_call>;

/// Everything one resumed run needs of its earlier run, found once.
struct plan {
  std::mutex                         mutex_;
  std::string                        source_root_;
  std::optional<miss>                refused_;
  store::start_models                models_;
  store::start_models                source_models_;
  std::vector<store::call_state_row> states_;
  std::string                        base_;       ///< The commit the earlier run's worktree started from, if it recorded one.
  std::vector<position>              misses_;     ///< The places of the calls that ended the prefix, from the notes.
  bool                               set_{false}; ///< A reused call has set the worktree to a state in this process.
  /// The calls of the earlier run, as its run and calling activity, that this run answered: from the metrics rows.
  std::set<std::pair<std::string, std::string>>           reused_;
  std::map<std::pair<std::string, std::string>, position> state_places_; ///< Where the earlier states' calls stood.
  std::map<std::string, run_calls, std::less<>>           calls_;
  /// The places of the runs of the earlier tree that made a shared-worktree call (`agent.run` or `process.exec`), whatever its
  /// outcome; found once.
  std::optional<std::vector<position>> shared_callers_;
};

/// A place in the run tree as the text a miss note keeps: an array of `[key, item, group]`.
auto encode(position const& where) -> std::string {
  auto out = json::writer{};
  out.begin_array();
  for (auto const& each : where) {
    out.begin_array().value(std::string_view{each.key_}).value(std::string_view{each.item_}).value(each.group_).end_array();
  }
  out.end_array();
  return out.finish().value_or("");
}

auto decode(std::string_view text) -> std::optional<position> {
  auto const parsed = json::document::parse(text);
  if (!parsed) {
    return std::nullopt;
  }
  auto const items = parsed->root().get_array();
  if (!items) {
    return std::nullopt;
  }
  auto out = position{};
  for (auto const each : *items) {
    auto const fields = each.get_array();
    if (!fields || fields->size() != 3) {
      return std::nullopt;
    }
    auto at = std::array<json::value, 3>{};
    auto n  = std::size_t{};
    for (auto const field : *fields) {
      at[n++] = field;
    }
    auto const key   = at[0].get<std::string>();
    auto const item  = at[1].get<std::string>();
    auto const group = at[2].get<bool>();
    if (!key || !item || !group) {
      return std::nullopt;
    }
    out.push_back(segment{*key, *item, *group});
  }
  // An empty place is the place of a miss that could not be read: it exempts no call.
  return std::optional{std::move(out)};
}

auto owner_and_bundle(view& v, std::string const& root) -> std::expected<std::pair<std::string, std::string>, std::string> {
  auto const admission = v.bundles_.admission(root);
  if (!admission) {
    return std::unexpected(text_of(admission));
  }
  if (!*admission) {
    return std::pair<std::string, std::string>{};
  }
  auto const bundle = v.bundles_.find_by_id((*admission)->bundle_id_);
  if (!bundle) {
    return std::unexpected(text_of(bundle));
  }
  return std::pair{(*admission)->principal_, *bundle ? (*bundle)->identity_.name_ : std::string{}};
}

class resuming final : public centurion::capability::forwarding {
  std::shared_ptr<start_choices::reader>                    _choices;
  configuration                                             _settings;
  std::mutex                                                _mutex;
  std::map<std::string, std::shared_ptr<plan>, std::less<>> _plans;

  [[nodiscard]] auto name() const -> std::string const& {
    return inner()->descriptor().name_;
  }

  auto writer() const -> std::optional<store::database> {
    if (!_settings.store_file_) {
      return std::nullopt;
    }
    auto opened = store::open_writer(*_settings.store_file_, _settings.identity_);
    if (!opened) {
      resume_log.warn("the store could not be opened to record a resumed call",
                      {{"error_code", store::code_name(opened.error().code())},
                       engine::log::field::local("error", opened.error().message())});
      return std::nullopt;
    }
    return std::move(*opened);
  }

  void note(cap::capability_context const& context, std::string_view kind, std::string_view reason, std::string_view detail,
            std::string position = {}) const {
    if (auto out = writer()) {
      auto written = store::put_resume_note(*out, store::resume_note_row{.root_run_id_ = context.root_run_id_,
                                                                         .run_id_      = context.run_id_,
                                                                         .activity_id_ = context.activity_id_,
                                                                         .kind_        = std::string{kind},
                                                                         .reason_      = std::string{reason},
                                                                         .detail_      = std::string{detail},
                                                                         .position_    = std::move(position)});
      if (!written) {
        resume_log.warn("a resume note could not be recorded", {{"error_code", store::code_name(written.error().code())},
                                                                engine::log::field::local("error", written.error().message())});
      }
    }
  }

  /// The plan this process has made for a root run, if any.
  auto known_plan(std::string const& root) -> std::shared_ptr<plan> {
    auto const lock  = std::scoped_lock{_mutex};
    auto const found = _plans.find(root);
    return found == _plans.end() ? nullptr : found->second;
  }

  /// The plan for the call's root run: made on its first call.
  auto plan_of(view& v, cap::capability_context const& context, store::start_choices_row const& chosen)
      -> std::expected<std::shared_ptr<plan>, std::string> {
    {
      auto const lock = std::scoped_lock{_mutex};
      if (auto const found = _plans.find(context.root_run_id_); found != _plans.end()) {
        return found->second;
      }
    }
    auto made          = std::make_shared<plan>();
    made->source_root_ = *chosen.resume_run_id_;
    made->models_      = chosen.models_;
    made->refused_     = refusal_of(v, context, *made);
    if (!made->refused_) {
      auto const source = _choices->of_run(made->source_root_);
      if (!source) {
        // The earlier run's own models are applied to its input before the digests are compared: without them a changed model
        // could look unchanged.
        made->refused_ =
            miss{"source_unreadable", "the start choices of the run to resume from cannot be read: " + source.error()};
      } else if (*source) {
        made->source_models_ = (*source)->models_;
      }
    }
    if (!made->refused_ && _settings.store_file_) {
      if (auto opened = store::open_reader(*_settings.store_file_, _settings.identity_); opened && *opened) {
        if (auto rows = store::call_states((*opened)->connection_, made->source_root_)) {
          made->states_ = std::move(*rows);
          if (!made->states_.empty()) {
            made->base_ = made->states_.front().base_commit_;
          }
        }
        // A process that continues this run has none of the earlier decisions in memory: the calls it answered are in its
        // metrics, and the misses it recorded say where the first one was.
        if (auto answered = store::model_calls((*opened)->connection_, context.root_run_id_)) {
          for (auto const& each : *answered) {
            if (each.implementation_ == "reuse" && each.source_run_id_ && each.source_activity_id_) {
              made->reused_.emplace(*each.source_run_id_, *each.source_activity_id_);
            }
          }
        }
        // A take answered from the earlier run writes no metrics row, only the state it set: that row names the call.
        if (auto own = store::call_states((*opened)->connection_, context.root_run_id_)) {
          for (auto const& each : *own) {
            if (each.source_run_id_ && each.source_activity_id_) {
              made->reused_.emplace(*each.source_run_id_, *each.source_activity_id_);
            }
          }
        }
        if (auto notes = store::resume_notes((*opened)->connection_, context.root_run_id_)) {
          for (auto const& each : *notes) {
            if (each.kind_ == "miss" && each.reason_ != "after_earlier_miss") {
              if (auto where = decode(each.position_)) {
                made->misses_.push_back(std::move(*where));
              }
            }
          }
        }
      }
    }
    auto const lock = std::scoped_lock{_mutex};
    return _plans.emplace(context.root_run_id_, std::move(made)).first->second;
  }

  /// Why the earlier run cannot answer any call, or nothing when it can.
  static auto refusal_of(view& v, cap::capability_context const& context, plan const& made) -> std::optional<miss> {
    auto const source = v.workflows_.run(made.source_root_);
    if (!source) {
      return miss{"source_unreadable", text_of(source)};
    }
    if (!*source || (*source)->parent_run_id_) {
      return miss{"source_not_found", "the run to resume from is not a root run of this database"};
    }
    if (!ended((*source)->status_)) {
      return miss{"source_active", "the run to resume from has not ended"};
    }
    auto const mine   = owner_and_bundle(v, context.root_run_id_);
    auto const theirs = owner_and_bundle(v, made.source_root_);
    if (!mine || !theirs) {
      return miss{"source_unreadable", mine ? theirs.error() : mine.error()};
    }
    if (theirs->first != mine->first) {
      return miss{"source_other_owner", "the run to resume from was started by another principal"};
    }
    if (theirs->second.empty() || theirs->second != mine->second) {
      return miss{"source_other_bundle", "the run to resume from is a run of another bundle"};
    }
    return std::nullopt;
  }

  /// The calls of one run of the earlier tree, by position.
  static auto calls_of(view& v, plan& made, std::string const& run) -> std::expected<run_calls const*, std::string> {
    if (auto const found = made.calls_.find(run); found != made.calls_.end()) {
      return &found->second;
    }
    auto const rows = v.effects_.calls(run);
    if (!rows) {
      return std::unexpected(text_of(rows));
    }
    auto out     = run_calls{};
    auto command = std::map<std::string, std::string, std::less<>>{};
    for (auto const& row : *rows) {
      if ((row.capability_ != "agent.run" && row.capability_ != "turn.call" && row.capability_ != take_capability) ||
          row.state_ == st::call_state::memoized) {
        continue;
      }
      auto key = command.find(row.activity_id_);
      if (key == command.end()) {
        auto const activity = v.activities_.find(row.activity_id_);
        if (!activity) {
          return std::unexpected(text_of(activity));
        }
        if (!*activity) {
          continue;
        }
        key = command.emplace(row.activity_id_, (*activity)->command_key_).first;
      }
      out.insert_or_assign({key->second, row.position_}, row);
    }
    return &made.calls_.emplace(run, std::move(out)).first->second;
  }

  /// Where the call that left a state of the earlier run stood in the earlier run's tree: its groups, then its command key.
  static auto state_place_of(view& v, plan& made, store::call_state_row const& state) -> std::expected<position, std::string> {
    auto const key = std::pair{state.run_id_, state.activity_id_};
    if (auto const found = made.state_places_.find(key); found != made.state_places_.end()) {
      return found->second;
    }
    auto out = groups_of(v, state.run_id_);
    if (!out) {
      return out;
    }
    auto const activity = v.activities_.find(state.activity_id_);
    if (!activity) {
      return std::unexpected(text_of(activity));
    }
    if (!*activity) {
      return std::unexpected("a call of the earlier run is not recorded");
    }
    out->push_back(segment{(*activity)->command_key_, {}, false});
    return made.state_places_.emplace(key, std::move(*out)).first->second;
  }

  /// Whether a call is one the recorded input does not rule out from editing the root's shared worktree: an `agent.run` call
  /// without a worktree of its own (an input that was not kept could have been either), every `workspace.take` call, which
  /// merges into it, and every `process.exec` call, whose command runs in the root's worktree under a root-run grant and whose
  /// input does not say which grant it ran under.
  static auto shares_worktree(st::capability_call const& call) -> bool {
    if (call.state_ == st::call_state::memoized) {
      return false;
    }
    if (call.capability_ == "process.exec" || call.capability_ == take_capability) {
      return true;
    }
    if (call.capability_ != "agent.run") {
      return false;
    }
    if (!call.input_json_) {
      return true;
    }
    auto const input = json::document::parse(*call.input_json_);
    return !input || !input->root().at_key("isolation");
  }

  /// The places of the runs of the earlier tree that made a shared-worktree call (`agent.run` or
  /// `process.exec`), whatever its outcome: a call that
  /// failed, was cancelled or has no recorded state may still have edited the worktree that a later call's state holds.
  static auto shared_callers(view& v, plan& made) -> std::expected<std::vector<position> const*, std::string> {
    if (made.shared_callers_) {
      return &*made.shared_callers_;
    }
    auto out    = std::vector<position>{};
    auto before = std::optional<std::string>{};
    while (true) {
      auto const page = v.workflows_.runs_page(before ? std::optional<std::string_view>{*before} : std::nullopt, 1000);
      if (!page) {
        return std::unexpected(text_of(page));
      }
      for (auto const& each : *page) {
        if (each.root_run_id_ != made.source_root_) {
          continue;
        }
        auto const calls = v.effects_.calls(each.id_);
        if (!calls) {
          return std::unexpected(text_of(calls));
        }
        if (!std::ranges::any_of(*calls, shares_worktree)) {
          continue;
        }
        auto place = groups_of(v, each.id_);
        if (!place) {
          return std::unexpected(place.error());
        }
        out.push_back(std::move(*place));
      }
      if (page->size() < 1000) {
        break;
      }
      before = page->back().id_;
    }
    return &made.shared_callers_.emplace(std::move(out));
  }

  /// A miss when a state of the earlier run recorded before @p state has no call of this run that answered it, other than the
  /// calls of the group @p where is in; nothing when every one was answered.
  static auto skipped_before(view& v, plan& made, store::call_state_row const& state, position const& where)
      -> std::optional<miss> {
    for (auto const& earlier : made.states_) {
      if (earlier.sequence_ >= state.sequence_ || made.reused_.contains({earlier.run_id_, earlier.activity_id_})) {
        continue;
      }
      auto const place = state_place_of(v, made, earlier);
      if (!place) {
        return miss{"source_unreadable", place.error()};
      }
      if (!exempt(*place, where)) {
        return miss{"earlier_call_skipped",
                    "a call of the earlier run before this one was not made again, so its edits are not in this run"};
      }
    }
    return std::nullopt;
  }

  /// Whether the call at @p where can be answered from the earlier run, and with what; else why not.
  auto decide(view& v, plan& made, cap::capability_context const& context, position const& where, std::string const& digest,
              bool needs_state) -> std::variant<hit, miss> {
    if (made.refused_) {
      return *made.refused_;
    }
    if (std::ranges::any_of(made.misses_, [&](position const& missed) { return !exempt(missed, where); })) {
      return miss{"after_earlier_miss", "an earlier call of this run was not answered, so every later one runs"};
    }
    auto const run = source_run_of(v, made.source_root_, where);
    if (!run) {
      return miss{"source_unreadable", run.error()};
    }
    if (!*run) {
      return miss{"no_source_call", "the earlier run has no run at this place in its tree"};
    }
    auto const calls = calls_of(v, made, **run);
    if (!calls) {
      return miss{"source_unreadable", calls.error()};
    }
    auto const found = (*calls)->find({where.back().key_, context.position_});
    if (found == (*calls)->end()) {
      return miss{"no_source_call", "the earlier run made no call at this position"};
    }
    auto const& row = found->second;
    if (row.capability_ != name() || row.capability_version_ != inner()->descriptor().version_) {
      return miss{"no_source_call", "the earlier run's call at this position is another capability"};
    }
    if (row.state_ != st::call_state::finished) {
      return miss{"source_failed", "the earlier run's call at this position did not finish"};
    }
    if (row.capture_ != st::payload_capture::full || !row.input_json_ || !row.output_json_) {
      return miss{"source_payload_missing", "the earlier run's call at this position kept no full input and result"};
    }
    if (!row.output_is_value_) {
      return miss{"source_output_not_reusable", "the earlier run's result at this position is not the value its activity got"};
    }
    auto const output = json::document::parse(*row.output_json_);
    auto const taking = name() == take_capability;
    if (taking && output && string_at(output->root(), "outcome") == std::optional<std::string>{"unchanged"}) {
      // A take that changed nothing set no state: there is none to set here.
      return miss{"worktree_state_missing", "the earlier run's take changed nothing, so it left no worktree state to set"};
    }
    // A take's result is `taken` where an agent call's is `completed`.
    if (!output || string_at(output->root(), "outcome") != std::optional<std::string>{taking ? "taken" : "completed"}) {
      return miss{"source_not_completed", "the earlier run's call at this position did not complete"};
    }
    auto const source_input = json::document::parse(*row.input_json_);
    if (!source_input) {
      return miss{"input_changed", "the earlier run's input at this position cannot be read"};
    }
    auto const rewritten = model_override::apply(made.source_models_, source_input->root());
    auto const text      = json::minify(rewritten ? rewritten->root() : source_input->root());
    auto const earlier   = text ? recording::input_digest(*text) : std::unexpected(std::string{"unreadable"});
    if (!earlier || *earlier != digest) {
      return miss{"input_changed", "the call's input, model or schema differs from the earlier run's"};
    }
    auto reused = hit{.source_run_ = **run, .source_activity_ = row.activity_id_, .output_ = *row.output_json_};
    if (needs_state) {
      auto const state = std::ranges::find_if(made.states_, [&](store::call_state_row const& each) {
        return each.run_id_ == reused.source_run_ && each.activity_id_ == reused.source_activity_;
      });
      if (state == made.states_.end()) {
        return miss{"worktree_state_missing", "the earlier run recorded no worktree state after this call"};
      }
      // A shared-worktree call of another item of the call's parallel group may have edited the worktree that this call's state
      // holds, whether it completed, failed or was cancelled, and which of the group's calls this run reaches cannot be told when
      // this one is answered: the state would stand on those edits silently. The calls decide, not the states they left.
      auto const callers = shared_callers(v, made);
      if (!callers) {
        return miss{"source_unreadable", callers.error()};
      }
      if (std::ranges::any_of(**callers, [&](position const& caller) { return exempt(caller, where); })) {
        return miss{"group_sibling_state",
                    "a sibling in the same parallel group made a call in the shared worktree in the earlier run, which this run "
                    "may not make"};
      }
      // The state stands on every edit the earlier run made before it: a call of it that this run did not answer, outside the
      // call's own group, means those edits were not made here.
      if (auto skipped = skipped_before(v, made, *state, where)) {
        return *skipped;
      }
      reused.state_ = *state;
    } else if (name() == "agent.run") {
      // An isolated call that kept its worktree: its state commit is in the earlier run's store, and the resumed run's own store
      // takes a copy.
      auto const pointer_text = [&](std::string_view pointer) {
        return output->root().at_pointer(pointer).and_then([](json::value const& each) { return each.get<std::string>(); });
      };
      auto const kept =
          output->root().at_pointer("/workspace/kept").and_then([](json::value const& each) { return each.get<bool>(); });
      if (kept && *kept) {
        auto const ref  = pointer_text("/workspace/ref");
        auto const held = pointer_text("/workspace/store");
        if (ref && held) {
          reused.kept_ref_   = *ref;
          reused.kept_store_ = *held;
        }
      }
    }
    return reused;
  }

  void record_reuse(cap::capability_context const& context, std::string_view input_text, hit const& reused) const {
    auto out = writer();
    if (!out) {
      return;
    }
    auto const input  = json::document::parse(input_text);
    auto const output = json::document::parse(reused.output_);
    auto const text   = [](auto const& doc, std::string_view key) {
      return doc ? string_at(doc->root(), key) : std::optional<std::string>{};
    };
    auto row                = store::model_call_row{};
    row.run_id_             = context.root_run_id_;
    row.caller_run_id_      = context.run_id_;
    row.activity_id_        = context.activity_id_;
    row.attempt_id_         = context.attempt_id_;
    row.kind_               = name() == "agent.run" ? "agent" : "model";
    row.vendor_             = text(input, "vendor").value_or("claude");
    row.model_              = text(output, "model").value_or(text(input, "model").value_or("unknown"));
    row.outcome_            = "completed";
    row.cost_usd_           = 0.0;
    row.implementation_     = "reuse";
    row.source_run_id_      = reused.source_run_;
    row.source_activity_id_ = reused.source_activity_;
    if (auto put = store::put_model_call(*out, row); !put) {
      resume_log.warn("a reused call could not be recorded", {{"error_code", store::code_name(put.error().code())},
                                                              engine::log::field::local("error", put.error().message())});
    }
  }

  /// Who is calling, as the agent runner names it.
  static auto scope_of(cap::capability_context const& context) -> capabilities::agent_run::scope {
    return capabilities::agent_run::scope{.root_run_id_ = context.root_run_id_,
                                          .run_id_      = context.run_id_,
                                          .activity_id_ = context.activity_id_,
                                          .origin_      = "file",
                                          .deadline_ = context.deadline_.value_or(std::chrono::steady_clock::time_point::max()),
                                          .stop_     = context.cancellation_};
  }

  /// The row that says the resumed root's worktree stood in this state after the reused call, as a live call's row does.
  void record_call_state(cap::capability_context const& context, capabilities::agent_run::advanced const& set,
                         hit const& reused) const {
    auto out = writer();
    if (!out) {
      return;
    }
    auto const put = store::put_call_state(*out, store::call_state_row{.root_run_id_        = context.root_run_id_,
                                                                       .run_id_             = context.run_id_,
                                                                       .activity_id_        = context.activity_id_,
                                                                       .base_commit_        = set.base_commit_,
                                                                       .state_commit_       = set.state_commit_,
                                                                       .store_path_         = set.store_.string(),
                                                                       .sequence_           = set.sequence_,
                                                                       .recorded_at_ms_     = 0,
                                                                       .source_run_id_      = reused.source_run_,
                                                                       .source_activity_id_ = reused.source_activity_});
    if (!put) {
      resume_log.warn(
          "the state of a reused call could not be recorded",
          {{"error_code", store::code_name(put.error().code())}, engine::log::field::local("error", put.error().message())});
    }
  }

  /// The recorded result of a reused call with the worktree it names replaced by this run's: a shared call's `workspace.path` is
  /// the resumed root's worktree, and a kept isolated call's `workspace.store` is the resumed root's own store, which holds a
  /// copy.
  static auto rewritten_output(std::string_view output, std::optional<std::filesystem::path> const& worktree,
                               std::optional<std::filesystem::path> const& kept_store) -> std::string {
    auto const parsed = json::document::parse(output);
    if (!parsed || (!worktree && !kept_store)) {
      return std::string{output};
    }
    auto const root = parsed->root().get_object();
    if (!root) {
      return std::string{output};
    }
    auto out = json::writer{};
    out.begin_object();
    for (auto const member : *root) {
      auto const space = member.key_ == "workspace" ? member.value_.get_object() : std::expected<json::object, json::error>{};
      if (member.key_ != "workspace" || !space) {
        out.key(member.key_).value(member.value_);
        continue;
      }
      out.key(member.key_).begin_object();
      for (auto const inner : *space) {
        if (inner.key_ == "path" && worktree) {
          out.key("path").value(worktree->string());
        } else if (inner.key_ == "store" && kept_store) {
          out.key("store").value(kept_store->string());
        } else {
          out.key(inner.key_).value(inner.value_);
        }
      }
      out.end_object();
    }
    out.end_object();
    return out.finish().value_or(std::string{output});
  }

public:
  resuming(std::shared_ptr<centurion::capability::declared_capability> inner, std::shared_ptr<start_choices::reader> choices,
           configuration settings)
      : forwarding(std::move(inner)), _choices(std::move(choices)), _settings(std::move(settings)) {
  }

  auto call(cap::capability_context context, json::value input, json::value limits)
      -> engine::async::task<cap::call_outcome> override {
    // Admission as the capability declares it. A call the capability would refuse is never answered from the earlier run.
    if (!admission_policy().admits(context)) {
      co_return co_await inner()->call(std::move(context), input, limits);
    }
    auto const chosen = _choices->of_run(context.root_run_id_);
    if (!chosen) {
      co_return centurion::capability::refuse("start_choices_unavailable",
                                              "the choices of the run's start could not be read: " + chosen.error());
    }
    if (!*chosen || !(*chosen)->resume_run_id_) {
      co_return co_await inner()->call(std::move(context), input, limits);
    }
    // The call as it will be made: with the start's models, and checked against the grant first. A call the grant refuses is
    // the capability's to refuse, never answered from another run.
    auto const rewritten   = model_override::apply((*chosen)->models_, input);
    auto const effective   = json::minify(rewritten ? rewritten->root() : input);
    auto const limits_text = json::minify(limits);
    auto const agent       = name() == "agent.run";
    auto const taking      = name() == take_capability;
    auto       grant       = std::optional<capabilities::agent_contract::limits>{};
    auto       isolated    = false;
    auto       valid       = false;
    if (effective && limits_text) {
      if (agent) {
        if (auto const granted = capabilities::agent_contract::validate_limits(*limits_text)) {
          if (auto const call_input = capabilities::agent_contract::validate_input(*effective, *granted)) {
            valid    = true;
            grant    = *granted;
            isolated = call_input->isolation_;
          }
        }
      } else if (taking) {
        // A take is granted the repository its isolated call's worktree is cut from, and nothing else.
        if (auto const granted = capabilities::workspace_changes::validate_limits(*limits_text)) {
          if (capabilities::workspace_take::validate_input(*effective)) {
            valid              = true;
            grant              = capabilities::agent_contract::limits{};
            grant->repository_ = granted->repository_;
          }
        }
      } else if (auto const granted = capabilities::turn_contract::validate_limits(*limits_text)) {
        valid = capabilities::turn_contract::validate_input(*effective, *granted).has_value();
      }
    }
    auto const digest  = valid ? recording::input_digest(*effective) : std::unexpected(std::string{"invalid"});
    auto const engine  = open_view(_settings.engine_database_);
    auto const where   = engine ? position_of(**engine, context) : std::unexpected(engine.error());
    auto       decided = std::variant<hit, miss>{miss{"source_unreadable", where ? "" : where.error()}};
    auto       made    = std::shared_ptr<plan>{};
    if (engine && where) {
      if (auto prepared = plan_of(**engine, context, **chosen)) {
        made            = *prepared;
        auto const lock = std::scoped_lock{made->mutex_};
        if (!valid) {
          // The capability refuses this call; a script that catches the refusal and goes on must not have the calls after it
          // answered as if nothing had happened.
          decided = miss{"input_refused", "the call is refused by its grant or its input, so no earlier call answers it"};
        } else if (digest) {
          decided = decide(**engine, *made, context, *where, *digest, taking || (agent && !isolated));
        }
      }
    }
    // A miss ends the prefix: remembered here, and in a note that a process which continues the run reads. A miss whose place
    // could not be read is kept with an empty one, which no later call is exempt from.
    auto const miss_here = [&](miss const& why) {
      capabilities::telemetry::missed(context, why.reason_);
      auto text = std::string{};
      if (why.reason_ != "after_earlier_miss") {
        auto const held = made ? made : known_plan(context.root_run_id_);
        if (!held) {
          text = encode({});
        } else if (!held->refused_) {
          auto const lock = std::scoped_lock{held->mutex_};
          held->misses_.push_back(where && made ? *where : position{});
          text = encode(held->misses_.back());
        }
      }
      note(context, "miss", why.reason_, why.detail_, std::move(text));
    };

    auto const grouped = where && std::ranges::any_of(*where, [](segment const& each) { return each.group_; });
    if (auto const* reused = std::get_if<hit>(&decided)) {
      auto worktree = std::optional<std::filesystem::path>{};
      auto kept     = std::optional<std::filesystem::path>{};
      auto failure  = std::optional<miss>{};
      if ((agent || taking) && grant) {
        // The worktree is set to the state the reused call left, under the root's lock, before anything reads it. A hit that
        // cannot set it is a miss, so the call runs on the worktree as it is.
        // Reused calls of one group are answered at once, in any order, and a process that continues the run answers the rest:
        // the worktree takes the state the earlier run recorded last, whichever of them comes first. `advance` decides that under
        // the root's lock from what it has kept, and the lock here covers the decision and the setting.
        auto const lock   = std::scoped_lock{made->mutex_};
        auto       source = std::optional<capabilities::agent_run::source_state>{};
        if (reused->state_) {
          source = capabilities::agent_run::source_state{
              .store_           = reused->state_->store_path_,
              .state_ref_       = std::format("refs/centurion/states/{}", reused->state_->activity_id_),
              .state_commit_    = reused->state_->state_commit_,
              .source_sequence_ = reused->state_->sequence_};
        }
        if (!reused->kept_ref_.empty()) {
          source = capabilities::agent_run::source_state{.store_ = reused->kept_store_, .kept_ref_ = reused->kept_ref_};
        }
        auto const advanced = capabilities::agent_run::advance(scope_of(context), *grant, _settings.agent_, made->base_, source);
        if (!advanced) {
          using capabilities::agent_run::advance_failure;
          switch (advanced.error().kind_) {
          case advance_failure::base_missing:
            failure = miss{"resume_base_missing", advanced.error().detail_};
            break;
          case advance_failure::source_missing:
            failure = miss{"worktree_state_missing", advanced.error().detail_};
            break;
          case advance_failure::conflict:
            failure = miss{"worktree_state_conflict", advanced.error().detail_};
            break;
          case advance_failure::failed:
            co_return centurion::capability::refuse("resume_restore_failed", advanced.error().detail_);
          }
        } else {
          worktree = !isolated ? std::optional{advanced->worktree_} : std::nullopt;
          kept     = !reused->kept_ref_.empty() ? std::optional{advanced->store_} : std::nullopt;
          if (reused->state_) {
            record_call_state(context, *advanced, *reused);
            if (grouped && !made->misses_.empty()) {
              // A sibling of the same parallel group ran live while this call was answered.
              note(context, "mixed_state", "live_sibling",
                   "the worktree may hold the edits a sibling in the same parallel group made while this state was set");
            }
            made->set_ = true;
          }
        }
      }
      if (!failure) {
        {
          auto const lock = std::scoped_lock{made->mutex_};
          made->reused_.emplace(reused->source_run_, reused->source_activity_);
        }
        if (!taking) {
          // A take is no model call: the state it set, with the call that answered it, is its record.
          record_reuse(context, *effective, *reused);
        }
        capabilities::telemetry::reused(context, reused->source_run_);
        auto const text     = rewritten_output(reused->output_, worktree, kept);
        auto       value    = json::document::parse(text);
        auto       recorded = json::document::parse(text);
        if (value && recorded) {
          co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
        }
        co_return centurion::capability::refuse("resume_result_unreadable",
                                                "the earlier run's recorded result could not be read");
      }
      decided = *failure;
    }

    auto const& why = std::get<miss>(decided);
    miss_here(why);
    if ((agent || taking) && grant && made && !made->refused_ && !isolated) {
      {
        auto const lock = std::scoped_lock{made->mutex_};
        if (grouped && made->set_) {
          // A reused sibling of the same group has already set the worktree: this call's edits and its state are mixed.
          note(context, "mixed_state", "live_sibling",
               "the worktree already holds the state of a sibling in the same parallel group that was answered from the earlier "
               "run");
        }
      }
    }
    if ((agent || taking) && grant && made && !made->refused_) {
      // Whatever runs live starts from the earlier run's worktree base, even when nothing was answered.
      if (auto const ready =
              capabilities::agent_run::advance(scope_of(context), *grant, _settings.agent_, made->base_, std::nullopt);
          !ready) {
        if (ready.error().kind_ == capabilities::agent_run::advance_failure::failed) {
          co_return centurion::capability::refuse("resume_restore_failed", ready.error().detail_);
        }
      }
    }
    co_return co_await inner()->call(std::move(context), input, limits);
  }
};

} // namespace

auto install(engine::runtime::runtime_options& options, configuration settings) -> std::expected<void, std::string> {
  auto const source = start_choices::where{
      .engine_database_ = settings.engine_database_, .store_file_ = settings.store_file_, .identity_ = settings.identity_};
  auto const choices = std::make_shared<start_choices::reader>(source);
  for (auto& each : options.capabilities_) {
    auto const& name = each->descriptor().name_;
    if (name != "agent.run" && name != "turn.call" && name != take_capability) {
      continue;
    }
    // A capability that declares no admission is refused, not passed over.
    auto declared = capability::require_declared(each);
    if (!declared) {
      return std::unexpected(declared.error());
    }
    if (name == take_capability) {
      // A take names no model: it is wrapped for the run's earlier calls only.
      each = std::make_shared<resuming>(std::move(*declared), choices, settings);
      continue;
    }
    auto models = model_override::wrap_chosen(
        std::move(*declared),
        [choices](cap::capability_context const& context) -> std::expected<std::optional<store::start_models>, std::string> {
          auto const found = choices->of_run(context.root_run_id_);
          if (!found) {
            return std::unexpected(found.error());
          }
          if (!*found || (*found)->models_.empty()) {
            return std::optional<store::start_models>{};
          }
          return std::optional{(*found)->models_};
        });
    each = std::make_shared<resuming>(std::move(models), choices, settings);
  }
  return {};
}

} // namespace centurion::host::resume
