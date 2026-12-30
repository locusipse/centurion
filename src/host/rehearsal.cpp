/// @file
/// @brief Implements the rehearsal.
module;

module centurion.host.rehearsal;

import std;
import centurion.engine.activity;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.extension;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.store;
import centurion.engine.store.sqlite;

namespace centurion::host::rehearsal {

namespace {

namespace fs     = std::filesystem;
namespace json   = engine::json;
namespace rt     = engine::runtime;
namespace st     = engine::store;
namespace ext    = engine::extension;
namespace crypto = engine::crypto;

constexpr auto manifest_file = std::string_view{"bundle.json"};
constexpr auto principal     = std::string_view{"rehearsal"};
// What one case may take before it is called endless: far above what the workflows there are reach, and low enough that a
// script which a default answer never satisfies is stopped within seconds.
constexpr auto max_passes  = 500;  // returns from the scheduler to the rehearsal: answers and timers
constexpr auto max_runs    = 200;  // the case's run and every run it starts
constexpr auto max_events  = 4000; // the history of all of them, about a thousand steps
constexpr auto max_seconds = std::chrono::seconds{30};
constexpr auto unfinished  = std::string_view{"unfinished"};

auto read_text(fs::path const& file) -> std::optional<std::string> {
  auto status = std::error_code{};
  if (!fs::is_regular_file(file, status)) {
    return std::nullopt;
  }
  auto in = std::ifstream{file, std::ios::binary};
  if (!in) {
    return std::nullopt;
  }
  return std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

auto json_string(std::string_view text) -> std::string {
  auto out = json::writer{};
  out.value(text);
  return out.finish().value_or(R"("")");
}

auto text_at(json::value const& element, std::string_view key) -> std::optional<std::string> {
  auto const member = element.at_key(key);
  if (!member) {
    return std::nullopt;
  }
  auto const text = member->get<std::string_view>();
  if (!text) {
    return std::nullopt;
  }
  return std::string{*text};
}

auto minified(json::value const& element) -> std::string {
  return json::minify(element).value_or("null");
}

// ---------------------------------------------------------------------------
// the script

// What one activity call is answered with: a result laid over the default, or a failure.
struct answer {
  std::optional<std::string> result_;
  std::optional<std::string> fail_code_;
  std::string                fail_message_;
};

struct scripted_case {
  std::string                                                  name_;
  std::optional<std::string>                                   input_;
  std::string                                                  ends_{"completed"};
  std::string                                                  code_; // of a failed end, or empty for any
  std::map<std::string, std::vector<answer>, std::less<>>      answers_;
  std::map<std::string, std::vector<std::string>, std::less<>> gates_;
};

auto parse_answer(json::value const& element, std::string_view where) -> std::expected<answer, std::string> {
  auto const members = element.get_object();
  auto       out     = answer{};
  auto const shape   = std::format(R"({}: an answer is {{"result": {{...}}}} or {{"fail": {{"code", "message"}}}})", where);
  if (!members || members->size() != 1) {
    return std::unexpected(shape);
  }
  for (auto const [key, value] : *members) {
    if (key == "result") {
      out.result_ = minified(value);
    } else if (key == "fail" && text_at(value, "code")) {
      out.fail_code_    = text_at(value, "code");
      out.fail_message_ = text_at(value, "message").value_or("scripted failure");
    } else {
      return std::unexpected(shape);
    }
  }
  return out;
}

auto parse_case(json::value const& element, std::size_t index) -> std::expected<scripted_case, std::string> {
  auto out     = scripted_case{};
  auto where   = std::format("cases[{}]", index);
  auto members = element.get_object();
  auto broken  = [&](std::string_view why) { return std::unexpected(std::format("{}: {}", where, why)); };
  if (!members) {
    return broken("a case is an object");
  }
  for (auto const [key, value] : *members) {
    if (key == "name") {
      out.name_ = value.get<std::string>().value_or("");
    } else if (key == "input") {
      if (value.type() != json::value_type::object) {
        return broken("input must be an object");
      }
      out.input_ = minified(value);
    } else if (key == "ends") {
      out.ends_ = value.get<std::string>().value_or("");
      if (out.ends_ != "completed" && out.ends_ != "failed") {
        return broken("ends is \"completed\" or \"failed\"");
      }
    } else if (key == "code") {
      out.code_ = value.get<std::string>().value_or("");
      if (out.code_.empty()) {
        return broken("code is the error code the case ends with");
      }
    } else if (key == "answers" || key == "gates") {
      auto const entries = value.get_object();
      if (!entries) {
        return broken(std::format("{} must be an object", key));
      }
      for (auto const [name, given] : *entries) {
        // One answer, or a list of them for the successive calls; the last one repeats.
        auto list = std::vector<json::value>{};
        if (auto const array = given.get_array()) {
          for (auto const each : *array) {
            list.push_back(each);
          }
        } else {
          list.push_back(given);
        }
        if (list.empty()) {
          return broken(std::format("{}.{} is an empty list", key, name));
        }
        for (auto const& each : list) {
          if (key == "gates") {
            auto const text = each.get<std::string>();
            if (!text) {
              return broken(std::format("gates.{} is an answer as a string, or a list of them", name));
            }
            out.gates_[std::string{name}].push_back(*text);
          } else {
            auto parsed = parse_answer(each, std::format("{}.answers.{}", where, name));
            if (!parsed) {
              return std::unexpected(std::move(parsed.error()));
            }
            out.answers_[std::string{name}].push_back(std::move(*parsed));
          }
        }
      }
    } else {
      return broken(std::format("unknown key '{}'", key));
    }
  }
  if (out.name_.empty()) {
    return broken("a case has a name");
  }
  if (!out.code_.empty() && out.ends_ != "failed") {
    return broken("code goes with \"ends\": \"failed\"");
  }
  return out;
}

struct scripted {
  std::vector<scripted_case> cases_;
  std::vector<std::string>   holds_; // the capabilities a parent would hold for a bundle that runs as its child
};

auto parse_script(std::string_view text) -> std::expected<scripted, std::string> {
  auto const document = json::document::parse(text);
  auto const shape    = std::string{R"(rehearsal.json is {"schema_version":1,"cases":[...]}, with an optional "holds")"};
  if (!document) {
    return std::unexpected(shape);
  }
  auto const root    = document->root();
  auto const list    = root.at_key("cases").and_then([](json::value v) { return v.get_array(); });
  auto const whole   = root.get_object();
  auto const version = root.at_key("schema_version").and_then([](json::value v) { return v.get<std::int64_t>(); }).value_or(0);
  auto const held    = root.at_key("holds");
  if (!list || !whole || whole->size() != (held ? 3U : 2U) || version != 1) {
    return std::unexpected(shape);
  }
  auto holds = std::vector<std::string>{};
  if (held) {
    auto const names = held->get_array();
    if (!names) {
      return std::unexpected("rehearsal.json: holds is a list of capability names");
    }
    for (auto const each : *names) {
      auto const name = each.get<std::string_view>();
      if (!name || name->empty()) {
        return std::unexpected("rehearsal.json: holds is a list of capability names");
      }
      holds.emplace_back(*name);
    }
  }
  auto cases = std::vector<scripted_case>{};
  for (auto const element : *list) {
    auto parsed = parse_case(element, cases.size());
    if (!parsed) {
      return std::unexpected(std::format("rehearsal.json: {}", parsed.error()));
    }
    cases.push_back(std::move(*parsed));
  }
  if (cases.empty()) {
    return std::unexpected("rehearsal.json has no case");
  }
  return scripted{.cases_ = std::move(cases), .holds_ = std::move(holds)};
}

// `*` matches any run of characters.
auto matches(std::string_view pattern, std::string_view key) -> bool {
  auto const star = pattern.find('*');
  if (star == std::string_view::npos) {
    return pattern == key;
  }
  if (!key.starts_with(pattern.substr(0, star))) {
    return false;
  }
  for (auto rest = star; rest <= key.size(); ++rest) {
    if (matches(pattern.substr(star + 1), key.substr(rest))) {
      return true;
    }
  }
  return false;
}

// The exact key first, else the longest pattern that matches.
template <typename Map> auto find_for(Map const& map, std::string_view key) -> typename Map::const_iterator {
  auto best = map.find(key);
  if (best != map.end()) {
    return best;
  }
  for (auto at = map.begin(); at != map.end(); ++at) {
    if (matches(at->first, key) && (best == map.end() || at->first.size() > best->first.size())) {
      best = at;
    }
  }
  return best;
}

// ---------------------------------------------------------------------------
// default answers

// The simplest value a JSON schema admits, as far as its structural keywords say.
void instance(json::writer& out, json::value const& schema) {
  if (auto const constant = schema.at_key("const")) {
    out.value(*constant);
    return;
  }
  if (auto const values = schema.at_key("enum").and_then([](json::value v) { return v.get_array(); })) {
    for (auto const first : *values) {
      out.value(first);
      return;
    }
  }
  for (auto const key : {"anyOf", "oneOf"}) {
    if (auto const options = schema.at_key(key).and_then([](json::value v) { return v.get_array(); })) {
      for (auto const first : *options) {
        instance(out, first);
        return;
      }
    }
  }
  auto type = text_at(schema, "type").value_or("");
  if (auto const types = schema.at_key("type").and_then([](json::value v) { return v.get_array(); })) {
    for (auto const each : *types) {
      auto const name = std::string{each.get<std::string_view>().value_or("")};
      if (type.empty() || type == "null") {
        type = name;
      }
    }
  }
  if (type == "object" || schema.at_key("properties")) {
    out.begin_object();
    if (auto const properties = schema.at_key("properties").and_then([](json::value v) { return v.get_object(); })) {
      for (auto const [name, each] : *properties) {
        out.key(name);
        instance(out, each);
      }
    }
    out.end_object();
  } else if (type == "array") {
    out.begin_array();
    auto const least = schema.at_key("minItems").and_then([](json::value v) { return v.get<std::int64_t>(); });
    if (auto const items = schema.at_key("items")) {
      for (auto index = std::int64_t{0}; index < std::min(least.value_or(0), std::int64_t{16}); ++index) {
        instance(out, *items);
      }
    }
    out.end_array();
  } else if (type == "string") {
    auto const least = schema.at_key("minLength").and_then([](json::value v) { return v.get<std::int64_t>(); });
    out.value(std::string(static_cast<std::size_t>(std::clamp(least.value_or(0), std::int64_t{0}, std::int64_t{256})), 'x'));
  } else if (type == "integer" || type == "number") {
    if (auto const least = schema.at_key("minimum")) {
      out.value(*least);
    } else {
      out.value(std::int64_t{0});
    }
  } else if (type == "boolean") {
    out.value(true);
  } else {
    out.null();
  }
}

// The value of one field of an input contract's type.
void field_value(json::writer& out, json::value const& declared) {
  if (auto const fields = declared.at_key("fields")) {
    out.begin_object();
    if (auto const required = fields->at_key("required").and_then([](json::value v) { return v.get_object(); })) {
      for (auto const [name, each] : *required) {
        out.key(name);
        field_value(out, each);
      }
    }
    out.end_object();
    return;
  }
  auto const type = declared.get<std::string_view>().value_or("");
  if (type == "string") {
    out.value(std::string_view{"x"});
  } else if (type == "number") {
    out.value(std::int64_t{1});
  } else if (type == "boolean") {
    out.value(true);
  } else if (type == "array") {
    out.begin_array().end_array();
  } else if (type == "null") {
    out.null();
  } else {
    out.begin_object().end_object();
  }
}

auto default_input(std::string_view contract) -> std::string {
  auto const document = json::document::parse(contract);
  auto       out      = json::writer{};
  out.begin_object();
  if (document) {
    if (auto const required = document->root().at_key("required").and_then([](json::value v) { return v.get_object(); })) {
      for (auto const [name, declared] : *required) {
        out.key(name);
        field_value(out, declared);
      }
    }
  }
  out.end_object();
  return out.finish().value_or("{}");
}

void empty_stream(json::writer& out, std::string_view name) {
  out.key(name).begin_object();
  out.key("text").value(std::string_view{}).key("truncated").value(false).key("lossy").value(false);
  out.key("bytes").value(std::int64_t{0}).end_object();
}

auto default_result(std::string_view type, std::string_view input) -> std::string {
  auto const document = json::document::parse(input);
  auto const given    = [&](std::string_view key) -> std::optional<json::value> {
    if (!document) {
      return std::nullopt;
    }
    if (auto const member = document->root().at_key(key)) {
      return *member;
    }
    return std::nullopt;
  };
  auto const commit = std::string(40, '0');
  auto       out    = json::writer{};
  out.begin_object();
  if (type.starts_with("centurion.check@")) {
    out.key("name").null().key("passed").value(true).key("exit_status").value(std::int64_t{0}).key("signal").null();
    out.key("timed_out").value(false);
    empty_stream(out, "stdout");
    empty_stream(out, "stderr");
  } else if (type.starts_with("centurion.commit@")) {
    out.key("step_key").value(given("step_key") ? given("step_key")->get<std::string_view>().value_or("") : "");
    out.key("commit").value(commit).key("branch").null().key("created").value(true);
  } else if (type.starts_with("centurion.agent@")) {
    out.key("outcome").value("completed").key("answer").value(std::string_view{}).key("cost_usd").value(std::int64_t{0});
    out.key("vendor").value(given("vendor") ? given("vendor")->get<std::string_view>().value_or("claude") : "claude");
    if (auto const schema = given("schema")) {
      out.key("structured");
      instance(out, *schema);
    }
  } else if (type.starts_with("centurion.turn@")) {
    out.key("outcome").value("completed").key("stop_reason").value("end_turn");
    out.key("content").begin_array().begin_object().key("type").value("text").key("text").value(std::string_view{});
    out.end_object().end_array().key("model_calls").begin_array().end_array();
    if (auto const schema = given("response_schema")) {
      out.key("structured");
      instance(out, *schema);
    }
  } else if (type.starts_with("centurion.publish-prepare@")) {
    out.key("publication_id").value(std::string(64, '0')).key("block").value(std::string_view{}).key("head").value(commit);
  } else if (type.starts_with("centurion.publish@")) {
    out.key("publication_id").value(std::string(64, '0')).key("pr_number").value(std::int64_t{1}).key("head").value(commit);
    out.key("node_id").value("x").key("url").value("x").key("branch").value("x").key("outcome").value("opened");
  } else if (type.starts_with("centurion.workspace@")) {
    out.key("files").begin_array().end_array();
  } else if (type.starts_with("centurion.store-read@")) {
    out.key("items").begin_array().end_array();
  }
  out.end_object();
  return out.finish().value_or("{}");
}

// @p over laid on @p base: an object member by member, anything else replaced.
void merged(json::writer& out, std::optional<json::value> base, json::value const& over) {
  auto const above = over.get_object();
  if (!base || !base->get_object() || !above) {
    out.value(over);
    return;
  }
  out.begin_object();
  for (auto const [key, value] : *base->get_object()) {
    if (!over.at_key(key)) {
      out.key(key).value(value);
    }
  }
  for (auto const [key, value] : *above) {
    out.key(key);
    auto const below = base->at_key(key);
    merged(out, below ? std::optional<json::value>{*below} : std::nullopt, value);
  }
  out.end_object();
}

auto overlay(std::string_view base, std::string_view over) -> std::string {
  auto const under = json::document::parse(base);
  auto const above = json::document::parse(over);
  if (!under || !above) {
    return std::string{over};
  }
  auto out = json::writer{};
  merged(out, under->root(), above->root());
  return out.finish().value_or(std::string{over});
}

// ---------------------------------------------------------------------------
// the stand-ins

struct asked_gate {
  std::string              name_;
  std::vector<std::string> answers_;
};

// What the stand-ins of one case share. They run one at a time on the rehearsal's one thread, while the calling thread
// waits in a pass; it reads and writes this only between passes, when nothing is in flight.
struct stage {
  scripted_case const*                                       case_{};
  std::map<std::string, std::size_t, std::less<>>            used_;
  std::map<std::pair<std::string, std::string>, asked_gate>  gates_;   // by run and key
  std::map<std::pair<std::string, std::string>, std::string> rows_;    // the stored answer of a question
  std::map<std::string, std::string, std::less<>>            records_; // a gate's name, by run and key
  std::map<std::string, std::vector<own_step>, std::less<>>  steps_;   // each bundle's own steps, by `name@version`
  std::set<std::string, std::less<>>                         called_;  // the types of the activities the case's runs called
  std::mutex                                                 mutex_;   // bundles' own steps are asked about on other threads
  std::vector<std::string>                                   warnings_;

  auto next(std::string_view family, std::string const& pattern, std::size_t count) -> std::size_t {
    auto& used = used_[std::format("{}\n{}", family, pattern)];
    return std::min(used++, count - 1);
  }
};

class stand_in final : public ext::activity_handler {
  std::shared_ptr<stage> _stage;

public:
  explicit stand_in(std::shared_ptr<stage> shared) : _stage(std::move(shared)) {
  }

  auto execute(engine::async::task_scope& /*owned_work*/, engine::activity::activity_context context)
      -> engine::async::task<engine::activity::execution_result> override {
    auto const lock = std::scoped_lock{_stage->mutex_};
    co_return answer_of(context.claim_.activity_);
  }

  // What answers a step of @p bundle's own in the place of its code: a step that names a capability no step may call
  // fails as it would in a run; one that calls a capability, which a rehearsal does not have, or that the script answers,
  // is given that answer or the default. Nothing lets the code run.
  auto step(st::activity const& activity, std::string_view bundle, std::string_view name)
      -> std::optional<engine::activity::execution_result> {
    auto const lock = std::scoped_lock{_stage->mutex_};
    auto const scripted =
        _stage->case_ != nullptr && find_for(_stage->case_->answers_, activity.command_key_) != _stage->case_->answers_.end();
    auto calls = false;
    if (auto const steps = _stage->steps_.find(bundle); steps != _stage->steps_.end()) {
      auto const found = std::ranges::find(steps->second, name, &own_step::name_);
      if (found != steps->second.end()) {
        // An answer of the script stands in for the step, so it only warns.
        if (!found->refused_.empty() && !scripted) {
          return failed("not_in_bundle_step", std::format("step {}: {}", name, refused_to_steps(found->refused_)));
        }
        if (!found->named_.empty()) {
          auto line = std::format("step {} names {}: {}", name, found->named_, refused_to_steps(found->named_));
          if (!std::ranges::contains(_stage->warnings_, line)) {
            _stage->warnings_.push_back(std::move(line));
          }
        }
        calls = found->calls_;
      }
    }
    if (!scripted && !calls) {
      return std::nullopt;
    }
    return answer_of(activity);
  }

private:
  static auto failed(std::string const& code, std::string const& message) -> engine::activity::execution_result {
    auto out = json::writer{};
    out.begin_object().key("code").value(code).key("message").value(message);
    out.key("retryable").value(false).end_object();
    return {.status_        = engine::activity::execution_status::failed,
            .result_json_   = std::nullopt,
            .error_class_   = code,
            .error_message_ = message,
            .error_json_    = out.finish().value_or("{}"),
            .retry_after_   = std::nullopt};
  }

  auto answer_of(st::activity const& activity) -> engine::activity::execution_result {
    auto& shared = *_stage;
    shared.called_.insert(activity.activity_type_);
    auto const document = json::document::parse(activity.input_json_);
    auto       result   = default_result(activity.activity_type_, activity.input_json_);
    // The library records a gate before it asks it, and reads a question's answer back from the record.
    if (document && activity.activity_type_.starts_with("centurion.store@") && text_at(document->root(), "record") == "gate") {
      auto asked = asked_gate{};
      if (auto const value = document->root().at_key("value")) {
        asked.name_ = text_at(*value, "name").value_or("");
        if (auto const list = value->at_key("answers").and_then([](json::value v) { return v.get_array(); })) {
          for (auto const each : *list) {
            asked.answers_.emplace_back(each.get<std::string_view>().value_or(""));
          }
        }
      }
      shared.gates_[{activity.run_id_, text_at(document->root(), "key").value_or("")}] = std::move(asked);
    }
    if (document && activity.activity_type_.starts_with("centurion.store-read@") &&
        text_at(document->root(), "record") == "gate_answer") {
      for (auto const& [at, row] : shared.rows_) {
        if (at.first == activity.run_id_ && activity.command_key_ == at.second + ".answer") {
          result = row;
        }
      }
    }
    if (shared.case_ != nullptr) {
      auto const at = find_for(shared.case_->answers_, activity.command_key_);
      if (at != shared.case_->answers_.end()) {
        auto const& scripted = at->second[shared.next("answers", at->first, at->second.size())];
        if (scripted.fail_code_) {
          return failed(*scripted.fail_code_, scripted.fail_message_);
        }
        result = overlay(result, *scripted.result_);
      }
    }
    return {.status_        = engine::activity::execution_status::succeeded,
            .result_json_   = std::move(result),
            .error_class_   = {},
            .error_message_ = {},
            .error_json_    = std::nullopt,
            .retry_after_   = std::nullopt};
  }
};

auto capability_names(std::string_view list) -> std::vector<std::string> {
  auto names = std::vector<std::string>{};
  if (auto const document = json::document::parse(list)) {
    if (auto const array = document->root().get_array()) {
      for (auto const each : *array) {
        names.emplace_back(each.get<std::string_view>().value_or(""));
      }
    }
  }
  return names;
}

auto stand_ins(served const& host, std::shared_ptr<stage> const& shared, engine::async::executor& on)
    -> std::expected<std::shared_ptr<ext::registry>, std::string> {
  auto registry = std::make_shared<ext::registry>();
  for (auto const& each : host.activities_) {
    auto const descriptor = ext::activity_descriptor{.namespace_             = each.namespace_,
                                                     .name_                  = each.name_,
                                                     .contract_version_      = each.version_,
                                                     .input_schema_digest_   = each.input_schema_digest_,
                                                     .result_schema_digest_  = each.result_schema_digest_,
                                                     .result_nullable_       = true,
                                                     .effect_                = st::activity_effect::pure,
                                                     .required_capabilities_ = capability_names(each.required_capabilities_json_),
                                                     .max_concurrent_attempts_ = 1024};
    if (auto registered = registry->register_extension(
            descriptor, [shared] { return std::make_unique<stand_in>(shared); }, on);
        !registered) {
      return std::unexpected(std::string{registered.error().message()});
    }
    if (auto authorized = registry->authorize(descriptor.qualified_name(), descriptor.required_capabilities_); !authorized) {
      return std::unexpected(std::string{authorized.error().message()});
    }
  }
  return registry;
}

// ---------------------------------------------------------------------------
// the bundles

struct candidate {
  fs::path      directory_;
  std::string   manifest_; // as written
  std::string   name_;     // as it is installed: with its folder's prefix, when the folder declares one
  std::uint64_t version_{};
};

// The prefix the folder that holds @p directory declares, if it declares one.
auto prefix_of(fs::path const& directory) -> std::optional<std::string> {
  auto const text = read_text(directory.parent_path() / "workflows.json");
  if (!text) {
    return std::nullopt;
  }
  auto const document = json::document::parse(*text);
  if (!document) {
    return std::nullopt;
  }
  return text_at(document->root(), "prefix");
}

auto read_candidate(fs::path const& directory) -> std::expected<candidate, std::string> {
  auto const file = directory / manifest_file;
  auto const text = read_text(file);
  if (!text) {
    return std::unexpected(std::format("{} cannot be read", file.string()));
  }
  auto const document = json::document::parse(*text);
  if (!document) {
    return std::unexpected(std::format("{} is not JSON", file.string()));
  }
  auto const name    = text_at(document->root(), "name");
  auto const version = document->root().at_key("version").and_then([](json::value v) { return v.get<std::uint64_t>(); });
  if (!name || !version) {
    return std::unexpected(std::format("{} names no name and version", file.string()));
  }
  auto const prefix = prefix_of(directory);
  return candidate{.directory_ = directory,
                   .manifest_  = *text,
                   .name_      = prefix ? std::format("{}/{}", *prefix, *name) : *name,
                   .version_   = *version};
}

auto bundle_directories(fs::path const& directory) -> std::vector<fs::path> {
  auto status = std::error_code{};
  if (fs::exists(directory / manifest_file, status)) {
    return {directory};
  }
  auto found = std::vector<fs::path>{};
  for (auto walk = fs::directory_iterator{directory, status}; !status && walk != fs::directory_iterator{};
       walk.increment(status)) {
    auto ignored = std::error_code{};
    if (walk->is_directory(ignored) && fs::exists(walk->path() / manifest_file, ignored)) {
      found.push_back(walk->path());
    }
  }
  std::ranges::sort(found);
  return found;
}

} // namespace

namespace {

// What a step may not call today.
constexpr auto kept_from_steps = std::array<std::string_view, 3>{"turn.call", "agent.run", "git.publish"};

// A word, a string's content or a mark of a module's Lua; comments leave nothing.
struct lua_token {
  enum class kind : std::uint8_t { word, text, mark };
  kind             kind_;
  std::string_view value_;
};

// The level of the long bracket `[=*[` that @p source opens at @p at, or nothing.
auto long_bracket(std::string_view source, std::size_t at) -> std::optional<std::size_t> {
  if (at >= source.size() || source[at] != '[') {
    return std::nullopt;
  }
  auto const open = source.find_first_not_of('=', at + 1);
  if (open == std::string_view::npos || source[open] != '[') {
    return std::nullopt;
  }
  return open - at - 1;
}

auto lua_tokens(std::string_view source) -> std::vector<lua_token> {
  auto       out  = std::vector<lua_token>{};
  auto const word = [](char byte) {
    return byte == '_' || (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9');
  };
  // Where the long bracket of @p level that starts at @p at ends, and what it holds.
  auto const bracketed = [&](std::size_t at, std::size_t level) {
    auto const close = std::format("]{}]", std::string(level, '='));
    auto const from  = at + level + 2;
    auto const end   = std::min(source.find(close, from), source.size());
    return std::pair{source.substr(from, end - from), std::min(end + close.size(), source.size())};
  };
  for (auto at = std::size_t{0}; at < source.size();) {
    auto const byte = source[at];
    if (source.substr(at).starts_with("--")) {
      if (auto const level = long_bracket(source, at + 2)) {
        at = bracketed(at + 2, *level).second;
      } else {
        at = std::min(source.find('\n', at), source.size());
      }
    } else if (auto const level = long_bracket(source, at)) {
      auto const [held, end] = bracketed(at, *level);
      out.push_back({lua_token::kind::text, held});
      at = end;
    } else if (byte == '"' || byte == '\'') {
      auto end = at + 1;
      while (end < source.size() && source[end] != byte && source[end] != '\n') {
        end += source[end] == '\\' ? 2 : 1;
      }
      end = std::min(end, source.size());
      out.push_back({lua_token::kind::text, source.substr(at + 1, end - at - 1)});
      at = end + 1;
    } else if (word(byte)) {
      auto end = at;
      while (end < source.size() && word(source[end])) {
        ++end;
      }
      out.push_back({lua_token::kind::word, source.substr(at, end - at)});
      at = end;
    } else if (byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n') {
      ++at;
    } else {
      // `..` is not the `.` of a member.
      auto const length = byte == '.' ? std::min(source.find_first_not_of('.', at), source.size()) - at : std::size_t{1};
      out.push_back({lua_token::kind::mark, source.substr(at, length)});
      at += length;
    }
  }
  return out;
}

// The capability no step may call that @p tokens call as `capability.call("name", ...)`, written so and no other way.
auto called_outright(std::span<lua_token const> tokens) -> std::string_view {
  auto const is = [&](std::size_t at, lua_token::kind kind, std::string_view value) {
    return tokens[at].kind_ == kind && tokens[at].value_ == value;
  };
  for (auto at = std::size_t{0}; at + 5 < tokens.size(); ++at) {
    using enum lua_token::kind;
    auto const member = at > 0 && (is(at - 1, mark, ".") || is(at - 1, mark, ":"));
    if (!member && is(at, word, "capability") && is(at + 1, mark, ".") && is(at + 2, word, "call") && is(at + 3, mark, "(") &&
        tokens[at + 4].kind_ == text && std::ranges::contains(kept_from_steps, tokens[at + 4].value_) &&
        (is(at + 5, mark, ",") || is(at + 5, mark, ")"))) {
      return tokens[at + 4].value_;
    }
  }
  return {};
}

auto quoted(std::string_view source, std::string_view word) -> bool {
  return source.contains(std::format("\"{}\"", word)) || source.contains(std::format("'{}'", word));
}

} // namespace

auto refused_to_steps(std::string_view capability) -> std::string {
  return std::format("{} can't be called from a bundle's own step today", capability);
}

auto own_steps(std::filesystem::path const& directory, std::string_view manifest) -> std::vector<own_step> {
  auto       found    = std::vector<own_step>{};
  auto const document = json::document::parse(manifest);
  if (!document) {
    return found;
  }
  if (auto const list = document->root().at_key("activities").and_then([](json::value v) { return v.get_array(); })) {
    for (auto const each : *list) {
      found.push_back({.name_    = text_at(each, "name").value_or(""),
                       .module_  = text_at(each, "module").value_or(""),
                       .calls_   = false,
                       .refused_ = {},
                       .named_   = {}});
    }
  }
  if (found.empty()) {
    return found;
  }
  auto const modules = rt::read_lua_modules(directory, directory / text_at(document->root(), "entry").value_or(""));
  if (!modules) {
    return found;
  }
  for (auto& step : found) {
    auto seen = std::set<std::string_view>{};
    auto next = std::vector<std::string_view>{step.module_};
    while (!next.empty()) {
      auto const wanted = next.back();
      next.pop_back();
      auto const at = std::ranges::find(*modules, wanted, &st::definition_module::name_);
      if (at == modules->end() || !seen.insert(wanted).second) {
        continue;
      }
      step.calls_       = step.calls_ || at->source_.contains("capability");
      auto const tokens = lua_tokens(at->source_);
      // A call in a module the step requires may stand in a function it never runs: that is only named.
      if (wanted == step.module_) {
        step.refused_ = called_outright(tokens);
      }
      for (auto const& token : tokens) {
        if (step.named_.empty() && token.kind_ == lua_token::kind::text && std::ranges::contains(kept_from_steps, token.value_)) {
          step.named_ = token.value_;
        }
      }
      for (auto const& other : *modules) {
        if (quoted(at->source_, other.name_)) {
          next.push_back(other.name_);
        }
      }
    }
    if (!step.refused_.empty()) {
      step.named_ = step.refused_;
    }
  }
  return found;
}

namespace {

// The manifest a bundle is rehearsed under: the current form whatever form it is written in, naming every bundle there is
// as a child, so that the engine refuses none and the listed ones can be compared with those taken.
auto rehearsal_manifest(candidate const& bundle, std::span<std::string const> children, std::span<std::string const> holds)
    -> std::string {
  auto const document = json::document::parse(bundle.manifest_);
  auto const root     = document->root();
  auto       out      = json::writer{};
  auto const copy     = [&](std::string_view key, std::string_view from, std::string_view fallback,
                            json::value_type type = json::value_type::object) {
    out.key(key);
    if (auto const member = root.at_key(from); member && member->type() == type) {
      out.value(*member);
    } else if (auto const written = json::document::parse(fallback)) {
      out.value(written->root());
    }
  };
  out.begin_object().key("schema_version").value(std::int64_t{2}).key("name").value(bundle.name_);
  out.key("version").value(bundle.version_);
  for (auto const key : {"entry", "lua_version", "engine_version"}) {
    out.key(key).value(text_at(root, key).value_or(""));
  }
  copy("input_contract", "input_contract", "{}");
  copy("output_contract", "output_contract", R"({"required":{}})");
  out.key("needs").begin_array();
  auto named = std::vector<std::string_view>{};
  if (auto const list =
          root.at_key(root.at_key("needs") ? "needs" : "grants").and_then([](json::value v) { return v.get_array(); })) {
    for (auto const each : *list) {
      named.push_back(each.at_key("capability").and_then([](json::value v) { return v.get<std::string_view>(); }).value_or(""));
      out.value(each);
    }
  }
  for (auto const& held : holds) {
    if (!std::ranges::contains(named, std::string_view{held})) {
      out.begin_object().key("capability").value(held).end_object();
    }
  }
  out.end_array();
  copy("pools", "pools", "{}");
  copy("options", "options", "{}");
  if (auto const own = root.at_key("activities")) {
    out.key("activities").value(*own);
  }
  out.key("authorized_principals").begin_array().value(principal).end_array();
  out.key("purpose").value("rehearsal").key("requires").begin_array().end_array();
  out.key("steps").begin_array().end_array().key("gates").begin_array().end_array();
  out.key("slots").begin_array().end_array();
  out.key("effects").begin_object().key("writes").begin_array().end_array().key("never").begin_array().end_array();
  out.end_object();
  // A bare child name means the version the manifest lists, so where this one lists a name, only its versions of it are
  // listed here; a name it does not list is listed at every version there is.
  auto own = std::vector<std::string_view>{};
  if (auto const list = root.at_key("children").and_then([](json::value v) { return v.get_array(); })) {
    for (auto const each : *list) {
      own.push_back(each.get<std::string_view>().value_or(""));
    }
  }
  auto const name_of = [](std::string_view reference) { return reference.substr(0, reference.rfind('@')); };
  out.key("children").begin_array();
  for (auto const& child : children) {
    if (!std::ranges::contains(own, std::string_view{child}) &&
        std::ranges::any_of(own, [&](std::string_view each) { return name_of(each) == name_of(child); })) {
      continue;
    }
    out.value(child);
  }
  out.end_array().end_object();
  return out.finish().value_or("{}");
}

auto install(rt::runtime& host, candidate const& bundle, std::span<std::string const> children,
             std::span<std::string const> holds = {}) -> std::expected<void, std::string> {
  auto const failed = [&](std::string_view why) {
    return std::unexpected(std::format("{}: {}", bundle.directory_.string(), why));
  };
  auto manifest = rt::parse_bundle_manifest(rehearsal_manifest(bundle, children, holds));
  if (!manifest) {
    auto why = std::string{manifest.error().message()};
    if (why.contains("contract") && why.contains("has an unknown key")) {
      why += std::format("; remove it; a contract has only schema_version, additional_properties and required{}",
                         why.contains("output contract") ? " and states" : "");
    }
    return failed(why);
  }
  auto       status   = std::error_code{};
  auto const entry    = bundle.directory_ / manifest->entry_;
  auto const relative = fs::canonical(entry, status).lexically_relative(fs::canonical(bundle.directory_, status));
  auto const source   = read_text(entry);
  if (status || !source || relative.empty() || *relative.begin() == "..") {
    return failed(std::format("entry '{}' is not a file of the bundle", manifest->entry_));
  }
  manifest->source_                = *source;
  manifest->source_sha256_         = crypto::sha256_hex(manifest->source_);
  manifest->input_contract_sha256_ = crypto::sha256_hex(manifest->input_contract_json_);
  if (rt::loads_modules(manifest->engine_version_)) {
    auto modules = rt::read_lua_modules(bundle.directory_, entry);
    if (!modules) {
      return failed(modules.error().message());
    }
    manifest->modules_ = std::move(*modules);
  }
  auto const installed = rt::install_bundle(
      host.bundles(), std::move(*manifest), [&host] { return host.new_identifier(); }, rt::utc_now(), host.lua_modules());
  if (!installed) {
    return failed(installed.error().message());
  }
  return {};
}

// ---------------------------------------------------------------------------
// one case

// The limits of a case, held by the case's own database: past any of them no history can be written, which ends a pass
// that would otherwise go on for ever, as when every run starts another.
class limits {
  st::sqlite::database                  _database;
  std::chrono::steady_clock::time_point _until;

