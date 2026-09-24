/**
 * @file
 * @brief Parsing, validating, canonicalizing and digesting the command policy.
 */
module centurion.exec;

import centurion.crypto;
import etc.json;
import std;

namespace centurion::exec {

namespace {

constexpr std::array<std::string_view, 5> entry_keys{"name", "binary", "verb", "effect", "workspace_cwd"};

auto refuse(std::string entry, std::string message) -> std::unexpected<policy_error> {
  return std::unexpected(policy_error{.entry_name_ = std::move(entry), .message_ = std::move(message)});
}

/** @brief Parse an effect name, refusing anything outside the real enum. */
auto parse_effect(std::string_view spelled) -> std::optional<policy_effect> {
  if (spelled == "pure") {
    return policy_effect::pure;
  }
  if (spelled == "idempotent") {
    return policy_effect::idempotent;
  }
  if (spelled == "reconcilable") {
    return policy_effect::reconcilable;
  }
  if (spelled == "at_most_once") {
    return policy_effect::at_most_once;
  }
  if (spelled == "unsafe") {
    return policy_effect::unsafe;
  }
  return std::nullopt;
}

/**
 * @brief Read a typed member, treating "absent" and "wrong type" alike.
 *
 * Both are the same refusal to a policy author — the key is not usable — and
 * the caller reports which key, which is the part they can act on.
 */
template <typename value_type>
auto typed_member(const std::optional<etc::json::value>& value) -> std::optional<value_type> {
  if (!value) {
    return std::nullopt;
  }
  auto read = value->get<value_type>();
  if (!read) {
    return std::nullopt;
  }
  return std::move(*read);
}

/** @brief Whether a name could be resolved beside the daemon rather than absolutely. */
auto is_bare_name(std::string_view binary) -> bool {
  return !binary.empty() && binary.find('/') == std::string_view::npos;
}

} // namespace

auto policy_effect_name(policy_effect effect) noexcept -> std::string_view {
  switch (effect) {
  case policy_effect::pure:
    return "pure";
  case policy_effect::idempotent:
    return "idempotent";
  case policy_effect::reconcilable:
    return "reconcilable";
  case policy_effect::at_most_once:
    return "at_most_once";
  case policy_effect::unsafe:
    return "unsafe";
  }
  return "unsafe";
}

auto parse_command_policy(std::string_view document) -> std::expected<command_policy, policy_error> {
  auto parsed = etc::json::document::parse(document);
  if (!parsed) {
    return refuse({}, "command policy is not valid JSON");
  }
  auto root = parsed->root().get_object();
  if (!root) {
    return refuse({}, "command policy must be a JSON object");
  }

  // Closed at the document level too: a stray top-level key is as likely to be
  // a misspelling of `entries` as anything else, and ignoring it would leave a
  // policy that grants nothing while looking full.
  std::optional<etc::json::value> entries_value;
  for (const auto& member : *root) {
    if (member.key_ != "entries") {
      return refuse({}, std::format("unknown key '{}' in command policy; only 'entries' is defined", member.key_));
    }
    entries_value = member.value_;
  }
  if (!entries_value) {
    return refuse({}, "command policy requires an 'entries' array");
  }
  auto entry_array = entries_value->get_array();
  if (!entry_array) {
    return refuse({}, "command policy 'entries' must be an array");
  }

  std::vector<policy_entry> entries;
  for (auto element : *entry_array) {
    auto object = element.get_object();
    if (!object) {
      return refuse({}, "every command policy entry must be an object");
    }

    // Closed. A misspelled `verb` would otherwise leave the entry with no verb
    // path, and the command would run without the arguments its author meant
    // to fix.
    std::vector<std::string_view> seen;
    for (const auto& member : *object) {
      if (std::ranges::find(entry_keys, member.key_) == entry_keys.end()) {
        return refuse({}, std::format("unknown key '{}' in a command policy entry", member.key_));
      }
      if (std::ranges::contains(seen, member.key_)) {
        return refuse({}, std::format("duplicate key '{}' in a command policy entry", member.key_));
      }
      seen.push_back(member.key_);
    }

    const auto member_of = [&](std::string_view key) -> std::optional<etc::json::value> {
      for (const auto& member : *object) {
        if (member.key_ == key) {
          return member.value_;
        }
      }
      return std::nullopt;
    };

    policy_entry entry;
    const auto   name = member_of("name");
    auto         name_text = typed_member<std::string>(name);
    if (!name_text) {
      return refuse({}, "every command policy entry requires a string 'name'");
    }
    entry.name_ = std::move(*name_text);
    if (entry.name_.empty()) {
      return refuse({}, "a command policy entry name cannot be empty");
    }

    const auto binary      = member_of("binary");
    auto       binary_text = typed_member<std::string>(binary);
    if (!binary_text) {
      return refuse(entry.name_, "entry requires a string 'binary'");
    }
    entry.binary_ = std::move(*binary_text);
    if (entry.binary_.empty()) {
      return refuse(entry.name_, "entry 'binary' cannot be empty");
    }
    // Absolute, or a bare name resolved beside centuriond. Anything else —
    // `../tool`, `bin/tool` — would resolve against a working directory, and
    // what runs must not depend on where the daemon happened to be started.
    if (!entry.binary_.starts_with('/') && !is_bare_name(entry.binary_)) {
      return refuse(entry.name_, std::format("entry 'binary' must be absolute or a bare name resolved beside "
                                             "centuriond, got '{}'",
                                             entry.binary_));
    }

    const auto verb = member_of("verb");
    if (!verb) {
      return refuse(entry.name_, "entry requires a 'verb' array, which may be empty");
    }
    auto verb_array = verb->get_array();
    if (!verb_array) {
      return refuse(entry.name_, "entry 'verb' must be an array");
    }
    for (auto token : *verb_array) {
      auto text = token.get<std::string>();
      if (!text.has_value()) {
        return refuse(entry.name_, "every 'verb' token must be a string");
      }
      entry.verb_.push_back(std::move(*text));
    }

    const auto effect      = member_of("effect");
    auto       effect_text = typed_member<std::string>(effect);
    if (!effect_text) {
      return refuse(entry.name_, "entry requires a string 'effect'");
    }
    const auto classified = parse_effect(*effect_text);
    if (!classified) {
      // Naming the alternatives, because the failure is at host start and the
      // author is reading a log line rather than this file.
      return refuse(entry.name_, std::format("unknown effect '{}'; expected one of pure, idempotent, reconcilable, "
                                             "at_most_once, unsafe",
                                             *effect_text));
    }
    entry.effect_ = *classified;

    const auto workspace_cwd = member_of("workspace_cwd");
    auto       cwd_flag      = typed_member<bool>(workspace_cwd);
    if (!cwd_flag) {
      return refuse(entry.name_, "entry requires a boolean 'workspace_cwd'");
    }
    entry.workspace_cwd_ = *cwd_flag;

    entries.push_back(std::move(entry));
  }

  // Ordered by name so two spellings of the same policy produce one canonical
  // form, and therefore one digest: a revision number must count CHANGES, not
  // reformatting.
  std::ranges::sort(entries, {}, &policy_entry::name_);
  for (std::size_t index = 1U; index < entries.size(); ++index) {
    if (entries[index].name_ == entries[index - 1U].name_) {
      // Two entries under one name make the lineage recorded on an execution
      // ambiguous, and the ambiguity would only surface in an audit.
      return refuse(entries[index].name_, "duplicate command policy entry name");
    }
  }

  etc::json::writer out;
  out.begin_object();
  out.key("entries");
  out.begin_array();
  for (const auto& entry : entries) {
    out.begin_object();
    // Keys in fixed order for the same reason the entries are sorted.
    out.key("binary").value(entry.binary_);
    out.key("effect").value(policy_effect_name(entry.effect_));
    out.key("name").value(entry.name_);
    out.key("verb");
    out.begin_array();
    for (const auto& token : entry.verb_) {
      out.value(token);
    }
    out.end_array();
    out.key("workspace_cwd").value(entry.workspace_cwd_);
    out.end_object();
  }
  out.end_array();
  out.end_object();

  auto canonical = out.finish();
  if (!canonical) {
    return refuse({}, "command policy could not be canonicalized");
  }

  command_policy policy;
  policy.entries_        = std::move(entries);
  policy.digest_         = crypto::sha256_hex(*canonical);
  policy.canonical_json_ = std::move(*canonical);
  return policy;
}

auto resolve_binary(const policy_entry& entry, const std::filesystem::path& daemon_directory)
    -> std::expected<std::filesystem::path, policy_error> {
  std::filesystem::path resolved =
      entry.binary_.starts_with('/') ? std::filesystem::path(entry.binary_) : daemon_directory / entry.binary_;

  std::error_code failure;
  if (!std::filesystem::exists(resolved, failure)) {
    // Refused at host start rather than at the call site. An entry naming a
    // binary that is not there grants nothing, and finding that out hours
    // later looks like a permission puzzle.
    return std::unexpected(policy_error{.entry_name_ = entry.name_,
                                        .message_    = std::format("binary '{}' does not exist", resolved.string())});
  }
  if (!std::filesystem::is_regular_file(resolved, failure)) {
    return std::unexpected(policy_error{.entry_name_ = entry.name_,
                                        .message_ = std::format("binary '{}' is not a regular file", resolved.string())});
  }
  return resolved;
}

auto find_entry(const command_policy& policy, std::string_view name) -> const policy_entry* {
  const auto found = std::ranges::find(policy.entries_, name, &policy_entry::name_);
  return found == policy.entries_.end() ? nullptr : &*found;
}

} // namespace centurion::exec
