/// @file
/// @brief Recordings of model turns (ADR-0124).
module centurion.host.recording;

import std;
import centurion.engine.crypto;
import centurion.engine.json;

namespace centurion::host::recording {
namespace {

namespace json = engine::json;

/// The keys of a turn's input that bound the call and do not shape its reply.
constexpr auto is_bound(std::string_view key) -> bool {
  return key == "max_budget_usd" || key == "deadline_ms";
}

/// Writes @p node as canonical JSON: object keys sorted bytewise at every level, no whitespace. At the top, the keys that
/// only bound the call are left out.
void write_canonical(json::writer& out, json::value node, bool top) {
  switch (node.type()) {
  case json::value_type::object: {
    auto members = std::vector<json::member>{};
    for (auto const each : *node.get_object()) {
      if (!(top && is_bound(each.key_))) {
        members.push_back(each);
      }
    }
    std::ranges::sort(members, {}, &json::member::key_);
    out.begin_object();
    for (auto const& each : members) {
      out.key(each.key_);
      write_canonical(out, each.value_, false);
    }
    out.end_object();
    return;
  }
  case json::value_type::array:
    out.begin_array();
    for (auto const element : *node.get_array()) {
      write_canonical(out, element, false);
    }
    out.end_array();
    return;
  default:
    out.value(node);
    return;
  }
}

auto is_digest(std::string_view text) -> bool {
  return text.size() == 64 && std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

/// Parses @p text, which must be a JSON object, and minifies it.
auto minified_object(std::string_view text) -> std::optional<std::string> {
  auto const parsed = json::document::parse(text);
  if (!parsed || parsed->root().type() != json::value_type::object) {
    return std::nullopt;
  }
  auto minified = json::minify(parsed->root());
  return minified ? std::optional{std::move(*minified)} : std::nullopt;
}

auto line_error(std::size_t line, std::string_view why) -> std::string {
  return std::format("line {}: {}", line, why);
}

/// Reads one line of a recordings file into an entry.
auto read_line(std::string_view text) -> std::expected<entry, std::string> {
  auto const parsed = json::document::parse(text);
  if (!parsed || parsed->root().type() != json::value_type::object) {
    return std::unexpected("it is not a JSON object");
  }
  auto const root = parsed->root();
  if (root.get_object()->size() != 4) {
    return std::unexpected("it must hold exactly schema, input_sha256, input and result");
  }
  auto const version = root.at_key("schema").and_then([](json::value v) { return v.get<std::string_view>(); });
  if (!version || *version != schema) {
    return std::unexpected(std::format("its schema is not {}", schema));
  }
  auto const digest = root.at_key("input_sha256").and_then([](json::value v) { return v.get<std::string>(); });
  auto const input  = root.at_key("input");
  auto const result = root.at_key("result");
  if (!digest || !input || !result) {
    return std::unexpected("it must hold exactly schema, input_sha256, input and result");
  }
  if (input->type() != json::value_type::object || result->type() != json::value_type::object) {
    return std::unexpected("its input and result must be JSON objects");
  }
  auto made =
      entry{.input_sha256_ = *digest, .input_ = json::minify(*input).value_or(""), .result_ = json::minify(*result).value_or("")};
  return made;
}

} // namespace

/// @cond implementation
auto file::find(std::string_view digest) const -> entry const* {
  auto const at = std::ranges::lower_bound(entries_, digest, {}, &entry::input_sha256_);
  return at != entries_.end() && at->input_sha256_ == digest ? &*at : nullptr;
}

auto input_digest(std::string_view input_json) -> std::expected<std::string, std::string> {
  auto const parsed = json::document::parse(input_json);
  if (!parsed || parsed->root().type() != json::value_type::object) {
    return std::unexpected("the turn's input is not a JSON object");
  }
  auto out = json::writer{};
  write_canonical(out, parsed->root(), true);
  auto const text = out.finish();
  if (!text) {
    return std::unexpected("the turn's input cannot be written as canonical JSON");
  }
  return engine::crypto::sha256_hex(*text);
}

auto make(std::vector<entry> entries) -> std::expected<file, std::string> {
  if (entries.size() > max_recordings) {
    return std::unexpected(std::format("a recordings file holds at most {} recordings", max_recordings));
  }
  for (auto const& each : entries) {
    if (!is_digest(each.input_sha256_)) {
      return std::unexpected(std::format("the key {} is not a SHA-256 digest", each.input_sha256_.substr(0, 80)));
    }
    auto const computed = input_digest(each.input_);
    if (!computed) {
      return std::unexpected(std::format("the recording {}: {}", each.input_sha256_, computed.error()));
    }
    if (*computed != each.input_sha256_) {
      return std::unexpected(
          std::format("the recording {} is not the digest of its input, which is {}", each.input_sha256_, *computed));
    }
    if (!minified_object(each.result_)) {
      return std::unexpected(std::format("the result of the recording {} is not a JSON object", each.input_sha256_));
    }
  }
  std::ranges::sort(entries, {}, &entry::input_sha256_);
  if (auto const twice = std::ranges::adjacent_find(entries, {}, &entry::input_sha256_); twice != entries.end()) {
    return std::unexpected(std::format("the key {} is recorded twice", twice->input_sha256_));
  }
  return file{.entries_ = std::move(entries)};
}

auto parse(std::string_view text) -> std::expected<file, std::string> {
  if (text.size() > max_file_bytes) {
    return std::unexpected(std::format("a recordings file is at most {} bytes", max_file_bytes));
  }
  auto entries = std::vector<entry>{};
  auto number  = std::size_t{};
  while (!text.empty()) {
    auto const end  = text.find('\n');
    auto       line = text.substr(0, end);
    text            = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
    ++number;
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (std::ranges::all_of(line, [](char c) { return c == ' ' || c == '\t'; })) {
      continue;
    }
    auto one = read_line(line);
    if (!one) {
      return std::unexpected(line_error(number, one.error()));
    }
    entries.push_back(std::move(*one));
  }
  // Each key once, and each key the digest of its input, are checked by `make`; a line number is only for the shape.
  return make(std::move(entries));
}

auto render(file const& recordings) -> std::string {
  auto text = std::string{};
  for (auto const& each : recordings.entries_) {
    auto const input  = json::document::parse(each.input_);
    auto const result = json::document::parse(each.result_);
    if (!input || !result) {
      continue;
    }
    auto line = json::writer{}
                    .begin_object()
                    .key("schema")
                    .value(schema)
                    .key("input_sha256")
                    .value(std::string_view{each.input_sha256_})
                    .key("input")
                    .value(input->root())
                    .key("result")
                    .value(result->root())
                    .end_object()
                    .finish();
    if (line) {
      text += *line;
      text += '\n';
    }
  }
  return text;
}

auto load(std::filesystem::path const& path) -> std::expected<file, std::string> {
  auto       error = std::error_code{};
  auto const size  = std::filesystem::file_size(path, error);
  if (error) {
    return std::unexpected(std::format("the recordings file {} cannot be read: {}", path.string(), error.message()));
  }
  if (size > max_file_bytes) {
    return std::unexpected(std::format("the recordings file {} is over {} bytes", path.string(), max_file_bytes));
  }
  auto in = std::ifstream{path, std::ios::binary};
  if (!in) {
    return std::unexpected(std::format("the recordings file {} cannot be opened", path.string()));
  }
  auto const text = std::string{std::istreambuf_iterator<char>{in}, {}};
  auto       read = parse(text);
  if (!read) {
    return std::unexpected(std::format("the recordings file {}: {}", path.string(), read.error()));
  }
  return read;
}

auto save(std::filesystem::path const& path, file const& recordings) -> std::expected<void, std::string> {
  auto const text    = render(recordings);
  auto const sibling = std::filesystem::path{path.string() + ".tmp"};
  {
    auto out = std::ofstream{sibling, std::ios::binary | std::ios::trunc};
    out << text;
    out.flush();
    if (!out) {
      return std::unexpected(std::format("the recordings file {} cannot be written", path.string()));
    }
  }
  auto error = std::error_code{};
  std::filesystem::rename(sibling, path, error);
  if (error) {
    std::filesystem::remove(sibling, error);
    return std::unexpected(std::format("the recordings file {} cannot be written: {}", path.string(), error.message()));
  }
  return {};
}

auto export_turns(std::span<logged_turn const> turns) -> std::expected<exported, std::string> {
  auto done    = exported{};
  auto entries = std::vector<entry>{};
  auto refused = std::vector<std::string>{};
  auto seen    = std::map<std::string, std::size_t, std::less<>>{};
  for (auto const& turn : turns) {
    ++done.turns_;
    auto const name = std::format("the turn of activity {} in run {}", turn.activity_id_, turn.run_id_);
    if (turn.capture_ != "full" || !turn.input_ || !turn.output_) {
      refused.push_back(std::format("{} was recorded without its payloads (capture: {})", name, turn.capture_));
      continue;
    }
    auto const digest = input_digest(*turn.input_);
    auto const result = minified_object(*turn.output_);
    auto const input  = minified_object(*turn.input_);
    if (!digest || !result || !input) {
      refused.push_back(std::format("{} has a recorded input or result that is not a JSON object", name));
      continue;
    }
    if (auto const earlier = seen.find(*digest); earlier != seen.end()) {
      ++done.repeated_;
      if (entries[earlier->second].result_ != *result) {
        ++done.contradicting_;
      }
      continue;
    }
    seen.emplace(*digest, entries.size());
    entries.push_back(entry{.input_sha256_ = *digest, .input_ = *input, .result_ = *result});
  }
  if (!refused.empty()) {
    return std::unexpected(refused.size() == 1
                               ? refused.front()
                               : std::format("{}; and {} more turns cannot be exported", refused.front(), refused.size() - 1));
  }
  auto made = make(std::move(entries));
  if (!made) {
    return std::unexpected(std::move(made.error()));
  }
  done.recordings_ = std::move(*made);
  return done;
}
/// @endcond

} // namespace centurion::host::recording