  explicit limits(st::sqlite::database database)
      : _database(std::move(database)), _until(std::chrono::steady_clock::now() + max_seconds) {
  }

  [[nodiscard]] auto holds(std::string_view condition) const -> bool {
    // The insert fails its check where the condition is true.
    return !st::sqlite::execute_sql(
        _database.native_handle(),
        std::format("INSERT INTO temp.rehearsal_probe SELECT ({}); DELETE FROM temp.rehearsal_probe;", condition),
        "reading a rehearsal's limit");
  }

public:
  static auto set(fs::path const& file) -> std::expected<limits, std::string> {
    auto database = st::sqlite::database::open({.path_ = file, .create_ = false});
    if (!database) {
      return std::unexpected(std::string{database.error().message()});
    }
    auto const statement = std::format(
        "CREATE TEMP TABLE rehearsal_probe(past INTEGER CHECK (past = 0));"
        "CREATE TRIGGER rehearsal_limit BEFORE INSERT ON workflow_events "
        "WHEN (SELECT count(*) FROM workflow_events) >= {} OR (SELECT count(*) FROM workflow_runs) > {} "
        "OR unixepoch('now') > {} "
        "BEGIN SELECT RAISE(ABORT, 'rehearsal_limit'); END;",
        max_events, max_runs,
        std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now() + max_seconds).time_since_epoch().count());
    if (auto made = st::sqlite::execute_sql(database->native_handle(), statement, "setting a rehearsal's limits"); !made) {
      return std::unexpected(std::string{made.error().message()});
    }
    return limits{std::move(*database)};
  }

