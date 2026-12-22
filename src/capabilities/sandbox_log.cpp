/// @file
/// @brief Reads the sandbox denials the system logs while agent calls run, and places them on the calls they belong to.

module centurion.capabilities.sandbox_log;

import std;
import centurion.engine.json;

namespace centurion::capabilities::sandbox_log {
namespace {

namespace json = centurion::engine::json;
auto text_of(json::value object, std::string_view key) -> std::optional<std::string> {
  auto found = object.at_key(key).and_then([](json::value value) { return value.get<std::string>(); });
  if (!found) {
    return std::nullopt;
  }
  return std::move(*found);
}

template <typename Number> auto number_from(std::string_view text) -> std::optional<Number> {
  auto value              = Number{};
  auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size()) {
    return std::nullopt;
  }
  return value;
}

/// Reads `2026-12-22 17:57:33.411038-0500` as microseconds since the epoch.
auto time_of(std::string_view text) -> std::optional<std::int64_t> {
  if (text.size() < 24 || text[4] != '-' || text[7] != '-' || text[10] != ' ' || text[13] != ':' || text[16] != ':') {
    return std::nullopt;
  }
  auto const year   = number_from<int>(text.substr(0, 4));
  auto const month  = number_from<unsigned>(text.substr(5, 2));
  auto const day    = number_from<unsigned>(text.substr(8, 2));
  auto const hour   = number_from<int>(text.substr(11, 2));
  auto const minute = number_from<int>(text.substr(14, 2));
  auto const second = number_from<int>(text.substr(17, 2));
  if (!year || !month || !day || !hour || !minute || !second) {
    return std::nullopt;
  }
  auto rest     = text.substr(19);
  auto fraction = std::int64_t{0};
  if (rest.starts_with('.')) {
    auto digits = std::size_t{1};
    while (digits < rest.size() && rest[digits] >= '0' && rest[digits] <= '9') {
      ++digits;
    }
    auto micro = std::string{rest.substr(1, digits - 1)};
    micro.resize(6, '0');
    fraction = number_from<std::int64_t>(micro).value_or(0);
    rest.remove_prefix(digits);
  }
  auto offset = std::int64_t{0};
  if (rest.size() == 5 && (rest[0] == '+' || rest[0] == '-')) {
    auto const hours   = number_from<int>(rest.substr(1, 2));
    auto const minutes = number_from<int>(rest.substr(3, 2));
    if (!hours || !minutes) {
      return std::nullopt;
    }
    offset = (static_cast<std::int64_t>(*hours) * 3600 + static_cast<std::int64_t>(*minutes) * 60) * (rest[0] == '-' ? -1 : 1);
  } else if (!rest.empty()) {
    return std::nullopt;
  }
  auto const date = std::chrono::year_month_day{std::chrono::year{*year}, std::chrono::month{*month}, std::chrono::day{*day}};
  if (!date.ok()) {
    return std::nullopt;
  }
  auto const days    = std::chrono::sys_days{date}.time_since_epoch().count();
  auto const seconds = days * 86400 + *hour * 3600 + *minute * 60 + *second - offset;
  return seconds * 1'000'000 + fraction;
}

auto closed_operation(std::string_view text) -> std::string {
  auto const fits = !text.empty() && text.size() <= 40 && std::ranges::all_of(text, [](char letter) {
    return (letter >= 'a' && letter <= 'z') || (letter >= '0' && letter <= '9') || letter == '*' || letter == '-';
  });
  return fits ? std::string{text} : std::string{"other"};
}

auto same_process(life const& known, who const& seen, int pid) -> bool {
  if (known.pid_ != pid) {
    return false;
  }
  if (known.unique_ != 0 && seen.unique_ != 0) {
    return known.unique_ == seen.unique_;
  }
  return known.start_us_ != 0 && known.start_us_ == seen.start_us_;
}

auto at_of(denial const& each) -> std::int64_t {
  return each.time_us_ != 0 ? each.time_us_ : each.received_us_;
}

/// Whether @p call's marks say @p each is the call's.
auto claims(call_marks const& call, denial const& each) -> bool {
  auto const at = at_of(each);
  if (!each.who_ || at < call.began_us_ || at > call.until_us_) {
    return false;
  }
  auto const& seen = *each.who_;
  if (call.anchor_ > 1 && seen.responsible_ == call.anchor_ &&
      (call.anchor_unique_ == 0 || seen.responsible_unique_ == call.anchor_unique_)) {
    return true;
  }
  if (call.group_ > 1 && (seen.group_ == call.group_ || seen.session_ == call.group_) && seen.start_us_ >= call.began_us_ &&
      seen.start_us_ <= call.until_us_) {
    return true;
  }
  return std::ranges::any_of(call.processes_, [&](life const& known) {
    return same_process(known, seen, each.pid_) && (known.start_us_ == 0 || at >= known.start_us_) &&
           (known.until_us_ == 0 || at <= known.until_us_);
  });
}

} // namespace

