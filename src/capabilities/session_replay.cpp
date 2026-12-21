module centurion.capabilities.session_replay;

import centurion.capability;
import centurion.engine.async;
import centurion.engine.crypto;
import centurion.engine.json;
import std;

namespace centurion::capabilities::session_replay {
namespace {

namespace cap  = engine::capability;
namespace json = engine::json;

constexpr auto contract_version = std::uint32_t{1};
constexpr auto max_records      = std::size_t{256};
constexpr auto max_input_bytes  = std::size_t{4096};
constexpr auto max_deadline_ms  = std::uint64_t{24 * 60 * 60 * 1000};
constexpr auto input_schema =
    R"({"type":"object","required":["vendor","mode","fixture","task","task_sha256","profile","deadline_ms"],"additionalProperties":false,"properties":{"vendor":{"enum":["codex","claude"]},"mode":{"enum":["interactive","headless"]},"fixture":{"type":"string"},"task":{"type":"string"},"task_sha256":{"type":"string","pattern":"^[0-9a-f]{64}$"},"profile":{"type":"string"},"deadline_ms":{"type":"integer","minimum":1,"maximum":86400000}}})";
constexpr auto output_schema =
    R"({"type":"object","required":["outcome","vendor","mode","fixture","task","profile","implementation"],"additionalProperties":false,"properties":{"outcome":{"enum":["completed","blocked","timed_out","failed","evidence_failure"]},"vendor":{"enum":["codex","claude"]},"mode":{"enum":["interactive","headless"]},"fixture":{"type":"string"},"task":{"type":"string"},"profile":{"type":"string"},"implementation":{"const":"replay"}}})";
constexpr auto limits_schema =
    R"({"type":"object","required":["vendor","mode","fixture","profile","deadline_ms"],"additionalProperties":false,"properties":{"vendor":{"enum":["codex","claude"]},"mode":{"enum":["interactive","headless"]},"fixture":{"type":"string"},"profile":{"type":"string"},"deadline_ms":{"type":"integer","minimum":1,"maximum":86400000}}})";

struct scope {
  std::string_view vendor_;
  std::string_view mode_;
  std::string_view fixture_;
  std::string_view profile_;
  std::uint64_t    deadline_ms_;
};

struct request {
  scope            limits_;
  std::string_view task_;
  std::string_view task_sha256_;
};

template <typename T> [[nodiscard]] auto field(json::value object, std::string_view key) -> std::optional<T> {
  auto const value = object.at_key(key).and_then([](json::value member) { return member.get<T>(); });
  return value ? std::optional{*value} : std::nullopt;
}

[[nodiscard]] auto identity(std::string_view value) -> bool {
  return !value.empty() && value.size() <= 64 && std::ranges::all_of(value, [](char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
           ch == '.';
  });
}

[[nodiscard]] auto digest_valid(std::string_view value) -> bool {
  return value.size() == 64 &&
         std::ranges::all_of(value, [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); });
}

[[nodiscard]] auto read_scope(json::value value) -> std::optional<scope> {
  auto const vendor      = field<std::string_view>(value, "vendor");
  auto const mode        = field<std::string_view>(value, "mode");
  auto const fixture     = field<std::string_view>(value, "fixture");
  auto const profile     = field<std::string_view>(value, "profile");
  auto const deadline_ms = field<std::uint64_t>(value, "deadline_ms");
  if ((vendor != "codex" && vendor != "claude") || (mode != "interactive" && mode != "headless") || !fixture ||
      !identity(*fixture) || !profile || !identity(*profile) || !deadline_ms || *deadline_ms == 0 ||
      *deadline_ms > max_deadline_ms) {
    return std::nullopt;
  }
  return scope{*vendor, *mode, *fixture, *profile, *deadline_ms};
}

[[nodiscard]] auto read_request(json::value value) -> std::optional<request> {
  auto const object      = value.get_object();
  auto const limits      = read_scope(value);
  auto const task        = field<std::string_view>(value, "task");
  auto const task_sha256 = field<std::string_view>(value, "task_sha256");
  if (!object || object->size() != 7 || !limits || !task || !identity(*task) || !task_sha256 || !digest_valid(*task_sha256)) {
    return std::nullopt;
  }
  return request{*limits, *task, *task_sha256};
}

[[nodiscard]] auto approved_by(request const& input, json::value limits) -> bool {
  auto const object = limits.get_object();
  auto const grant  = read_scope(limits);
  return object && object->size() == 5 && grant && input.limits_.vendor_ == grant->vendor_ &&
         input.limits_.mode_ == grant->mode_ && input.limits_.fixture_ == grant->fixture_ &&
         input.limits_.profile_ == grant->profile_ && input.limits_.deadline_ms_ <= grant->deadline_ms_;
}

[[nodiscard]] auto canonical_digest(request const& input) -> std::expected<std::string, json::error> {
  return json::writer{}
      .begin_object()
      .key("deadline_ms")
      .value(input.limits_.deadline_ms_)
      .key("fixture")
      .value(input.limits_.fixture_)
      .key("mode")
      .value(input.limits_.mode_)
      .key("profile")
      .value(input.limits_.profile_)
      .key("task")
      .value(input.task_)
      .key("task_sha256")
      .value(input.task_sha256_)
      .key("vendor")
      .value(input.limits_.vendor_)
      .end_object()
      .finish()
      .transform([](std::string const& canonical) { return engine::crypto::sha256_hex(canonical); });
}

[[nodiscard]] auto outcome_name(outcome state) -> std::string_view {
  switch (state) {
  case outcome::completed:
    return "completed";
  case outcome::blocked:
    return "blocked";
  case outcome::timed_out:
    return "timed_out";
  case outcome::failed:
    return "failed";
  case outcome::evidence_failure:
    return "evidence_failure";
  }
  return {};
}

[[nodiscard]] auto receipt(request const& input, outcome state) -> cap::call_outcome {
  auto const data = json::writer{}
                        .begin_object()
                        .key("outcome")
                        .value(outcome_name(state))
                        .key("vendor")
                        .value(input.limits_.vendor_)
                        .key("mode")
                        .value(input.limits_.mode_)
                        .key("fixture")
                        .value(input.limits_.fixture_)
                        .key("task")
                        .value(input.task_)
                        .key("profile")
                        .value(input.limits_.profile_)
                        .key("implementation")
                        .value(std::string_view{"replay"})
                        .end_object()
                        .finish();
  if (data) {
    auto value    = json::document::parse(*data);
    auto recorded = json::document::parse(*data);
    if (value && recorded) {
      return cap::capability_result{.value_ = std::move(*value), .recorded_ = std::move(*recorded)};
    }
  }
  return std::unexpected(
      cap::capability_failure{.code_ = "replay_receipt_failure", .message_ = "could not encode the replay receipt"});
}

using records = std::map<std::string, record, std::less<>>;

[[nodiscard]] auto make_descriptor() -> cap::capability_descriptor {
  return {
      .name_                 = "session.run",
      .version_              = contract_version,
      .input_schema_digest_  = engine::crypto::sha256_hex(input_schema),
      .output_schema_digest_ = engine::crypto::sha256_hex(output_schema),
      .limits_schema_digest_ = engine::crypto::sha256_hex(limits_schema),
      .default_              = cap::call_default::once,
      .implementation_       = "replay",
  };
}

class replay {
  cap::capability_descriptor const _descriptor{make_descriptor()};
  records const                    _approved;

public:
  static constexpr auto admission_policy = capability::admission::open(
      "it answers only from the approved records and runs nothing, and a grant is read against those records");
  using limits = json::value;

