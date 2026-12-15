/// @file
/// @brief The `turn.call` capability (ADR-0110, ADR-0112).
module centurion.host.turn_capability;

import std;
import centurion.engine.async;
import centurion.engine.capability;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.log;
import centurion.engine.store;
import centurion.host.agent_contract;
import centurion.host.agent_run;
import centurion.host.anthropic_turn;
import centurion.host.https;
import centurion.host.model_call_record;
import centurion.host.session_stdout;
import centurion.host.store_capability;
import centurion.host.turn_contract;
import centurion.store;

namespace centurion::host::turn_capability {
namespace {

namespace cap   = engine::capability;
namespace json  = engine::json;
namespace async = engine::async;
namespace st    = engine::store;
namespace turn  = turn_contract;

constexpr auto                pool_workers = std::size_t{4};
constexpr engine::log::logger turn_log{"centurion.turn"};
constexpr auto                pool_capacity = std::size_t{16};

auto digest(std::string_view text) -> std::string {
  return engine::crypto::sha256_hex(text);
}

// The progress row of one running anthropic turn (ADR-0116 section 10). Writes are posted to the turn pool from the HTTPS
// driver's thread; the end of the turn deletes the row under the same lock, so a write that runs late finds it ended.
struct progress_row {
  std::mutex                                mutex_;
  bool                                      ended_{};
  bool                                      written_{};
  std::optional<centurion::store::database> store_;
  centurion::store::turn_progress_row       row_;
};

/// The most bytes of a tool's name in the progress row.
constexpr std::size_t max_tool_name_bytes = 64;

/// Copies what a CLI turn's stream shows into its progress row (ADR-0123 section 4): the text with any NUL made a space,
/// each tool use with its target, and the usage so far.
auto tool_name(std::string_view tool) -> std::string {
  return tool.size() <= max_tool_name_bytes && !tool.empty() && !tool.contains('\0') ? std::string{tool} : std::string{"unknown"};
}

/// A reply in the turn's shape (ADR-0110: an object with `answer` and `tool_calls`): its answer as text, a string as it is
/// and anything else but null as its JSON, and each tool call as a tool use asked for.
struct turn_reply {
  std::string                                       answer_;
  std::vector<centurion::store::turn_progress_tool> calls_;
  bool                                              truncated_{false};
};

auto reply_of(std::string_view text, std::size_t room) -> std::optional<turn_reply> {
  auto const parsed = json::document::parse(text);
  if (!parsed || parsed->root().type() != json::value_type::object) {
    return std::nullopt;
  }
  auto const answer = parsed->root().at_key("answer");
  auto const calls  = parsed->root().at_key("tool_calls");
  if (!answer || !calls) {
    return std::nullopt;
  }
  auto out = turn_reply{};
  if (auto const words = answer->get<std::string_view>()) {
    out.answer_ = std::string{*words};
  } else if (answer->type() != json::value_type::null) {
    out.answer_ = json::minify(*answer).value_or("");
  }
  if (auto const list = calls->get_array()) {
    for (auto const call : *list) {
      if (out.calls_.size() == room) {
        out.truncated_ = true;
        break;
      }
      auto const name   = call.at_key("name").and_then([](json::value v) { return v.get<std::string_view>(); });
      auto const input  = call.at_key("input");
      auto const tool   = std::string{name.value_or("unknown")};
      auto const fields = input ? session_stdout::tool_fields_of(*input) : session_stdout::claude_tool_fields{};
      out.calls_.push_back(centurion::store::turn_progress_tool{
          .tool_ = tool_name(tool), .target_ = agent_contract::live_target(tool, fields, std::nullopt), .status_ = "asked"});
    }
  }
  return out;
}

auto show(session_stdout::live_progress const& now, centurion::store::turn_progress_row& row) -> void {
  // The text so far, then the reply: what a reply in the turn's shape answers and asks for, else the reply as it came,
  // else the part of it written so far (ADR-0123 section 4).
  row.text_       = now.text_;
  auto const then = [&](std::string_view more) {
    if (!more.empty()) {
      session_stdout::keep_tail(row.text_, row.text_.empty() ? std::string_view{} : "\n\n");
      session_stdout::keep_tail(row.text_, more);
    }
  };
  row.tools_.clear();
  for (auto const& use : now.tools_) {
    row.tools_.push_back(
        centurion::store::turn_progress_tool{.tool_   = tool_name(use.tool_),
                                             .target_ = agent_contract::live_target(use.tool_, use.fields_, use.program_),
                                             .status_ = use.status_});
  }
  row.tools_truncated_ = now.tools_truncated_;
  auto reply = now.reply_.empty() ? std::nullopt : reply_of(now.reply_, centurion::store::max_turn_tools - row.tools_.size());
  if (reply) {
    then(reply->answer_);
    std::ranges::move(reply->calls_, std::back_inserter(row.tools_));
    row.tools_truncated_ = row.tools_truncated_ || reply->truncated_;
  } else {
    then(now.reply_.empty() ? now.reply_partial_ : now.reply_);
  }
  std::ranges::replace(row.text_, '\0', ' ');
  row.output_tokens_      = now.usage_.output_tokens_.value_or(0);
  row.input_tokens_       = now.usage_.input_tokens_;
  row.cache_read_tokens_  = now.usage_.cache_read_tokens_;
  row.cache_write_tokens_ = now.usage_.cache_write_tokens_;
}

auto elapsed_ms(std::chrono::steady_clock::time_point since) -> std::uint64_t {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count());
}

auto refuse(std::string code, std::string message) -> cap::call_outcome {
  return std::unexpected(cap::capability_failure{.code_ = std::move(code), .message_ = std::move(message), .retryable_ = false});
}

class turn_capability final : public cap::capability {
  cap::capability_descriptor                _descriptor{.name_                 = std::string{turn::capability_name},
                                                        .version_              = 1,
                                                        .input_schema_digest_  = digest(turn::input_schema_json()),
                                                        .output_schema_digest_ = digest(turn::result_schema_json()),
                                                        .limits_schema_digest_ = digest(turn::limits_schema_json()),
                                                        .default_              = cap::call_default::once,
                                                        .implementation_       = std::string{turn::implementation}};
  agent_run::options                        _settings;
  store_capability::options                 _store;
  anthropic_turn::settings                  _anthropic;
  std::once_flag                            _started;
  std::unique_ptr<async::blocking_executor> _pool;

