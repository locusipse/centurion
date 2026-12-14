/// @file
/// @brief The `anthropic` vendor: request, events, result and the turn's coroutine (ADR-0116).
module centurion.host.anthropic_turn;

import std;
import centurion.engine.async;
import centurion.engine.json;
import centurion.host.https;
import centurion.host.json_check;
import centurion.host.session_stdout;
import centurion.host.turn_contract;

namespace centurion::host::anthropic_turn {
namespace {

namespace json   = engine::json;
namespace async  = engine::async;
using clock_type = std::chrono::steady_clock;

constexpr auto max_event_bytes = std::size_t{8U << 20U};
constexpr auto max_body_bytes  = std::size_t{64U << 20U};
constexpr auto progress_every  = std::chrono::seconds{1};
// Output bytes per token for the running estimate: fewer than the usual four, so the budget stop errs early.
constexpr auto bytes_per_token = std::uint64_t{3};

// The rates of Anthropic's pricing page, 2026-12-13, in dollars per million tokens. Cache writes are the five-minute
// rate (1.25 times input), the TTL automatic caching uses. A model priced by prompt size is left out, so it is billed
// api_unpriced rather than at a wrong rate.
constexpr auto prices = std::array<price, 4>{{
    {.model_       = "claude-opus-5-5",
     .input_       = 4.0,
     .output_      = 20.0,
     .cache_write_ = 5.0,
     .cache_read_  = 0.20,
     .as_of_       = "2026-12-13"},
    {.model_       = "claude-sonnet-5-5",
     .input_       = 2.0,
     .output_      = 10.0,
     .cache_write_ = 2.5,
     .cache_read_  = 0.10,
     .as_of_       = "2026-12-13"},
    {.model_       = "claude-fable-5-2",
     .input_       = 8.0,
     .output_      = 40.0,
     .cache_write_ = 10.0,
     .cache_read_  = 0.20,
     .as_of_       = "2026-12-13"},
    {.model_       = "claude-fable-5-1",
     .input_       = 10.0,
     .output_      = 50.0,
     .cache_write_ = 12.5,
     .cache_read_  = 0.25,
     .as_of_       = "2026-12-13"},
}};

auto text_of(json::value v, std::string_view key) -> std::optional<std::string_view> {
  auto const found = v.at_key(key).and_then([](json::value x) { return x.get<std::string_view>(); });
  return found ? std::optional<std::string_view>{*found} : std::nullopt;
}

auto count_of(json::value v, std::string_view key) -> std::optional<std::uint64_t> {
  auto const found = v.at_key(key).and_then([](json::value x) { return x.get<std::uint64_t>(); });
  return found ? std::optional<std::uint64_t>{*found} : std::nullopt;
}

auto tool_name_valid(std::string_view name) -> bool {
  return !name.empty() && name.size() <= 64 && name.front() >= 'a' && name.front() <= 'z' &&
         std::ranges::all_of(name, [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; });
}

// Writes one turn block as the API's block. Empty text is left out: the API refuses an empty text block.
auto write_block(json::writer& w, json::value block) -> bool {
  auto const type = text_of(block, "type").value_or("");
  if (type == "text") {
    auto const text = text_of(block, "text").value_or("");
    if (text.empty()) {
      return true;
    }
    w.begin_object().key("type").value("text").key("text").value(text).end_object();
    return true;
  }
  if (type == "json") {
    auto const value = block.at_key("value");
    if (!value) {
      return false;
    }
    auto const text = json::minify(*value);
    if (!text) {
      return false;
    }
    w.begin_object().key("type").value("text").key("text").value(std::string_view{*text}).end_object();
    return true;
  }
  if (type == "tool_use") {
    w.begin_object()
        .key("type")
        .value("tool_use")
        .key("id")
        .value(text_of(block, "id").value_or(""))
        .key("name")
        .value(text_of(block, "name").value_or(""));
    w.key("input").value(*block.at_key("input"));
    w.end_object();
    return true;
  }
  if (type == "tool_result") {
    w.begin_object().key("type").value("tool_result").key("tool_use_id").value(text_of(block, "tool_use_id").value_or(""));
    w.key("content").begin_array();
    if (auto const inner = block.at_key("content").and_then([](json::value v) { return v.get_array(); })) {
      for (auto const each : *inner) {
        if (!write_block(w, each)) {
          return false;
        }
      }
    }
    w.end_array();
    w.key("is_error").value(block.at_key("is_error").and_then([](json::value v) { return v.get<bool>(); }).value_or(false));
    w.end_object();
    return true;
  }
  if (type == "opaque") {
    // Sent back as it came: the API checks that a thinking block is unchanged.
    w.value(*block.at_key("block"));
    return true;
  }
  return false;
}

auto ms_between(clock_type::time_point from, clock_type::time_point to) -> std::uint64_t {
  return static_cast<std::uint64_t>(
      std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count()));
}

// `retry-after` in seconds, as an integer (the API sends seconds; an HTTP date is not used).
auto retry_after(https::response const& got) -> std::optional<std::chrono::milliseconds> {
  auto const value = got.header("retry-after");
  if (!value || value->empty() || !std::ranges::all_of(*value, [](char c) { return c >= '0' && c <= '9'; }) ||
      value->size() > 6) {
    return std::nullopt;
  }
  return std::chrono::seconds{std::stoll(std::string{*value})};
}

auto error_type_of(std::string_view body) -> std::optional<std::string> {
  auto const document = json::document::parse(body);
  if (!document) {
    return std::nullopt;
  }
  auto const type =
      document->root().at_key("error").and_then([](json::value e) { return e.at_key("type"); }).and_then([](json::value t) {
        return t.get<std::string_view>();
      });
  return type ? std::optional<std::string>{std::string{*type}} : std::nullopt;
}

// Everything the result needs besides the content.
struct ending {
  std::string                  outcome_;
  std::optional<std::string>   reason_;
  std::optional<std::uint64_t> retry_after_ms_;
  std::string                  content_{"[]"};
  std::optional<std::string>   stop_reason_;
  std::optional<std::string>   structured_;
  bool                         called_{}; // a model call to report: message_start arrived
  std::string                  model_;
  usage                        counts_;
  std::optional<std::string>   request_id_;
  std::uint64_t                latency_ms_{};
  int                          attempts_{};
};

auto result_json(ending const& end) -> std::string {
  auto w = json::writer{};
  w.begin_object().key("outcome").value(std::string_view{end.outcome_});
  if (end.reason_) {
    w.key("reason").value(std::string_view{*end.reason_});
  }
  if (end.retry_after_ms_) {
    w.key("retry_after_ms").value(*end.retry_after_ms_);
  }
  auto const blocks = json::document::parse(end.content_);
  w.key("content");
  if (blocks) {
    w.value(blocks->root());
  } else {
    w.begin_array().end_array();
  }
  if (end.stop_reason_) {
    w.key("stop_reason").value(std::string_view{*end.stop_reason_});
  }
  if (end.structured_) {
    if (auto const value = json::document::parse(*end.structured_)) {
      w.key("structured").value(value->root());
    }
  }
  w.key("model_calls").begin_array();
  if (end.called_) {
    auto const rates = price_of(end.model_);
    w.begin_object()
        .key("kind")
        .value("model")
        .key("vendor")
        .value("anthropic")
        .key("model")
        .value(std::string_view{end.model_})
        .key("usage")
        .begin_object()
        .key("input_tokens")
        .value(end.counts_.input_tokens_)
        .key("output_tokens")
        .value(end.counts_.output_tokens_)
        .key("cache_read_tokens")
        .value(end.counts_.cache_read_tokens_)
        .key("cache_write_tokens")
        .value(end.counts_.cache_write_tokens_)
        .end_object()
        .key("cost_usd");
    if (rates) {
      w.value(cost_usd(*rates, end.counts_));
    } else {
      w.null();
    }
    w.key("billing")
        .value(rates ? "api_list_price" : "api_unpriced")
        .key("latency_ms")
        .value(end.latency_ms_)
        .key("backend_version")
        .value(api_version)
        .end_object();
  }
  w.end_array();
  w.key("extras").begin_object();
  if (end.request_id_) {
    w.key("request_id").value(std::string_view{*end.request_id_});
  }
  if (end.attempts_ > 0) {
    w.key("attempts").value(static_cast<std::uint64_t>(end.attempts_));
  }
  w.key("libcurl").value(https::libcurl_version());
  w.end_object();
  w.end_object();
  return w.finish().value_or(
      R"({"outcome":"vendor_failed","reason":"the result could not be encoded","content":[],"model_calls":[],"extras":{}})");
}

// The content of a finished reply, and the checks of ADR-0116 section 3.
auto finish_reply(turn_contract::input const& call, message const& reply, ending& end) -> void {
  auto const stop = reply.stop_reason().value_or("");
  if (stop == "refusal") {
    end.outcome_ = "refused";
    end.reason_  = reply.stop_category().value_or("refusal");
    return;
  }
  if (stop == "max_tokens") {
    end.outcome_ = "invalid_output";
    end.reason_  = "max_tokens";
    return;
  }
  if (stop != "end_turn" && stop != "tool_use") {
    end.outcome_ = "vendor_failed";
    end.reason_  = std::format("stop_reason {}", stop.empty() ? "missing" : stop);
    return;
  }
  auto const blocks = json::document::parse(reply.content_json());
  if (!blocks) {
    end.outcome_ = "vendor_failed";
    end.reason_  = "the reply could not be read";
    return;
  }
  auto w     = json::writer{};
  auto uses  = std::size_t{};
  auto wrote = false; // the json answer, in place of the text blocks
  w.begin_array();
  for (auto const block : *blocks->root().get_array()) {
    auto const type = text_of(block, "type").value_or("");
    if (type == "tool_use") {
      auto const name = text_of(block, "name").value_or("");
      auto const args = block.at_key("input");
      if (!tool_name_valid(name) || !args || !args->get_object()) {
        end.outcome_ = "invalid_output";
        end.reason_  = "a tool call has no valid tool name or no input object";
        return;
      }
      // A name the turn did not list is still a tool_use: the loop answers it with an error result (ADR-0111 section 4).
      if (auto const tool = std::ranges::find(call.tools_, name, &turn_contract::tool::name_); tool != call.tools_.end()) {
        auto const input = json::minify(*args).value_or("{}");
        if (auto const broken = json_check::violation(tool->input_schema_, input)) {
          end.outcome_ = "invalid_output";
          end.reason_  = std::format("tool {} input: {}", name, *broken);
          return;
        }
      }
      ++uses;
      w.value(block);
      continue;
    }
    if (type == "text" && call.response_schema_ && stop == "end_turn") {
      if (!wrote) {
        auto const answer = reply.text();
        auto const parsed = json::document::parse(answer);
        if (!parsed) {
          end.outcome_ = "invalid_output";
          end.reason_  = "the answer is not JSON";
          return;
        }
        if (auto const broken = json_check::violation(*call.response_schema_, answer)) {
          end.outcome_ = "invalid_output";
          end.reason_  = std::format("the answer breaks the response schema: {}", *broken);
          return;
        }
        w.begin_object().key("type").value("json").key("value").value(parsed->root()).end_object();
        end.structured_ = json::minify(parsed->root()).value_or("null");
        wrote           = true;
      }
      continue;
    }
    w.value(block);
  }
  w.end_array();
  if (uses > turn_contract::max_tool_calls) {
    end.outcome_ = "invalid_output";
    end.reason_  = "more than 16 tool calls in one reply";
    return;
  }
  if (stop == "tool_use" && uses == 0) {
    end.outcome_ = "vendor_failed";
    end.reason_  = "stop_reason tool_use with no tool call";
    return;
  }
  if (stop == "end_turn" && call.response_schema_ && !wrote) {
    end.outcome_ = "invalid_output";
    end.reason_  = "the reply has no answer";
    return;
  }
  end.outcome_     = "completed";
  end.content_     = w.finish().value_or("[]");
  end.stop_reason_ = stop;
}

} // namespace