  /// The grant is read by `approved_by`, against the approved records, at each call.
  static auto parse_limits(json::value granted) -> std::expected<json::value, std::string> {
    return granted;
  }

  explicit replay(records approved) : _approved(std::move(approved)) {
  }

  [[nodiscard]] auto descriptor() const -> cap::capability_descriptor const& {
    return _descriptor;
  }

  auto run(cap::capability_context context, json::value input, json::value const& granted)
      -> engine::async::task<cap::call_outcome> {
    if (context.cancellation_.stop_requested() || (context.deadline_ && std::chrono::steady_clock::now() >= *context.deadline_)) {
      co_return std::unexpected(cap::capability_failure{.code_ = "replay_stopped", .message_ = "the replay call was stopped"});
    }
    auto const wanted = read_request(input);
    if (!wanted || !approved_by(*wanted, granted)) {
      co_return std::unexpected(
          cap::capability_failure{.code_ = "replay_not_authorized", .message_ = "the replay input does not satisfy its grant"});
    }
    auto const hash = canonical_digest(*wanted);
    if (hash) {
      auto const match = _approved.find(*hash);
      if (match != _approved.end() && match->second.task_sha256_ == wanted->task_sha256_ &&
          match->second.fixture_ == wanted->limits_.fixture_ && match->second.profile_ == wanted->limits_.profile_) {
        co_return receipt(*wanted, match->second.result_);
      }
    }
    co_return std::unexpected(
        cap::capability_failure{.code_ = "replay_miss", .message_ = "no approved receipt matches the replay input"});
  }
};

} // namespace

/// @cond implementation
auto descriptor() -> engine::capability::capability_descriptor {
  return make_descriptor();
}

auto input_digest(std::string_view input_json) -> std::expected<std::string, std::string> {
  if (input_json.size() > max_input_bytes) {
    return std::unexpected("the replay input exceeds its limit");
  }
  auto const parsed = json::document::parse(input_json);
  if (parsed) {
    if (auto const input = read_request(parsed->root())) {
      return canonical_digest(*input).transform_error(
          [](json::error const&) { return std::string{"could not hash the replay input"}; });
    }
  }
  return std::unexpected("the replay input is invalid");
}

auto make(std::vector<record> approved) -> std::expected<std::shared_ptr<capability::declared_capability>, std::string> {
  if (approved.empty() || approved.size() > max_records) {
    return std::unexpected("the approved replay record count is outside its bounds");
  }
  auto indexed = records{};
  for (auto& entry : approved) {
    if (entry.contract_version_ != contract_version || !digest_valid(entry.input_sha256_) || !digest_valid(entry.task_sha256_) ||
        !identity(entry.fixture_) || !identity(entry.profile_) || outcome_name(entry.result_).empty()) {
      return std::unexpected("an approved replay record is invalid");
    }
    if (!indexed.try_emplace(entry.input_sha256_, std::move(entry)).second) {
      return std::unexpected("multiple approved replay records name the same input");
    }
  }
  return capability::make<replay>(std::move(indexed));
}
/// @endcond

} // namespace centurion::capabilities::session_replay