  // The pool is made on the first call, so a runtime that never calls the agent holds no threads.
  auto pool() -> async::blocking_executor& {
    std::call_once(_started, [this] {
      _pool = std::make_unique<async::blocking_executor>(
          async::blocking_executor_config{.worker_count_ = pool_workers, .queue_capacity_ = pool_capacity});
    });
    return *_pool;
  }

public:
  turn_capability(agent_run::options settings, store_capability::options store, anthropic_turn::settings anthropic)
      : _settings(std::move(settings)), _store(std::move(store)), _anthropic(std::move(anthropic)) {
  }

  /// Opens the store for a Codex call, or nothing when the host has none.
  auto open_store() const -> std::expected<std::optional<centurion::store::database>, std::string> {
    if (!_store.file_ || _store.identity_.empty()) {
      return std::optional<centurion::store::database>{};
    }
    auto opened = centurion::store::open_writer(*_store.file_, _store.identity_);
    if (!opened) {
      return std::unexpected(std::string{opened.error().message()});
    }
    return std::optional<centurion::store::database>{std::move(*opened)};
  }

  // An anthropic turn (ADR-0116): a coroutine that awaits its transfer on the HTTPS driver and holds no worker of the pool
  // while it waits; only the progress row's writes run on the pool.
  auto call_anthropic(cap::capability_context context, turn::input call) -> async::task<cap::call_outcome> {
    auto const began        = std::chrono::steady_clock::now();
    auto const vendor_model = std::pair{call.vendor_, call.model_};
    auto const own_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{call.deadline_ms_};
    auto const deadline     = std::min(own_deadline, context.deadline_.value_or(std::chrono::steady_clock::time_point::max()));
    auto       progress     = std::make_shared<progress_row>();
    progress->row_          = centurion::store::turn_progress_row{.run_id_           = context.root_run_id_,
                                                                  .caller_run_id_    = context.run_id_,
                                                                  .activity_id_      = context.activity_id_,
                                                                  .attempt_id_       = context.attempt_id_,
                                                                  .model_            = call.model_,
                                                                  .output_tokens_    = 0,
                                                                  .block_type_       = {},
                                                                  .started_at_ms_    = 0,
                                                                  .last_event_at_ms_ = 0};
    auto const record       = [this, progress](anthropic_turn::progress const& now) {
      // Best effort: a full pool drops this write, and the next one a second later carries the same row.
      (void)pool().try_post([this, progress, now] {
        auto const lock = std::scoped_lock{progress->mutex_};
        if (progress->ended_) {
          return;
        }
        if (!progress->store_) {
          auto opened = open_store();
          if (!opened || !*opened) {
            progress->ended_ = true;
            return;
          }
          progress->store_ = std::move(**opened);
        }
        auto const at = std::chrono::duration_cast<std::chrono::milliseconds>(now.last_event_.time_since_epoch()).count();
        show(now.live_, progress->row_);
        progress->row_.output_tokens_    = now.output_tokens_;
        progress->row_.block_type_       = now.block_type_;
        progress->row_.last_event_at_ms_ = at;
        if (!progress->written_) {
          progress->row_.started_at_ms_ = at;
        }
        if (centurion::store::put_turn_progress(*progress->store_, progress->row_)) {
          progress->written_ = true;
        } else {
          turn_log.warn("turn progress not recorded", {{"run_id", progress->row_.run_id_}});
        }
      });
    };
    auto text = co_await anthropic_turn::run(
        std::move(call), _anthropic, https::shared_driver(),
        anthropic_turn::turn_facts{.deadline_ = deadline, .call_id_ = digest(context.activity_id_).substr(0, 12)}, record);
    co_await async::resume_on(pool());
    {
      auto const lock  = std::scoped_lock{progress->mutex_};
      progress->ended_ = true;
      if (progress->written_ && progress->store_) {
        auto const key = centurion::store::turn_progress_key{.run_id_        = progress->row_.run_id_,
                                                             .caller_run_id_ = progress->row_.caller_run_id_,
                                                             .activity_id_   = progress->row_.activity_id_,
                                                             .attempt_id_    = progress->row_.attempt_id_};
        if (!centurion::store::end_turn_progress(*progress->store_, key)) {
          turn_log.warn("turn progress not removed", {{"run_id", progress->row_.run_id_}});
        }
      }
    }
    // The finished turn's metrics row (ADR-0126): one per attempt, whatever the outcome.
    if (auto const row = model_call_record::of_turn(context, vendor_model.first, vendor_model.second, text, elapsed_ms(began))) {
      model_call_record::record(_store, *row);
    }
    auto value    = json::document::parse(text);
    auto recorded = json::document::parse(text);
    if (!value || !recorded) {
      co_return refuse("turn_result_refused", "the turn result could not be encoded");
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& override {
    return _descriptor;
  }

  auto call(cap::capability_context context, json::value input, json::value limits) -> async::task<cap::call_outcome> override {
    // Admission: an allowlist of the installed bundle, for the run's code and for whoever fixed its grants.
    if (context.caller_.origin_ != st::workflow_origin::file || context.granted_by_.origin_ != st::workflow_origin::file) {
      co_return refuse("turn_admission_refused", "only an installed bundle may run a model turn");
    }
    auto const limits_text = json::minify(limits);
    auto const granted     = limits_text ? turn::validate_limits(*limits_text)
                                         : std::expected<turn::limits, std::string>{std::unexpected("the grant is not valid")};
    if (!granted) {
      co_return refuse("turn_admission_refused", "the turn.call grant is not valid");
    }
    auto const input_text = json::minify(input);
    auto const call_input = input_text ? turn::validate_input(*input_text, *granted)
                                       : std::expected<turn::input, std::string>{std::unexpected("the input is not valid JSON")};
    if (!call_input) {
      co_return refuse("turn_input_refused", call_input.error());
    }
    if (call_input->vendor_ == "anthropic") {
      co_return co_await call_anthropic(context, *call_input);
    }
    auto const codex = call_input->vendor_ == "codex";

    // The per-run Codex token ceiling (ADR-0106 section 6): checked against finished calls before each launch.
    auto       ledger = std::optional<centurion::store::database>{};
    auto const key    = centurion::store::codex_call_key{.run_id_        = context.root_run_id_,
                                                         .caller_run_id_ = context.run_id_,
                                                         .activity_id_   = context.activity_id_,
                                                         .attempt_id_    = context.attempt_id_};
    if (codex) {
      auto opened = open_store();
      if (!opened) {
        co_return refuse("turn_input_refused", "Centurion's store could not be opened to record the Codex call");
      }
      ledger = std::move(*opened);
      if (granted->codex_max_run_tokens_) {
        if (!ledger) {
          co_return refuse("turn_input_refused", "the Codex token ceiling needs Centurion's store, and the host has none");
        }
        auto const used = centurion::store::codex_tokens(*ledger, context.root_run_id_);
        if (!used) {
          co_return refuse("turn_input_refused", "the Codex tokens of the run could not be read");
        }
        if (*used >= *granted->codex_max_run_tokens_) {
          co_return refuse("turn_input_refused", std::format("the run's Codex token ceiling is reached: {} of {} tokens used",
                                                             *used, *granted->codex_max_run_tokens_));
        }
      }
      if (ledger) {
        if (auto begun = centurion::store::begin_codex_call(*ledger, key); !begun) {
          co_return refuse("turn_input_refused", "the Codex call could not be recorded");
        }
      }
    }

    auto       where = agent_run::scope{.root_run_id_ = context.root_run_id_,
                                        .run_id_      = context.run_id_,
                                        .activity_id_ = context.activity_id_,
                                        .origin_      = "file",
                                        .deadline_    = context.deadline_.value_or(std::chrono::steady_clock::time_point::max()),
                                        .stop_        = context.cancellation_};
    auto const began = std::chrono::steady_clock::now();
    co_await async::resume_on(pool());
    // The progress row (ADR-0123 section 4): written on this thread, which runs the turn, at most once a second.
    auto progress         = progress_row{};
    progress.row_         = centurion::store::turn_progress_row{.run_id_           = context.root_run_id_,
                                                                .caller_run_id_    = context.run_id_,
                                                                .activity_id_      = context.activity_id_,
                                                                .attempt_id_       = context.attempt_id_,
                                                                .model_            = call_input->model_,
                                                                .output_tokens_    = 0,
                                                                .block_type_       = {},
                                                                .started_at_ms_    = 0,
                                                                .last_event_at_ms_ = 0};
    progress.row_.vendor_ = call_input->vendor_;
    // run_turn gives progress at most once a second (ADR-0123 section 2), so each one is written.
    auto const record = [&](session_stdout::live_progress const& now) {
      if (progress.ended_) {
        return;
      }
      if (!progress.store_) {
        auto opened = open_store();
        if (!opened || !*opened) {
          progress.ended_ = true; // no store: the turn runs on, unwatched
          return;
        }
        progress.store_ = std::move(**opened);
      }
      show(now, progress.row_);
      auto const ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
      progress.row_.last_event_at_ms_ = ms;
      if (!progress.written_) {
        progress.row_.started_at_ms_ = ms;
      }
      if (centurion::store::put_turn_progress(*progress.store_, progress.row_)) {
        progress.written_ = true;
      } else {
        turn_log.warn("turn progress not recorded", {{"run_id", progress.row_.run_id_}});
      }
    };
    auto ran        = agent_run::run_turn(where, turn::agent_input(*call_input), _settings, record);
    progress.ended_ = true;
    if (progress.written_ && progress.store_) {
      // The turn's four ids, as the Codex call's key names them.
      if (!centurion::store::end_turn_progress(*progress.store_, key)) {
        turn_log.warn("turn progress not removed", {{"run_id", progress.row_.run_id_}});
      }
    }
    if (ledger) {
      // Every end of a launched Codex turn finishes its row; a turn that reported no usage counts 0 tokens.
      auto const usage = ran && ran->result_.usage_ ? *ran->result_.usage_ : agent_contract::usage_counts{};
      auto const finish =
          centurion::store::finish_codex_call(*ledger, key, usage.input_tokens_.value_or(0), usage.output_tokens_.value_or(0));
      if (!finish) {
        turn_log.warn("codex turn tokens not recorded", {{"run_id", context.run_id_}, {"root_run_id", context.root_run_id_}});
      }
    }
    if (!ran) {
      co_return refuse(std::move(ran.error().code_), std::move(ran.error().reason_));
    }
    auto const facts = turn::run_facts{.backend_version_ = ran->backend_version_,
                                       .latency_ms_      = ran->latency_ms_,
                                       .call_id_         = digest(context.activity_id_).substr(0, 12)};
    auto       text  = turn::to_result(*call_input, ran->result_, facts);
    if (!text) {
      co_return refuse("turn_result_refused", std::move(text.error()));
    }
    // The finished turn's metrics row (ADR-0126): one per attempt, whatever the outcome.
    if (auto const row = model_call_record::of_turn(context, call_input->vendor_, call_input->model_, *text, elapsed_ms(began))) {
      model_call_record::record(_store, *row);
    }
    auto value    = json::document::parse(*text);
    auto recorded = json::document::parse(*text);
    if (!value || !recorded) {
      co_return refuse("turn_result_refused", "the turn result could not be encoded");
    }
    co_return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
  }
};

} // namespace

/// @cond implementation
auto make(agent_run::options settings, store_capability::options store, anthropic_turn::settings anthropic)
    -> std::shared_ptr<engine::capability::capability> {
  return std::make_shared<turn_capability>(std::move(settings), std::move(store), std::move(anthropic));
}
/// @endcond

} // namespace centurion::host::turn_capability