auto base_url_allowed(std::string_view url) -> bool {
  if (url == default_base_url) {
    return true;
  }
  constexpr auto scheme = std::string_view{"http://"};
  if (!url.starts_with(scheme)) {
    return false;
  }
  url.remove_prefix(scheme.size());
  for (auto const host : {std::string_view{"127.0.0.1"}, std::string_view{"[::1]"}, std::string_view{"localhost"}}) {
    if (url.starts_with(host)) {
      auto const rest = url.substr(host.size());
      return rest.empty() || (rest.front() == ':' && rest.size() > 1 &&
                              std::ranges::all_of(rest.substr(1), [](char c) { return c >= '0' && c <= '9'; }));
    }
  }
  return false;
}

auto price_of(std::string_view model) -> std::optional<price> {
  auto const found = std::ranges::find(prices, model, &price::model_);
  return found == prices.end() ? std::nullopt : std::optional<price>{*found};
}

auto cost_usd(price const& rates, usage const& counts) -> double {
  auto const per = [](std::uint64_t tokens, double rate) { return static_cast<double>(tokens) * rate / 1'000'000.0; };
  return per(counts.input_tokens_, rates.input_) + per(counts.output_tokens_, rates.output_) +
         per(counts.cache_write_tokens_, rates.cache_write_) + per(counts.cache_read_tokens_, rates.cache_read_);
}