  // Which limit the case is past, if any.
  [[nodiscard]] auto passed() const -> std::optional<std::string> {
    if (holds(std::format("(SELECT count(*) FROM workflow_runs) >= {}", max_runs))) {
      return std::format("{} runs", max_runs);
    }
    if (holds(std::format("(SELECT count(*) FROM workflow_events) >= {}", max_events - 8))) {
      return std::format("{} events of history", max_events);
    }
    if (std::chrono::steady_clock::now() >= _until) {
      return std::format("{} seconds", max_seconds.count());
    }
    return std::nullopt;
  }
};

auto status_name(st::run_status status) -> std::string {
  switch (status) {
  case st::run_status::completed:
    return "completed";
  case st::run_status::failed:
    return "failed";
  case st::run_status::cancelled:
    return "cancelled";
  case st::run_status::nondeterministic:
    return "nondeterministic";
  default:
    return "waiting";
  }
}

// The answer a scripted word means to the gate that asked, as the engine is answered.
auto gate_response(stage& shared, st::interaction const& pending) -> std::string {
  auto const at       = shared.gates_.find({pending.run_id_, pending.command_key_});
  auto const asked    = at == shared.gates_.end() ? asked_gate{.name_ = pending.command_key_, .answers_ = {}} : at->second;
  auto const question = !asked.answers_.empty() && asked.answers_.front() == "answer";
  auto       chosen   = std::optional<std::string>{};
  if (shared.case_ != nullptr) {
    auto const scripted = find_for(shared.case_->gates_, asked.name_);
    if (scripted != shared.case_->gates_.end()) {
      chosen = scripted->second[shared.next("gates", scripted->first, scripted->second.size())];
    }
  }
  auto word = chosen.value_or(question && asked.answers_.size() > 1 ? asked.answers_[1] : question ? "yes" : "approve");
  auto out  = json::writer{};
  if (question) {
    auto const free = asked.answers_.size() == 1;
    out.begin_object().key("items").begin_array().begin_object();
    out.key("key").value(pending.command_key_ + "/rehearsal").key("value").begin_object();
    out.key("decision").value(free ? std::string{"answer"} : word).key("reason").value(free ? word : std::string{});
    out.key("by").value(principal).key("interaction_id").value(pending.id_);
    out.end_object().end_object().end_array().end_object();
    shared.rows_[{pending.run_id_, pending.command_key_}] = out.finish().value_or("{}");
    auto reply                                            = json::writer{};
    reply.begin_object().key("decision").value("answer").key("interaction_id").value(pending.id_);
    reply.key("answer_id").value("rehearsal").end_object();
    return reply.finish().value_or("{}");
  }
  if (word == "revise") {
    out.begin_object().key("decision").value("revise").key("batch").value(std::string(64, '0'));
    out.end_object();
    return out.finish().value_or("{}");
  }
  return word;
}

auto answer_pending(rt::runtime& host, stage& shared, st::interaction const& pending, st::timestamp now)
    -> std::expected<void, std::string> {
  auto const response = json_string(gate_response(shared, pending));
  auto const digest   = crypto::sha256_hex(response);
  auto const answered = host.interactions().answer(st::interaction_answer_request{
      .lineage_ref_           = std::nullopt,
      .interaction_id_        = pending.id_,
      .response_json_         = response,
      .response_sha256_       = digest,
      .expected_run_sequence_ = std::nullopt,
      .event_id_              = host.new_identifier(),
      .correlation_id_        = pending.id_,
      .answered_at_           = now,
      .request_               = st::request_identity{.scope_            = std::string{principal},
                                                     .key_              = host.new_identifier(),
                                                     .operation_digest_ = crypto::sha256_hex(pending.id_ + digest)}});
  if (!answered) {
    return std::unexpected(std::string{answered.error().message()});
  }
  return {};
}

// The bundle a child run is, as `name@version`; the reference the script used when it resolved to none.
auto bundle_of(rt::runtime& host, std::optional<std::string> const& definition, std::string const& reference) -> std::string {
  if (definition) {
    if (auto const found = host.workflows().definition(*definition); found && *found) {
      return std::format("{}@{}", (**found).name_, (**found).version_);
    }
  }
  return reference;
}

// What the root run took, in the order its history records it.
auto collect(rt::runtime& host, stage const& shared, std::string_view run_id, case_record& out)
    -> std::expected<void, std::string> {
  auto const history = host.workflows().events(run_id);
  if (!history) {
    return std::unexpected(std::string{history.error().message()});
  }
  auto const root    = std::string{run_id};
  auto const gate_at = [&](std::string const& key) { return shared.gates_.find({root, key}); };
  auto const started = [&](std::string const& bundle) {
    if (!std::ranges::contains(out.children_, bundle)) {
      out.children_.push_back(bundle);
    }
  };
  for (auto const& event : *history) {
    auto const key = event.command_key_.value_or("");
    if (event.event_type_ == "activity.scheduled" && event.activity_id_) {
      auto const activity = host.activities().find(*event.activity_id_);
      if (!activity || !*activity) {
        return std::unexpected("a scheduled activity cannot be read");
      }
      // The calls the library makes to record a gate and its answer are the gate's, not steps of their own.
      auto const dot = key.rfind('.');
      if (dot != std::string::npos && gate_at(key.substr(0, dot)) != shared.gates_.end() &&
          (key.ends_with(".record") || key.ends_with(".answer") || key.ends_with(".settled"))) {
        continue;
      }
      if (key.ends_with(".notes") && key.starts_with("phase-") &&
          (**activity).activity_type_.starts_with("centurion.store-read@")) {
        continue;
      }
      auto       kind  = activity_kind;
      auto const type  = (**activity).activity_type_;
      auto const needs = shared.records_.find(type);
      if (needs != shared.records_.end()) {
        kind = needs->second == exec_kind ? exec_kind : needs->second == model_kind ? model_kind : activity_kind;
      }
      out.steps_.push_back({.key_ = key, .kind_ = std::string{kind}, .bundle_ = {}});
    } else if (event.event_type_ == "interaction.requested") {
      auto const asked = gate_at(key);
      auto const name  = asked == shared.gates_.end() ? key : asked->second.name_;
      auto const question =
          asked != shared.gates_.end() && !asked->second.answers_.empty() && asked->second.answers_.front() == "answer";
      out.steps_.push_back({.key_ = name, .kind_ = std::string{gate_kind}, .bundle_ = {}});
      out.gates_.push_back({.name_ = name, .kind_ = question ? "question" : "approval"});
    } else if (event.event_type_ == "children.requested") {
      auto const items = host.workflows().child_items(run_id, key);
      if (!items) {
        return std::unexpected(std::string{items.error().message()});
      }
      auto bundles = std::vector<std::string>{};
      for (auto const& item : *items) {
        auto const bundle = bundle_of(host, item.definition_id_, item.workflow_ref_);
        if (!std::ranges::contains(bundles, bundle)) {
          bundles.push_back(bundle);
        }
        started(bundle);
        if (item.refusal_json_) {
          out.failure_ += std::format("child {} was not started: {}\n", item.workflow_ref_, *item.refusal_json_);
        }
      }
      for (auto const& bundle : bundles) {
        out.steps_.push_back({.key_ = key, .kind_ = std::string{child_kind}, .bundle_ = bundle});
      }
    } else if (event.event_type_ == "child.started") {
      auto const payload = json::document::parse(event.payload_json_);
      if (!payload) {
        return std::unexpected("a child start cannot be read");
      }
      auto const reference = text_at(payload->root(), "workflow").value_or("");
      auto const bundle    = bundle_of(host, text_at(payload->root(), "definition_id"), reference);
      started(bundle);
      out.steps_.push_back({.key_ = key, .kind_ = std::string{child_kind}, .bundle_ = bundle});
    }
  }
  return {};
}

auto run_case(rt::runtime& host, stage& shared, limits const& bounds, scripted_case const& each, candidate const& target,
              std::string const& input_contract, std::size_t index) -> std::expected<case_record, std::string> {
  shared.case_ = &each;
  shared.used_.clear();
  shared.gates_.clear();
  shared.rows_.clear();
  shared.called_.clear();
  auto out           = case_record{.name_     = each.name_,
                                   .expected_ = each.ends_,
                                   .ended_    = "not started",
                                   .failure_  = {},
                                   .steps_    = {},
                                   .gates_    = {},
                                   .children_ = {}};
  out.expected_code_ = each.code_;
  auto const run     = rt::start_bundle_run(host, {.name_        = target.name_,
                                                   .version_     = target.version_,
                                                   .input_json_  = each.input_ ? *each.input_ : default_input(input_contract),
                                                   .principal_   = std::string{principal},
                                                   .request_key_ = std::format("case-{}", index),
                                                   .budget_      = {.input_bytes_          = std::uint64_t{1} << 28U,
                                                                    .result_bytes_         = std::uint64_t{1} << 28U,
                                                                    .evidence_bytes_       = std::uint64_t{1} << 28U,
                                                                    .activity_concurrency_ = 64U,
                                                                    .attempt_ceiling_      = 4096U,
                                                                    .run_deadline_         = std::chrono::hours{24}}});
  if (!run) {
    out.failure_ = std::string{run.error().message()};
    return out;
  }
  // The clock stands still until only a timer is left, so a sleep or a retry's wait takes no time.
  auto now  = rt::utc_now();
  auto end  = std::optional<st::run_status>{};
  auto past = std::optional<std::string>{};
  for (auto pass = 0; !past; ++pass) {
    if (pass == max_passes) {
      past = std::format("{} passes", max_passes);
      break;
    }
    auto const report = host.drain([&now] { return now; });
    past              = bounds.passed();
    if (past) {
      break;
    }
    if (!report) {
      return std::unexpected(std::string{report.error().message()});
    }
    auto const current = host.workflows().run(run->id_);
    if (!current || !*current) {
      return std::unexpected("the rehearsal's run cannot be read");
    }
    auto const status = (**current).status_;
    if (status_name(status) != "waiting") {
      end = status;
      out.failure_ += (**current).error_json_.value_or("");
      if (auto const error = json::document::parse((**current).error_json_.value_or("{}"))) {
        out.code_ = text_at(error->root(), "code").value_or("");
      }
      break;
    }
    auto const pending = host.interactions().pending_for_recovery(100);
    if (!pending) {
      return std::unexpected(std::string{pending.error().message()});
    }
    if (!pending->empty()) {
      for (auto const& waiting : *pending) {
        if (auto answered = answer_pending(host, shared, waiting, now); !answered) {
          past = bounds.passed();
          if (!past) {
            return std::unexpected(std::move(answered.error()));
          }
          break;
        }
      }
      continue;
    }
    if (report->next_deadline_) {
      now = std::max(now, *report->next_deadline_) + std::chrono::milliseconds{1};
      continue;
    }
    break;
  }
  out.ended_ = past ? std::string{unfinished} : end ? status_name(*end) : "waiting";
  if (past) {
    out.failure_ = std::format("did not end after {}", *past);
  } else if (!end) {
    out.failure_ += "nothing can move the run: it waits for a signal or does not finish";
  } else if (out.failure_.contains("must be a JSON object")) {
    out.failure_ +=
        "\nthe workflow returns something other than an object: write workflow.complete(json.encode({ result = value })), "
        "with json.array(value) for a list that may be empty";
  }
  auto const unused = [&](std::string_view family, auto const& scripted) {
    for (auto const& [key, list] : scripted) {
      auto const used = shared.used_.find(std::format("{}\n{}", family, key));
      if (!past && (used == shared.used_.end() || used->second < list.size())) {
        out.unused_.push_back(std::format("{}.{}", family, key));
      }
    }
  };
  unused("answers", each.answers_);
  unused("gates", each.gates_);
  if (auto collected = collect(host, shared, run->id_, out); !collected) {
    return std::unexpected(std::move(collected.error()));
  }
  return out;
}

// ---------------------------------------------------------------------------
// comparing

struct listed_entry {
  std::string name_;
  std::string kind_{};
  std::string bundle_{};
  bool        repeats_{};
  bool        reached_{};
};

auto entries(json::value const& root, std::string_view field, std::string_view name_key) -> std::vector<listed_entry> {
  auto out = std::vector<listed_entry>{};
  if (auto const list = root.at_key(field).and_then([](json::value v) { return v.get_array(); })) {
    for (auto const each : *list) {
      out.push_back({.name_    = text_at(each, name_key).value_or(""),
                     .kind_    = text_at(each, "kind").value_or(""),
                     .bundle_  = text_at(each, "bundle").value_or(""),
                     .repeats_ = each.at_key("repeats").has_value()});
    }
  }
  return out;
}

// The entries that cover @p taken, each marked reached.
auto take(std::vector<listed_entry>& listed, std::string_view taken) -> std::vector<listed_entry const*> {
  auto found = std::vector<listed_entry const*>{};
  for (auto& each : listed) {
    if (covers(each.name_, each.repeats_, taken)) {
      each.reached_ = true;
      found.push_back(&each);
    }
  }
  return found;
}

// Whether @p taken is not the listed step or a numbered one of it, but a key below a numbered one.
auto below(std::string_view listed, std::string_view taken) -> bool {
  auto const prefix = std::string{listed} + "-*";
  return !matches(listed, taken) && matches(prefix + ".*", taken);
}

// Whether `name@version` is the bundle a step names, which may leave the version out.
auto is_bundle(std::string_view named, std::string_view taken) -> bool {
  return named == taken || (!named.contains('@') && taken.substr(0, taken.rfind('@')) == named);
}

void add_once(std::vector<std::string>& to, std::string line) {
  if (!std::ranges::contains(to, line)) {
    to.push_back(std::move(line));
  }
}

} // namespace

auto covers(std::string_view listed, bool repeats, std::string_view taken) -> bool {
  return matches(listed, taken) || (repeats && !taken.ends_with('-') && matches(std::string{listed} + "-*", taken));
}

auto unmet(case_record const& each) -> std::vector<std::string> {
  auto out = std::vector<std::string>{};
  if (each.ended_ == "failed" && each.expected_ == "failed" && !each.expected_code_.empty() &&
      each.code_ != each.expected_code_) {
    out.push_back(std::format("ended with code {}, not {}", each.code_, each.expected_code_));
  }
  for (auto const& answer : each.unused_) {
    out.push_back(std::format("leaves {} unused", answer));
  }
  return out;
}

auto rehearse(std::filesystem::path const& folder, std::optional<std::string> const& script,
              std::span<std::filesystem::path const> with, served const& host, std::filesystem::path const& scratch)
    -> std::expected<record, std::string> {
  auto status    = std::error_code{};
  auto directory = fs::canonical(folder, status);
  if (status) {
    return std::unexpected(std::format("{} is not a bundle directory", folder.string()));
  }
  auto const target = read_candidate(directory);
  if (!target) {
    return std::unexpected(target.error());
  }
  auto cases = std::vector<scripted_case>{};
  auto holds = std::vector<std::string>{};
  if (script) {
    auto parsed = parse_script(*script);
    if (!parsed) {
      return std::unexpected(std::move(parsed.error()));
    }
    cases = std::move(parsed->cases_);
    holds = std::move(parsed->holds_);
  } else {
    cases.push_back({.name_ = "defaults", .input_ = {}, .ends_ = "completed", .code_ = {}, .answers_ = {}, .gates_ = {}});
  }

  // The bundles a child run may name: those beside this one, and those of each directory given.
  auto others = std::vector<candidate>{};
  auto places = bundle_directories(directory.parent_path());
  for (auto const& each : with) {
    auto const real = fs::canonical(each, status);
    if (status || bundle_directories(real).empty()) {
      return std::unexpected(std::format("{} holds no bundle", each.string()));
    }
    std::ranges::copy(bundle_directories(real), std::back_inserter(places));
  }
  auto names = std::vector<std::string>{std::format("{}@{}", target->name_, target->version_)};
  for (auto const& place : places) {
    auto found = read_candidate(place);
    if (!found) {
      continue;
    }
    auto const reference = std::format("{}@{}", found->name_, found->version_);
    if (!std::ranges::contains(names, reference)) {
      names.push_back(reference);
      others.push_back(std::move(*found));
    }
  }

  auto shared = std::make_shared<stage>();
  // A thread of its own: a pass does not return while an attempt waits to run.
  auto executor = engine::async::thread_executor{};
  for (auto const& each : host.activities_) {
    auto const needs                       = capability_names(each.required_capabilities_json_);
    auto const has                         = [&](std::string_view name) { return std::ranges::contains(needs, name); };
    shared->records_[each.qualified_name_] = std::string{has("process.exec")                    ? exec_kind
                                                         : has("agent.run") || has("turn.call") ? model_kind
                                                                                                : activity_kind};
  }
  auto registry = stand_ins(host, shared, executor);
  if (!registry) {
    return std::unexpected(std::move(registry.error()));
  }
  // Every pool a bundle names, at its largest: a rehearsal never waits for one.
  auto       pools     = std::vector<st::pool_definition>{};
  auto const add_pools = [&pools](std::string_view manifest) {
    auto const document = json::document::parse(manifest);
    if (!document) {
      return;
    }
    if (auto const named = document->root().at_key("pools").and_then([](json::value v) { return v.get_object(); })) {
      for (auto const [pool, slots] : *named) {
        if (!std::ranges::contains(pools, std::string{pool}, &st::pool_definition::name_)) {
          pools.push_back({.name_ = std::string{pool}, .capacity_ = st::max_pool_slots});
        }
      }
    }
  };
  add_pools(target->manifest_);
  for (auto const& each : others) {
    add_pools(each.manifest_);
  }
  auto const contract = [&] {
    auto const document = json::document::parse(target->manifest_);
    auto const member   = document->root().at_key("input_contract");
    return member ? minified(*member) : std::string{"{}"};
  }();
  auto done = record{.cases_ = {}, .defaults_ = !script, .held_ = {}};
  // What only the script gives this bundle: its own manifest does not ask for it.
  auto const own = json::document::parse(target->manifest_);
  for (auto const& held : holds) {
    auto const list  = own->root().at_key(own->root().at_key("needs") ? "needs" : "grants").and_then([](json::value v) {
      return v.get_array();
    });
    auto       named = false;
    if (list) {
      for (auto const need : *list) {
        named = named || text_at(need, "capability") == held;
      }
    }
    if (!named) {
      done.held_.push_back(held);
    }
  }
  shared->steps_[std::format("{}@{}", target->name_, target->version_)] = own_steps(target->directory_, target->manifest_);
  for (auto const& each : others) {
    shared->steps_[std::format("{}@{}", each.name_, each.version_)] = own_steps(each.directory_, each.manifest_);
  }
  // A database for each case: what an earlier one left open is not answered or counted by the next.
  for (auto index = std::size_t{0}; index < cases.size(); ++index) {
    auto const database = scratch / std::format("case-{}.db", index);
    auto       options  = rt::runtime_options{.database_    = {.path_ = database.string()},
                                              .extensions_  = *registry,
                                              .worker_id_   = std::string{principal},
                                              .lua_modules_ = host.modules_,
                                              .pools_       = pools};
    // A bundle's own step runs for real, so its rule is tried, unless the script or its capability calls say otherwise.
    options.runs_bundle_activities_ = true;
    // A step is its bundle's, not its name's: the run that asks says which. A rehearsal drains on this thread, where the
    // stand-in is asked too, so it may read the runtime.
    rt::runtime* running              = nullptr;
    options.bundle_activity_stand_in_ = [shared, &running](rt::bundle_activity_attempt const& asked) {
      auto const& activity = asked.context_.claim_.activity_;
      auto        bundle   = std::string{};
      if (auto const run = running->workflows().run(activity.run_id_); run && *run) {
        bundle = bundle_of(*running, (**run).definition_id_, "");
      }
      return stand_in{shared}.step(activity, bundle, asked.name_);
    };
    auto opened = rt::runtime::open(std::move(options));
    if (!opened) {
      return std::unexpected(std::string{opened.error().message()});
    }
    auto& runtime = *opened;
    running       = &runtime;
    if (auto installed = install(runtime, *target, names, holds); !installed) {
      return std::unexpected(std::move(installed.error()));
    }
    // A neighbour that cannot be installed matters only to a case that starts it, which then says it was not found.
    for (auto const& each : others) {
      static_cast<void>(install(runtime, each, names));
    }
    auto const bounds = limits::set(database);
    if (!bounds) {
      return std::unexpected(bounds.error());
    }
    auto one = run_case(runtime, *shared, *bounds, cases[index], *target, contract, index);
    if (!one) {
      return std::unexpected(std::move(one.error()));
    }
    one->activities_.assign(shared->called_.begin(), shared->called_.end());
    done.cases_.push_back(std::move(*one));
  }
  done.warnings_ = shared->warnings_;
  return done;
}

auto compare(std::string_view manifest, record const& done) -> differences {
  auto out      = differences{};
  auto document = json::document::parse(manifest);
  if (!document) {
    out.broken_.emplace_back("the manifest is not JSON");
    return out;
  }
  auto const root     = document->root();
  auto       steps    = entries(root, "steps", "id");
  auto       gates    = entries(root, "gates", "name");
  auto       children = std::vector<listed_entry>{};
  if (auto const list = root.at_key("children").and_then([](json::value v) { return v.get_array(); })) {
    for (auto const each : *list) {
      children.push_back({.name_ = std::string{each.get<std::string_view>().value_or("")}});
    }
  }
  for (auto const& each : done.cases_) {
    if (each.ended_ == unfinished) {
      // What it took is whatever it had done when it was stopped, often thousands of keys.
      out.broken_.push_back(std::format("case {} {}", each.name_, each.failure_));
      continue;
    }
    if (each.ended_ != each.expected_) {
      out.broken_.push_back(std::format("case {} ended {}, not {}: {}", each.name_, each.ended_, each.expected_, each.failure_));
    }
    for (auto const& line : unmet(each)) {
      out.broken_.push_back(std::format("case {} {}", each.name_, line));
    }
    for (auto const& taken : each.steps_) {
      auto const found = take(steps, taken.key_);
      // A gate is held to the list of gates; a manifest may list it among the steps too.
      if (taken.kind_ == gate_kind) {
        continue;
      }
      if (found.empty()) {
        add_once(out.unlisted_, std::format("step {} ({})", taken.key_, taken.kind_));
        continue;
      }
      // A key below a repeated one, as a tool call's below its turn, is covered by it and is not a step of its kind.
      if (std::ranges::all_of(found, [&](listed_entry const* entry) { return below(entry->name_, taken.key_); })) {
        continue;
      }
      auto const same = std::ranges::find(found, taken.kind_, &listed_entry::kind_);
      if (same == found.end()) {
        add_once(out.broken_, std::format("step {} is {}, listed as {}", taken.key_, taken.kind_, found.front()->kind_));
      } else if (!taken.bundle_.empty() && std::ranges::none_of(found, [&](listed_entry const* entry) {
                   return entry->kind_ == taken.kind_ && (entry->bundle_.empty() || is_bundle(entry->bundle_, taken.bundle_));
                 })) {
        add_once(out.broken_, std::format("step {} starts {}, listed as {}", taken.key_, taken.bundle_, (*same)->bundle_));
      }
    }
    for (auto const& stopped : each.gates_) {
      auto const found = take(gates, stopped.name_);
      if (found.empty()) {
        add_once(out.unlisted_, std::format("gate {}", stopped.name_));
      } else if (std::ranges::find(found, stopped.kind_, &listed_entry::kind_) == found.end()) {
        add_once(out.broken_, std::format("gate {} is {}, listed as {}", stopped.name_, stopped.kind_, found.front()->kind_));
      }
    }
    for (auto const& child : each.children_) {
      if (take(children, child).empty()) {
        add_once(out.unlisted_, std::format("child {}", child));
      }
    }
  }
  auto const unreached = [&out](std::string_view what, std::vector<listed_entry> const& listed) {
    for (auto const& each : listed) {
      if (!each.reached_) {
        out.unreached_.push_back(std::format("{} {}", what, each.name_));
      }
    }
  };
  unreached("step", steps);
  unreached("gate", gates);
  unreached("child", children);
  return out;
}

} // namespace centurion::host::rehearsal