auto parse(std::string_view text) -> std::optional<line> {
  if (!text.contains("deny(")) {
    return std::nullopt;
  }
  auto document = json::document::parse(text);
  if (!document) {
    return std::nullopt;
  }
  auto const root    = document->root();
  auto const message = text_of(root, "eventMessage");
  if (!message) {
    return std::nullopt;
  }
  auto           rest       = std::string_view{*message};
  auto           count      = std::uint32_t{1};
  constexpr auto duplicates = std::string_view{" duplicate reports for "};
  if (auto const at = rest.find(duplicates); at != std::string_view::npos) {
    auto const many = number_from<std::uint32_t>(rest.substr(0, at));
    if (!many || *many == 0) {
      return std::nullopt;
    }
    count = *many;
    rest.remove_prefix(at + duplicates.size());
  }
  if (!rest.starts_with("Sandbox: ")) {
    return std::nullopt;
  }
  rest.remove_prefix(std::string_view{"Sandbox: "}.size());
  auto const deny = rest.find(" deny(");
  if (deny == std::string_view::npos || deny < 3 || rest[deny - 1] != ')') {
    return std::nullopt;
  }
  auto start = deny - 1;
  while (start > 0 && rest[start - 1] >= '0' && rest[start - 1] <= '9') {
    --start;
  }
  if (start == deny - 1 || start == 0 || rest[start - 1] != '(') {
    return std::nullopt;
  }
  auto const pid = number_from<int>(rest.substr(start, deny - 1 - start));
  if (!pid || *pid <= 0) {
    return std::nullopt;
  }
  auto       after = rest.substr(deny + std::string_view{" deny("}.size());
  auto const close = after.find(") ");
  if (close == std::string_view::npos) {
    return std::nullopt;
  }
  after.remove_prefix(close + 2);
  auto const operation = after.substr(0, after.find(' '));
  auto       made      = line{.pid_ = *pid, .operation_ = closed_operation(operation), .count_ = count};
  if (auto const stamp = text_of(root, "timestamp")) {
    made.time_us_ = time_of(*stamp).value_or(0);
  }
  return made;
}

auto parse_mark(std::string_view text) -> std::optional<std::uint64_t> {
  if (!text.contains(mark_subsystem)) {
    return std::nullopt;
  }
  auto document = json::document::parse(text);
  if (!document) {
    return std::nullopt;
  }
  auto const root = document->root();
  if (text_of(root, "subsystem") != std::optional<std::string>{std::string{mark_subsystem}}) {
    return std::nullopt;
  }
  auto const message = text_of(root, "eventMessage");
  if (!message || !message->starts_with("mark ")) {
    return std::nullopt;
  }
  return number_from<std::uint64_t>(std::string_view{*message}.substr(5));
}

auto operation_class(std::string_view operation) -> std::size_t {
  if (operation.starts_with("file-read") || operation.starts_with("file-test") || operation.starts_with("file-map")) {
    return 0;
  }
  if (operation.starts_with("file-write")) {
    return 1;
  }
  if (operation.starts_with("process-exec")) {
    return 2;
  }
  if (operation.starts_with("mach-")) {
    return 3;
  }
  if (operation.starts_with("network")) {
    return 4;
  }
  if (operation == "job-creation") {
    return 5;
  }
  if (operation == "signal") {
    return 6;
  }
  return 7;
}

auto place(std::span<call_marks const> calls, std::size_t mine, std::span<denial const> denials) -> placement {
  auto placed = placement{};
  if (mine >= calls.size()) {
    return placed;
  }
  auto const& me         = calls[mine];
  auto        operations = std::set<std::string>{};
  for (auto const& each : denials) {
    auto const at = at_of(each);
    if (at < me.began_us_ || at > me.until_us_) {
      continue;
    }
    auto const klass    = operation_class(each.operation_);
    auto const weight   = static_cast<std::int64_t>(each.count_);
    auto const claimers = std::ranges::count_if(calls, [&](call_marks const& call) { return claims(call, each); });
    if (claimers == 0) {
      placed.unmatched_ += weight;
      placed.unmatched_by_class_[klass] += weight;
    } else if (claims(me, each)) {
      if (claimers == 1) {
        placed.matched_ += weight;
        placed.matched_by_class_[klass] += weight;
        operations.insert(each.operation_);
      } else {
        placed.ambiguous_ += weight;
      }
    }
  }
  placed.operations_.assign(operations.begin(), operations.end());
  return placed;
}

auto name(state value) -> std::string_view {
  switch (value) {
  case state::streamed:
    return "streamed";
  case state::partial:
    return "partial";
  case state::unavailable:
    return "unavailable";
  case state::unsupported:
    return "unsupported";
  }
  return "unsupported";
}

auto summarize(state how, placement const& placed, std::int64_t calls_running) -> record {
  auto made = record{.state_ = how};
  if (how != state::streamed && how != state::partial) {
    return made;
  }
  made.denials_            = placed.matched_;
  made.unmatched_          = placed.unmatched_;
  made.ambiguous_          = placed.ambiguous_;
  made.calls_running_      = calls_running;
  made.denials_by_class_   = placed.matched_by_class_;
  made.unmatched_by_class_ = placed.unmatched_by_class_;
  for (auto const& each : placed.operations_ | std::views::take(operations_listed)) {
    made.operations_.push_back(each);
  }
  made.operations_omitted_ = placed.operations_.size() > operations_listed
                                 ? static_cast<std::int64_t>(placed.operations_.size() - operations_listed)
                                 : 0;
  return made;
}

} // namespace centurion::capabilities::sandbox_log