auto request_body(turn_contract::input const& call) -> std::expected<std::string, std::string> {
  auto const messages = json::document::parse(call.messages_);
  if (!messages) {
    return std::unexpected{std::string{"the messages could not be read"}};
  }
  auto w = json::writer{};
  w.begin_object()
      .key("model")
      .value(std::string_view{call.model_})
      .key("max_tokens")
      .value(max_tokens)
      .key("stream")
      .value(true)
      .key("cache_control")
      .begin_object()
      .key("type")
      .value("ephemeral")
      .end_object();
  if (call.system_) {
    w.key("system").value(std::string_view{*call.system_});
  }
  w.key("messages").begin_array();
  for (auto const each : *messages->root().get_array()) {
    w.begin_object().key("role").value(text_of(each, "role").value_or("user")).key("content").begin_array();
    for (auto const block : *each.at_key("content")->get_array()) {
      if (!write_block(w, block)) {
        return std::unexpected{std::string{"a content block could not be sent"}};
      }
    }
    w.end_array().end_object();
  }
  w.end_array();
  if (!call.tools_.empty()) {
    w.key("tools").begin_array();
    for (auto const& each : call.tools_) {
      auto const schema = json::document::parse(each.input_schema_);
      if (!schema) {
        return std::unexpected{std::string{"a tool's input_schema could not be read"}};
      }
      w.begin_object()
          .key("name")
          .value(std::string_view{each.name_})
          .key("description")
          .value(std::string_view{each.description_})
          .key("input_schema")
          .value(schema->root())
          .end_object();
    }
    w.end_array();
    w.key("tool_choice").begin_object().key("type").value("auto").end_object();
  }
  w.key("output_config").begin_object().key("effort").value(std::string_view{call.effort_});
  if (call.response_schema_) {
    auto const schema = json::document::parse(*call.response_schema_);
    if (!schema) {
      return std::unexpected{std::string{"the response_schema could not be read"}};
    }
    w.key("format").begin_object().key("type").value("json_schema").key("schema").value(schema->root()).end_object();
  }
  w.end_object();
  w.end_object();
  auto text = w.finish();
  if (!text) {
    return std::unexpected{std::string{"the request could not be encoded"}};
  }
  return std::move(*text);
}

auto event_stream::feed(std::string_view chunk) -> std::vector<event> {
  auto out = std::vector<event>{};
  if (_overflow) {
    return out;
  }
  _buffer += chunk;
  auto start = std::size_t{};
  while (true) {
    auto const end = _buffer.find('\n', start);
    if (end == std::string::npos) {
      break;
    }
    auto line = std::string_view{_buffer}.substr(start, end - start);
    start     = end + 1;
    if (line.ends_with('\r')) {
      line.remove_suffix(1);
    }
    if (line.empty()) {
      if (!_data.empty() || !_event.empty()) {
        out.push_back(event{.name_ = _event.empty() ? std::string{"message"} : std::move(_event), .data_ = std::move(_data)});
      }
      _event.clear();
      _data.clear();
      continue;
    }
    if (line.front() == ':') {
      continue;
    }
    auto const colon = line.find(':');
    auto const field = line.substr(0, colon);
    auto       value = colon == std::string_view::npos ? std::string_view{} : line.substr(colon + 1);
    if (value.starts_with(' ')) {
      value.remove_prefix(1);
    }
    if (field == "event") {
      _event = value;
    } else if (field == "data") {
      if (!_data.empty()) {
        _data += '\n';
      }
      _data += value;
    }
  }
  _buffer.erase(0, start);
  if (_buffer.size() + _data.size() > max_event_bytes) {
    _overflow = true;
  }
  return out;
}

auto message::apply(std::string_view name, std::string_view data) -> std::expected<void, std::string> {
  auto const fail     = [](std::string text) { return std::unexpected{std::move(text)}; };
  auto const document = json::document::parse(data);
  if (!document) {
    return fail(std::format("a {} event is not JSON", name));
  }
  auto const root = document->root();
  auto const type = text_of(root, "type").value_or(name);
  if (type == "ping") {
    return {};
  }
  if (type == "error") {
    auto const error = root.at_key("error");
    _error_type      = std::string{(error ? text_of(*error, "type") : std::nullopt).value_or("error")};
    return {};
  }
  if (type == "message_start") {
    auto const body = root.at_key("message");
    if (!body) {
      return fail("message_start has no message");
    }
    _started = true;
    _id      = std::string{text_of(*body, "id").value_or("")};
    _model   = std::string{text_of(*body, "model").value_or("")};
    if (auto const counts = body->at_key("usage")) {
      _usage.input_tokens_       = count_of(*counts, "input_tokens").value_or(0);
      _usage.output_tokens_      = count_of(*counts, "output_tokens").value_or(0);
      _usage.cache_write_tokens_ = count_of(*counts, "cache_creation_input_tokens").value_or(0);
      _usage.cache_read_tokens_  = count_of(*counts, "cache_read_input_tokens").value_or(0);
    }
    return {};
  }
  if (!_started) {
    return fail(std::format("{} before message_start", type));
  }
  if (type == "content_block_start") {
    auto const index = count_of(root, "index");
    auto const block = root.at_key("content_block");
    if (!index || *index != _blocks.size() || !block || _open) {
      return fail("content_block_start out of order");
    }
    auto opened     = message::block{};
    opened.type_    = std::string{text_of(*block, "type").value_or("")};
    auto const kind = std::string_view{opened.type_};
    if (kind == "text") {
      opened.text_ = text_of(*block, "text").value_or("");
    } else if (kind == "thinking") {
      opened.text_      = text_of(*block, "thinking").value_or("");
      opened.signature_ = text_of(*block, "signature").value_or("");
    } else if (kind == "redacted_thinking") {
      opened.raw_ = json::minify(*block).value_or("{}");
    } else if (kind == "tool_use") {
      opened.id_   = text_of(*block, "id").value_or("");
      opened.name_ = text_of(*block, "name").value_or("");
    } else {
      return fail(std::format("unexpected content block {}", kind));
    }
    _blocks.push_back(std::move(opened));
    _open = _blocks.size() - 1;
    return {};
  }
  if (type == "content_block_delta") {
    auto const index = count_of(root, "index");
    auto const delta = root.at_key("delta");
    if (!index || !_open || *index != *_open || !delta) {
      return fail("content_block_delta out of order");
    }
    auto&      open = _blocks[*_open];
    auto const kind = text_of(*delta, "type").value_or("");
    auto const add  = [&](std::string& into, std::string_view key) {
      auto const piece = text_of(*delta, key).value_or("");
      into += piece;
      _streamed_bytes += piece.size();
    };
    if (kind == "text_delta" && open.type_ == "text") {
      add(open.text_, "text");
    } else if (kind == "thinking_delta" && open.type_ == "thinking") {
      add(open.text_, "thinking");
    } else if (kind == "signature_delta" && open.type_ == "thinking") {
      open.signature_ += text_of(*delta, "signature").value_or("");
    } else if (kind == "input_json_delta" && open.type_ == "tool_use") {
      add(open.input_, "partial_json");
    } else if (kind != "citations_delta") {
      return fail(std::format("{} in a {} block", kind, open.type_));
    }
    return {};
  }
  if (type == "content_block_stop") {
    auto const index = count_of(root, "index");
    if (!index || !_open || *index != *_open) {
      return fail("content_block_stop out of order");
    }
    auto const& closed = _blocks[*_open];
    if (closed.type_ == "tool_use" && !closed.input_.empty() && !json::document::parse(closed.input_)) {
      return fail("a tool_use input is not JSON");
    }
    _open.reset();
    return {};
  }
  if (type == "message_delta") {
    if (auto const delta = root.at_key("delta")) {
      if (auto const stop = text_of(*delta, "stop_reason")) {
        _stop_reason = std::string{*stop};
      }
      if (auto const category = delta->at_key("stop_details")
                                    .and_then([](json::value d) { return d.at_key("category"); })
                                    .and_then([](json::value c) { return c.get<std::string_view>(); })) {
        _stop_category = std::string{*category};
      }
    }
    if (auto const counts = root.at_key("usage")) {
      if (auto const n = count_of(*counts, "output_tokens")) {
        _usage.output_tokens_ = *n;
        _final_usage          = true;
      }
      if (auto const n = count_of(*counts, "input_tokens")) {
        _usage.input_tokens_ = *n;
      }
      if (auto const n = count_of(*counts, "cache_creation_input_tokens")) {
        _usage.cache_write_tokens_ = *n;
      }
      if (auto const n = count_of(*counts, "cache_read_input_tokens")) {
        _usage.cache_read_tokens_ = *n;
      }
    }
    return {};
  }
  if (type == "message_stop") {
    if (_open) {
      return fail("message_stop with a block open");
    }
    _stopped = true;
    return {};
  }
  // An event type this vendor does not know is skipped, as the API's versioning policy asks.
  return {};
}

auto message::live() const -> session_stdout::live_progress {
  auto out  = session_stdout::live_progress{};
  auto text = std::string{};
  for (auto index = std::size_t{}; index < _blocks.size(); ++index) {
    auto const& each = _blocks[index];
    if (each.type_ == "text") {
      if (!text.empty() && !each.text_.empty()) {
        session_stdout::keep_tail(text, "\n\n");
      }
      session_stdout::keep_tail(text, each.text_);
    } else if (each.type_ == "tool_use") {
      if (out.tools_.size() == session_stdout::max_live_tools) {
        out.tools_truncated_ = true;
        continue;
      }
      auto       use    = session_stdout::live_tool{.tool_ = each.name_, .fields_ = {}, .program_ = {}, .status_ = "asked"};
      auto const closed = !_open || *_open != index;
      if (closed && !each.input_.empty()) {
        if (auto const input = json::document::parse(each.input_)) {
          use.fields_ = session_stdout::tool_fields_of(input->root());
        }
      }
      out.tools_.push_back(std::move(use));
    }
  }
  out.text_                      = std::move(text);
  out.usage_.input_tokens_       = _usage.input_tokens_;
  out.usage_.output_tokens_      = output_tokens_so_far();
  out.usage_.cache_read_tokens_  = _usage.cache_read_tokens_;
  out.usage_.cache_write_tokens_ = _usage.cache_write_tokens_;
  return out;
}

auto message::output_tokens_so_far() const -> std::uint64_t {
  if (_final_usage) {
    return _usage.output_tokens_;
  }
  return std::max(_usage.output_tokens_, (_streamed_bytes + bytes_per_token - 1) / bytes_per_token);
}

auto message::open_block_type() const -> std::optional<std::string> {
  return _open ? std::optional<std::string>{_blocks[*_open].type_} : std::nullopt;
}

auto message::content_json() const -> std::string {
  auto w = json::writer{};
  w.begin_array();
  for (auto const& each : _blocks) {
    if (each.type_ == "text") {
      if (!each.text_.empty()) {
        w.begin_object().key("type").value("text").key("text").value(std::string_view{each.text_}).end_object();
      }
    } else if (each.type_ == "thinking") {
      w.begin_object()
          .key("type")
          .value("opaque")
          .key("vendor")
          .value("anthropic")
          .key("block")
          .begin_object()
          .key("type")
          .value("thinking")
          .key("thinking")
          .value(std::string_view{each.text_})
          .key("signature")
          .value(std::string_view{each.signature_})
          .end_object()
          .end_object();
    } else if (each.type_ == "redacted_thinking") {
      auto const raw = json::document::parse(each.raw_);
      w.begin_object().key("type").value("opaque").key("vendor").value("anthropic").key("block");
      if (raw) {
        w.value(raw->root());
      } else {
        w.begin_object().end_object();
      }
      w.end_object();
    } else if (each.type_ == "tool_use") {
      auto const input = json::document::parse(each.input_.empty() ? std::string_view{"{}"} : std::string_view{each.input_});
      w.begin_object()
          .key("type")
          .value("tool_use")
          .key("id")
          .value(std::string_view{each.id_})
          .key("name")
          .value(std::string_view{each.name_})
          .key("input");
      if (input) {
        w.value(input->root());
      } else {
        w.begin_object().end_object();
      }
      w.end_object();
    }
  }
  w.end_array();
  return w.finish().value_or("[]");
}

auto message::text() const -> std::string {
  auto out = std::string{};
  for (auto const& each : _blocks) {
    if (each.type_ == "text") {
      out += each.text_;
    }
  }
  return out;
}

auto run(turn_contract::input call, settings with, https::driver& on, turn_facts facts, progress_sink on_progress)
    -> engine::async::task<std::string> {
  auto const began = clock_type::now();
  auto       end   = ending{};
  auto const done  = [&](std::string outcome, std::optional<std::string> reason) {
    end.outcome_    = std::move(outcome);
    end.reason_     = std::move(reason);
    end.latency_ms_ = ms_between(began, clock_type::now());
    return result_json(end);
  };

  // Before any network access (ADR-0116 sections 5 and 6).
  if (!with.api_key_ || with.api_key_->empty()) {
    co_return done("backend_unavailable", "no ANTHROPIC_API_KEY");
  }
  if (!https::libcurl_usable()) {
    co_return done("backend_unavailable", "libcurl");
  }
  if (!base_url_allowed(with.base_url_)) {
    co_return done("backend_unavailable", "base_url");
  }
  auto const rates = price_of(call.model_);
  if (call.max_budget_usd_ > 0.0 && !rates) {
    co_return done("backend_unavailable", "unpriced_model");
  }
  auto body = request_body(call);
  if (!body) {
    co_return done("vendor_failed", std::move(body.error()));
  }

  auto const stop    = co_await async::current_stop_token();
  auto       backoff = with.backoff_;
  for (auto attempt = 0;; ++attempt) {
    end.attempts_ = attempt + 1;
    // The sink runs on the driver's thread; the coroutine reads `reply` only after the transfer has ended.
    auto       reply         = message{};
    auto       events        = event_stream{};
    auto       broken        = std::optional<std::string>{};
    auto       over_budget   = false;
    auto       body_bytes    = std::size_t{};
    auto       last_progress = clock_type::time_point{};
    auto const budget        = call.max_budget_usd_;
    auto const on_chunk      = [&](std::string_view chunk) {
      body_bytes += chunk.size();
      if (body_bytes > max_body_bytes) {
        broken = "the response passed 64 MiB";
        return false;
      }
      for (auto const& each : events.feed(chunk)) {
        if (auto applied = reply.apply(each.name_, each.data_); !applied) {
          broken = std::move(applied.error());
          return false;
        }
        if (reply.error_type()) {
          return false;
        }
        if (budget > 0.0 && rates) {
          auto counts           = reply.counts();
          counts.output_tokens_ = reply.output_tokens_so_far();
          if (cost_usd(*rates, counts) > budget) {
            over_budget = true;
            return false;
          }
        }
      }
      if (events.overflowed()) {
        broken = "an event passed 8 MiB";
        return false;
      }
      auto const now = clock_type::now();
      if (on_progress && now - last_progress >= progress_every) {
        last_progress = now;
        on_progress(progress{.output_tokens_ = reply.output_tokens_so_far(),
                             .block_type_    = reply.open_block_type().value_or(""),
                             .last_event_    = std::chrono::system_clock::now(),
                             .live_          = reply.live()});
      }
      return true;
    };

    auto const got =
        co_await https::post(on,
                             https::request{.url_       = with.base_url_ + "/v1/messages",
                                            .headers_   = {"content-type: application/json", "accept: text/event-stream",
                                                           std::format("anthropic-version: {}", api_version),
                                                           std::format("x-api-key: {}", *with.api_key_)},
                                            .body_      = *body,
                                            .ca_bundle_ = with.ca_bundle_,
                                            .deadline_  = facts.deadline_,
                                            .stall_     = with.stall_,
                                            .allow_loopback_http_ = with.base_url_ != default_base_url},
                             on_chunk);
    if (auto const id = got.header("request-id")) {
      end.request_id_ = std::string{*id};
    }
    end.called_ = reply.started();
    end.model_  = reply.model().empty() ? call.model_ : reply.model();
    end.counts_ = reply.counts();

    auto retryable = false;
    auto reason    = std::optional<std::string>{};
    auto outcome   = std::string{};
    if (got.failure_) {
      switch (*got.failure_) {
      case https::failure::cancelled:
        co_return done("cancelled", std::nullopt);
      case https::failure::deadline:
        co_return done("deadline_exceeded", std::nullopt);
      case https::failure::aborted:
        if (over_budget) {
          co_return done("budget_exceeded", std::nullopt);
        }
        if (reply.error_type()) {
          co_return done("vendor_failed", *reply.error_type());
        }
        co_return done("vendor_failed", broken.value_or("the stream broke the protocol"));
      case https::failure::refused:
        co_return done("backend_unavailable", "transport");
      case https::failure::stalled:
        co_return done("backend_unavailable", "stalled");
      case https::failure::connect:
        outcome   = "backend_unavailable";
        reason    = "connect";
        retryable = !got.body_started_;
        break;
      case https::failure::transport:
        co_return done("backend_unavailable", "transport");
      }
    } else if (got.status_ >= 200 && got.status_ < 300) {
      if (reply.error_type()) {
        co_return done("vendor_failed", *reply.error_type());
      }
      if (!reply.stopped()) {
        co_return done("vendor_failed", "the stream ended before message_stop");
      }
      end.latency_ms_ = ms_between(began, clock_type::now());
      finish_reply(call, reply, end);
      if (end.outcome_ == "completed" && budget > 0.0 && rates && cost_usd(*rates, reply.counts()) > budget) {
        end.outcome_ = "budget_exceeded";
        end.content_ = "[]";
        end.stop_reason_.reset();
        end.structured_.reset();
      }
      co_return result_json(end);
    } else if (got.status_ == 429) {
      outcome   = "rate_limited";
      retryable = true;
      if (auto const wait = retry_after(got)) {
        end.retry_after_ms_ = static_cast<std::uint64_t>(wait->count());
      }
    } else if (got.status_ == 529) {
      outcome   = "backend_unavailable";
      reason    = "overloaded";
      retryable = true;
    } else if (got.status_ >= 500) {
      outcome = "backend_unavailable";
      reason  = std::format("status {}", got.status_);
    } else if (got.status_ == 401 || got.status_ == 403) {
      outcome = "backend_unavailable";
      reason  = "authentication";
    } else {
      outcome = "vendor_failed";
      reason  = error_type_of(got.error_body_).value_or(std::format("status {}", got.status_));
    }

    if (!retryable || attempt >= max_retries) {
      co_return done(outcome, reason);
    }
    // Retry before the first event, after retry-after when the wait fits in the deadline.
    auto const wait = retry_after(got).value_or(backoff);
    backoff *= 2;
    auto const when = clock_type::now() + wait;
    if (when >= facts.deadline_) {
      co_return done(outcome, reason);
    }
    if (co_await async::sleep_until(when, stop) == async::wait_status::cancelled) {
      co_return done("cancelled", std::nullopt);
    }
    end.retry_after_ms_.reset();
  }
}

} // namespace centurion::host::anthropic_turn
