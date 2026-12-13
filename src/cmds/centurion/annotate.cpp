/// @file
/// @brief The annotate commands (ADR-0092 section 6): `annotate show`, `add`, `list`, `drop`, `send` and `history`.
///
/// A person reads the latest spec version a run recorded (`show`), drafts comments on its lines (`add`, `drop`, `list`) and
/// sends them as one batch (`send`). The record is Centurion's own store (ADR-0084): `send` writes the batch there and records
/// the answer attempt `revise` as `gate approve|reject` records theirs (ADR-0094 section 4), then answers the spec gate's engine
/// interaction with only the decision and the ids of the batch and of the attempt. The spec gate is found as the gate commands
/// find one: a gate the store records, named `spec` and accepting `revise`, whose interaction's prompt is its reference. The
/// batch names that gate's row in the store (`gate_run_id`, `gate_key`). A rerun decides what became of a send from the store's
/// rows (the gate's recorded outcome); the engine is asked only whether the gate's question is still pending, and the text of
/// an engine answer is never read. Every reader (`show`, `add`, `list`, `history`) reads that store and
/// nothing else of the run's record: not the engine's history, not its effect log. A reader opens the store without migrating
/// it, so it needs no daemon and never changes a store a running daemon uses. `history --json` is the contract
/// `centurion.spec.v1`, the one reader Explorer runs. No batch is an engine signal, and none is a file in the worktree. Drafts
/// are working state kept on this machine, one file per run, mode 0600 and replaced atomically; losing one loses nothing the
/// run has.
///
/// `send` is a second writer of the store, beside the capability that writes the versions. It opens the store as every command
/// does (ADR-0094 section 0), which refuses a store that belongs to another engine database, and it first proves that it opened
/// the host's store: the store it resolved must hold the gate's conductor's latest version, with the drafts' blob. Only the
/// host's store holds that. Every text that came from a run, the store or a draft is escaped before it reaches a terminal.
/// `by_claimed` is the acting principal and nothing else, and not an authority.
module;

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

module centurion.cmd.centurion.application;

import std;
import centurion.daemon;
import centurion.engine.cli;
import centurion.engine.commands;
import centurion.engine.commands.handlers.shared;
import centurion.engine.crypto;
import centurion.engine.json;
import centurion.engine.store;
import centurion.engine.wire;
import centurion.store;

namespace centurion::cmd::centurion {
namespace {

using engine::commands::exit_code;
namespace json = engine::json;

// The spec gate's name, and the decision a gate must accept to take comments: the library records a gate opened with
// `{revise = true}` in Centurion's store with `revise` among its answers (lua/workflow.lua, wf.gate).
constexpr std::string_view spec_gate       = "spec";
constexpr std::string_view revise_decision = "revise";

// The format value of `annotate history --json`: the contract Explorer reads (ADR-0092 section 6).
constexpr std::string_view history_format = "centurion.spec.v1";

// The bounds of ADR-0092 section 2 have one home, centurion.store (`store::max_batch_comments`, `store::max_batch_bytes` and the
// others); the rules here are the messages a person reads.
constexpr std::size_t   run_id_max     = 64;
constexpr std::size_t   claimed_max    = 128;
constexpr std::uint32_t drafts_version = 1;

struct failure {
  std::string code_;
  std::string message_;
  exit_code   exit_{exit_code::failure};
};

template <typename T> using result = std::expected<T, failure>;

auto refusal(std::string code, std::string message, exit_code exit = exit_code::failure) -> failure {
  return failure{.code_ = std::move(code), .message_ = std::move(message), .exit_ = exit};
}

auto usage_refusal(std::string message) -> failure {
  return refusal("usage", std::move(message), exit_code::usage);
}

// Prints a refusal as `error: <code>: <message>`, or `error: <message>` when the code is the generic one.
auto fail(engine::commands::context& invocation, failure const& cause) -> exit_code {
  if (cause.code_ == "usage" || cause.code_.empty()) {
    invocation.err_ << "error: " << display(cause.message_) << '\n';
  } else {
    invocation.err_ << "error: " << cause.code_ << ": " << display(cause.message_) << '\n';
  }
  return cause.exit_;
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Text rules.
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

// Whether @p text is well-formed UTF-8 as Lua's utf8.len reads it: no overlong form, no surrogate, nothing past U+10FFFF.
auto utf8_valid(std::string_view text) -> bool {
  auto index = std::size_t{};
  while (index < text.size()) {
    auto const lead = static_cast<unsigned char>(text[index]);
    auto       need = std::size_t{};
    auto       low  = std::uint32_t{};
    if (lead < 0x80) {
      ++index;
      continue;
    }
    if (lead >= 0xC2 && lead <= 0xDF) {
      need = 1;
      low  = 0x80;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
      need = 2;
      low  = 0x800;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
      need = 3;
      low  = 0x10000;
    } else {
      return false;
    }
    if (index + need >= text.size()) {
      return false;
    }
    auto point = std::uint32_t{lead} & (0x7FU >> (need + 1U));
    for (auto step = std::size_t{1}; step <= need; ++step) {
      auto const next = static_cast<unsigned char>(text[index + step]);
      if ((next & 0xC0U) != 0x80U) {
        return false;
      }
      point = (point << 6U) | (next & 0x3FU);
    }
    if (point < low || point > 0x10FFFF || (point >= 0xD800 && point <= 0xDFFF)) {
      return false;
    }
    index += need + 1;
  }
  return true;
}

// The lines of @p text, split as the workflow library splits a spec (delivery.spec_lines): on line feeds, a final line
// without one counts, and a text that ends in a line feed has no empty last line.
auto split_lines(std::string_view text) -> std::vector<std::string_view> {
  auto lines = std::vector<std::string_view>{};
  auto start = std::size_t{};
  while (start < text.size()) {
    auto const stop = text.find('\n', start);
    if (stop == std::string_view::npos) {
      lines.push_back(text.substr(start));
      break;
    }
    lines.push_back(text.substr(start, stop - start));
    start = stop + 1;
  }
  return lines;
}

// A comment's text or a replacement, as the library's validator reads it (text_problem with multiline): UTF-8, within the
// bounds, no control character but a tab or a line feed, and not blank. Returns a reason, or empty.
auto text_problem(std::string_view text, std::size_t max) -> std::string {
  if (text.empty() || text.size() > max) {
    return std::format("must be 1 to {} bytes", max);
  }
  if (!utf8_valid(text)) {
    return "must be UTF-8";
  }
  if (std::ranges::any_of(text, [](char c) {
        auto const byte = static_cast<unsigned char>(c);
        return (byte < 0x20 && byte != '\t' && byte != '\n') || byte == 0x7F;
      })) {
    return "must not hold a control character other than a tab or a line feed";
  }
  if (std::ranges::all_of(text, [](char c) { return c == ' ' || c == '\t' || c == '\n'; })) {
    return "must not be blank";
  }
  return {};
}

auto id_ok(std::string_view id) -> bool {
  return !id.empty() && id.size() <= 32 && std::ranges::all_of(id, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
  });
}

auto requirement_ok(std::string_view id) -> bool {
  return !id.empty() && id.size() <= 64 && std::ranges::all_of(id, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
  });
}

auto hex_ok(std::string_view text, std::initializer_list<std::size_t> sizes) -> bool {
  return std::ranges::contains(sizes, text.size()) &&
         std::ranges::all_of(text, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// A run id is used in a file name: letters, digits, dot, underscore and dash, not starting with a dot.
auto run_id_ok(std::string_view run) -> bool {
  return !run.empty() && run.size() <= run_id_max && run.front() != '.' && std::ranges::all_of(run, [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
  });
}

// Whether the principal can be the batch's `by_claimed`: one line of 1 to 128 bytes of UTF-8, not blank.
auto claimed_ok(std::string_view principal) -> bool {
  return !principal.empty() && principal.size() <= claimed_max && utf8_valid(principal) &&
         std::ranges::none_of(principal, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; }) &&
         std::ranges::any_of(principal, [](char c) { return c != ' '; });
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Reading JSON the drafts are kept in.
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

auto string_of(json::value object, std::string_view key) -> std::optional<std::string> {
  auto const found = object.at_key(key).and_then([](json::value item) { return item.get<std::string>(); });
  return found ? std::optional<std::string>{*found} : std::nullopt;
}

auto integer_of(json::value object, std::string_view key) -> std::optional<std::int64_t> {
  auto const found = object.at_key(key).and_then([](json::value item) { return item.get<std::int64_t>(); });
  return found ? std::optional<std::int64_t>{*found} : std::nullopt;
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Drafts: one file per run on this machine.
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

struct draft {
  std::string  id_;
  std::string  kind_;
  std::int64_t first_{};
  std::int64_t last_{};
  std::string  quote_;
  std::string  requirement_; ///< Empty when none.
  std::string  text_;
  std::string  replacement_; ///< Empty when none.
  std::string  blob_;        ///< The spec version the lines were read from.
  std::string  path_;        ///< The spec path.
};

// A send that started: the batch, the gate it answers (its row in the store, and the engine's question for it) and the id of its
// revise attempt. It lets a rerun tell a gate that was answered from one that is pending still: the store's rows decide, and the
// question's id only says whether the engine still waits. The attempt's id is kept, not derived again, because it derives from
// the principal that sent, and a rerun may run as another.
struct sending {
  std::string batch_id_;
  std::string gate_run_id_;
  std::string gate_key_;
  std::string interaction_id_;
  std::string answer_id_;
};

struct draft_file {
  std::vector<draft>     drafts_;
  std::optional<sending> sending_;
};

auto drafts_directory() -> result<std::filesystem::path> {
  if (auto const* named = std::getenv("CENTURION_ANNOTATIONS"); named && *named) {
    return std::filesystem::path{named};
  }
  if (auto const* home = std::getenv("HOME"); home && *home) {
    return std::filesystem::path{home} / ".local/state/centurion/annotations";
  }
  return std::unexpected(refusal("no_state_directory", "set CENTURION_ANNOTATIONS or HOME: drafts have no place to be kept"));
}

auto drafts_path(std::string_view run) -> result<std::filesystem::path> {
  if (!run_id_ok(run)) {
    return std::unexpected(usage_refusal("the run identifier is not one this command can keep drafts for"));
  }
  auto directory = drafts_directory();
  if (!directory) {
    return std::unexpected(directory.error());
  }
  return *directory / std::format("{}.json", run);
}

auto encode_draft(json::writer& out, draft const& item) -> void {
  out.begin_object().key("id").value(std::string_view{item.id_}).key("kind").value(std::string_view{item.kind_});
  out.key("lines").begin_object().key("start").value(item.first_).key("end").value(item.last_).end_object();
  out.key("quote").value(std::string_view{item.quote_});
  if (!item.requirement_.empty()) {
    out.key("requirement_id").value(std::string_view{item.requirement_});
  }
  out.key("text").value(std::string_view{item.text_});
  if (!item.replacement_.empty()) {
    out.key("replacement").value(std::string_view{item.replacement_});
  }
  out.key("blob").value(std::string_view{item.blob_}).key("spec_path").value(std::string_view{item.path_}).end_object();
}

// Reads one draft of the file, as strictly as a batch's comment will be read.
auto decode_draft(json::value node) -> std::optional<draft> {
  auto       item  = draft{};
  auto const id    = string_of(node, "id");
  auto const kind  = string_of(node, "kind");
  auto const quote = string_of(node, "quote");
  auto const text  = string_of(node, "text");
  auto const blob  = string_of(node, "blob");
  auto const path  = string_of(node, "spec_path");
  auto const lines = node.at_key("lines");
  auto const first = lines ? integer_of(*lines, "start") : std::nullopt;
  auto const last  = lines ? integer_of(*lines, "end") : std::nullopt;
  if (!id || !id_ok(*id) || !kind || !(*kind == "delete" || *kind == "insert" || *kind == "replace" || *kind == "remark") ||
      !quote || quote->size() > store::max_quote_bytes || !utf8_valid(*quote) || !text ||
      text->size() > store::max_comment_text_bytes || !utf8_valid(*text) || !blob || !hex_ok(*blob, {40, 64}) || !path ||
      path->empty() || !first || !last || *first < 1 || *last < *first || *last > store::max_spec_line) {
    return std::nullopt;
  }
  item.id_    = *id;
  item.kind_  = *kind;
  item.quote_ = *quote;
  item.text_  = *text;
  item.blob_  = *blob;
  item.path_  = *path;
  item.first_ = *first;
  item.last_  = *last;
  if (auto const requirement = string_of(node, "requirement_id")) {
    if (!requirement_ok(*requirement)) {
      return std::nullopt;
    }
    item.requirement_ = *requirement;
  }
  if (auto const replacement = string_of(node, "replacement")) {
    if (replacement->empty() || replacement->size() > store::max_replacement_bytes || !utf8_valid(*replacement)) {
      return std::nullopt;
    }
    item.replacement_ = *replacement;
  }
  return item;
}

auto load_drafts(std::filesystem::path const& path) -> result<draft_file> {
  auto file = draft_file{};
  auto in   = std::ifstream{path, std::ios::binary};
  if (!in) {
    return file;
  }
  auto const text = std::string{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
  auto       doc  = json::document::parse(text);
  auto const list =
      doc ? doc->at_key("drafts").and_then([](json::value v) { return v.get_array(); }) : std::unexpected(doc.error());
  if (!list || integer_of(doc->root(), "version") != drafts_version || list->size() > store::max_batch_comments) {
    return std::unexpected(
        refusal("drafts_unreadable", std::format("{} is not a drafts file this version reads; remove it", path.string())));
  }
  for (auto node : *list) {
    auto item = decode_draft(node);
    if (!item) {
      return std::unexpected(
          refusal("drafts_unreadable", std::format("{} holds a draft outside the bounds; remove it", path.string())));
    }
    file.drafts_.push_back(std::move(*item));
  }
  if (auto const pending = doc->at_key("sending"); pending) {
    auto const batch       = string_of(*pending, "batch_id");
    auto const gate_run    = string_of(*pending, "gate_run_id");
    auto const gate_key    = string_of(*pending, "gate_key");
    auto const interaction = string_of(*pending, "interaction_id");
    auto const answer      = string_of(*pending, "answer_id");
    if (!batch || !hex_ok(*batch, {64}) || !gate_run || gate_run->empty() || !gate_key || gate_key->empty() || !interaction ||
        interaction->empty() || !answer || !hex_ok(*answer, {64})) {
      return std::unexpected(
          refusal("drafts_unreadable", std::format("{} holds a send record outside the bounds; remove it", path.string())));
    }
    file.sending_ = sending{*batch, *gate_run, *gate_key, *interaction, *answer};
  }
  return file;
}

// Writes the file by replacing it atomically: a new file of mode 0600 beside it, then a rename.
auto save_drafts(std::filesystem::path const& path, draft_file const& file) -> result<void> {
  auto out = json::writer{};
  out.begin_object().key("version").value(drafts_version).key("drafts").begin_array();
  for (auto const& item : file.drafts_) {
    encode_draft(out, item);
  }
  out.end_array();
  if (file.sending_) {
    out.key("sending")
        .begin_object()
        .key("batch_id")
        .value(std::string_view{file.sending_->batch_id_})
        .key("gate_run_id")
        .value(std::string_view{file.sending_->gate_run_id_})
        .key("gate_key")
        .value(std::string_view{file.sending_->gate_key_})
        .key("interaction_id")
        .value(std::string_view{file.sending_->interaction_id_})
        .key("answer_id")
        .value(std::string_view{file.sending_->answer_id_})
        .end_object();
  }
  out.end_object();
  auto const text = out.finish();
  if (!text) {
    return std::unexpected(refusal("failure", "the drafts cannot be encoded"));
  }
  auto error = std::error_code{};
  std::filesystem::create_directories(path.parent_path(), error);
  if (error) {
    return std::unexpected(refusal("failure", std::format("cannot make {}: {}", path.parent_path().string(), error.message())));
  }
  ::chmod(path.parent_path().c_str(), 0700);
  auto const temporary = path.parent_path() / std::format(".{}.{}.tmp", path.filename().string(), ::getpid());
  auto const handle    = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (handle < 0) {
    return std::unexpected(refusal("failure", std::format("cannot write {}: {}", temporary.string(), std::strerror(errno))));
  }
  auto written = std::size_t{};
  auto good    = true;
  while (written < text->size()) {
    auto const n = ::write(handle, text->data() + written, text->size() - written);
    if (n <= 0) {
      good = false;
      break;
    }
    written += static_cast<std::size_t>(n);
  }
  good = good && ::fsync(handle) == 0;
  ::close(handle);
  if (!good || (std::filesystem::rename(temporary, path, error), static_cast<bool>(error))) {
    std::filesystem::remove(temporary, error);
    return std::unexpected(refusal("failure", std::format("cannot write {}", path.string())));
  }
  return {};
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Output.
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

// A short, escaped form of a text for a line of output: the first line, cut.
auto glance(std::string_view text, std::size_t most = 72) -> std::string {
  auto const first = text.substr(0, text.find('\n'));
  auto       cut   = std::string{first.substr(0, most)};
  // Do not leave half a character: back up to a character boundary.
  while (!cut.empty() && !utf8_valid(cut)) {
    cut.pop_back();
  }
  return display(cut) + (first.size() > most || first.size() < text.size() ? "..." : "");
}

auto lines_text(draft const& item) -> std::string {
  return item.first_ == item.last_ ? std::format("{}", item.first_) : std::format("{}-{}", item.first_, item.last_);
}

// A pending spec gate that takes comments: its interaction, the run that opened it and its key in the store.
struct spec_gate_found {
  std::string id_;     ///< The interaction.
  std::string run_id_; ///< The run that opened the gate: the conductor.
  std::string key_;    ///< The gate's key, `phase-N.gate-M`.
};

// The pending spec gate of the run that takes comments: a question of the run that opened a gate Centurion's store records
// under the root run, named `spec` and accepting `revise`, whose prompt is exactly the gate's reference (ADR-0094 section 3).
// Nothing is parsed: the gate's name and the answers it accepts come from the store.
auto find_gate(std::vector<tree_question> const& questions, std::vector<store::stored_gate> const& gates)
    -> result<spec_gate_found> {
  auto found = std::vector<spec_gate_found>{};
  for (auto const& item : questions) {
    for (auto const& gate : gates) {
      if (gate.gate_run_id_ != item.run_id_ || gate_reference(gate.gate_key_) != item.prompt_ ||
          gate.content_.name_ != spec_gate || !std::ranges::contains(gate.content_.answers_, revise_decision)) {
        continue;
      }
      found.push_back({.id_ = item.id_, .run_id_ = item.run_id_, .key_ = gate.gate_key_});
    }
  }
  if (found.empty()) {
    return std::unexpected(refusal("no_revise_gate", "the run has no pending spec gate that takes comments (the store records "
                                                     "none that accepts revise); nothing was sent"));
  }
  if (found.size() > 1) {
    auto message = std::format("the run has {} pending spec gates that take comments; nothing was sent:", found.size());
    for (auto const& item : found) {
      message += std::format("\n  {}  run {}", item.id_, item.run_id_);
    }
    return std::unexpected(refusal("ambiguous_gate", std::move(message)));
  }
  return found.front();
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// The store.
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

// Where the store is for this invocation: `CENTURION_STORE`, else beside the engine database the command line selects.
auto store_location(engine::commands::context& invocation) -> result<std::filesystem::path> {
  auto where = store::environment_location(invocation.options_.database_.path_);
  if (!where) {
    return std::unexpected(
        refusal("store_unavailable", "no store is configured: the database is in memory and CENTURION_STORE is not set"));
  }
  return std::move(*where);
}

// A store failure as a command's refusal. A store written by a newer Centurion is a usage problem, as in `plan show`.
auto store_refusal(store::error const& cause) -> failure {
  switch (cause.code()) {
  case store::error_code::version_skew:
    return refusal("version_skew", std::string{cause.message()}, exit_code::usage);
  case store::error_code::too_many_batches:
    return refusal("too_many_batches", std::string{cause.message()});
  case store::error_code::record_conflict:
    return refusal("record_conflict", std::string{cause.message()});
  case store::error_code::ambiguous_conductor:
    return refusal("ambiguous_conductor", std::string{cause.message()});
  case store::error_code::store_mismatch:
    return refusal("store_mismatch", std::string{cause.message()}, exit_code::usage);
  case store::error_code::migration_required:
    return refusal("migration_required", std::string{cause.message()}, exit_code::usage);
  case store::error_code::daemon_serves:
    return refusal("daemon_serves", std::string{cause.message()});
  case store::error_code::invalid_input:
    return refusal("invalid_input", std::string{cause.message()});
  default:
    return refusal("store_unavailable", std::string{cause.message()});
  }
}

// Everything the store holds for the run, read without migrating or creating anything. A store that does not exist yet holds
// nothing.
// A store that names another engine database than the invocation's is read, with a warning on stderr (ADR-0094 section 0).
auto open_store_reader(engine::commands::context& invocation, std::filesystem::path const& where)
    -> result<std::optional<store::reader>> {
  auto opened = store::open_reader(where, store::identity_of(invocation.options_.database_.path_));
  if (!opened) {
    return std::unexpected(store_refusal(opened.error()));
  }
  if (*opened && !(*opened)->warning_.empty()) {
    invocation.err_ << "warning: " << display((*opened)->warning_) << '\n';
  }
  return std::move(*opened);
}

auto read_history(engine::commands::context& invocation, std::filesystem::path const& where, std::string_view run)
    -> result<store::spec_record> {
  auto opened = open_store_reader(invocation, where);
  if (!opened) {
    return std::unexpected(opened.error());
  }
  if (!*opened) {
    return store::spec_record{.run_id_ = std::string{run}, .conductors_ = {}};
  }
  auto record = store::spec_history((*opened)->connection_, run);
  if (!record) {
    return std::unexpected(store_refusal(record.error()));
  }
  return std::move(*record);
}

// A batch of the record and the conductor that holds it.
struct located {
  store::spec_conductor_record const* conductor_{};
  store::stored_spec_batch const*     batch_{};
};

auto locate(store::spec_record const& record, std::string_view id) -> std::optional<located> {
  for (auto const& conductor : record.conductors_) {
    for (auto const& item : conductor.batches_) {
      if (item.content_.batch_id_ == id) {
        return located{&conductor, &item};
      }
    }
  }
  return std::nullopt;
}

// The version of @p conductor that answers batch @p id, when it has recorded one: the evidence that the revise took effect.
auto answered_by(store::spec_conductor_record const& conductor, std::string_view id) -> store::stored_spec_version const* {
  auto const found = std::ranges::find_if(conductor.versions_, [&](auto const& version) { return version.batch_id_ == id; });
  return found == conductor.versions_.end() ? nullptr : &*found;
}

// The latest version of a run's spec in the store, or the reason there is none to read. It opens the store without migrating, so
// a store that does not exist, or has no spec table yet, holds no version. @p conductor names the run that asks the gate when
// more than one conductor of the root recorded versions.
auto latest_version(engine::commands::context& invocation, std::string_view run, std::optional<std::string_view> conductor)
    -> result<store::stored_spec_version> {
  auto where = store_location(invocation);
  if (!where) {
    return std::unexpected(where.error());
  }
  auto const none = [&] {
    return refusal("no_version", std::format("run {} has recorded no spec version in the store {}", run, where->string()));
  };
  auto opened = open_store_reader(invocation, *where);
  if (!opened) {
    return std::unexpected(opened.error());
  }
  if (!*opened) {
    return std::unexpected(none());
  }
  auto found = store::get_spec_version((*opened)->connection_, run, conductor, std::nullopt);
  if (!found) {
    return std::unexpected(store_refusal(found.error()));
  }
  if (!*found) {
    return std::unexpected(none());
  }
  return std::move(**found);
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// The batch.
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

auto to_comment(draft const& item) -> store::spec_comment {
  auto out = store::spec_comment{.id_             = item.id_,
                                 .kind_           = item.kind_,
                                 .first_line_     = item.first_,
                                 .last_line_      = item.last_,
                                 .quote_          = item.quote_,
                                 .requirement_id_ = std::nullopt,
                                 .text_           = item.text_,
                                 .replacement_    = std::nullopt};
  if (!item.requirement_.empty()) {
    out.requirement_id_ = item.requirement_;
  }
  if (!item.replacement_.empty()) {
    out.replacement_ = item.replacement_;
  }
  return out;
}

// Checks the drafts against the versions the gate's conductor recorded. They must be on its latest. A blob that is one of its
// older versions is stale; one it never recorded means there is nothing to comment on, or that this command resolved a store the
// host does not write: only the host's store holds the conductor's versions, so this is the proof that `send` writes the host's.
auto latest_for(std::vector<draft> const& drafts, store::spec_conductor_record const* conductor,
                std::filesystem::path const& where) -> result<store::stored_spec_version const*> {
  if (conductor == nullptr || conductor->versions_.empty()) {
    return std::unexpected(
        refusal("no_version",
                std::format("the store {} holds no spec version of this run's spec gate: there is nothing to comment on, "
                            "or this command resolved a store the run does not write (see CENTURION_STORE); nothing was sent",
                            where.string())));
  }
  auto const& latest = conductor->versions_.back();
  for (auto const& item : drafts) {
    if (item.blob_ == latest.content_.blob_ && item.path_ == latest.content_.path_) {
      continue;
    }
    auto const known =
        std::ranges::any_of(conductor->versions_, [&](auto const& version) { return version.content_.blob_ == item.blob_; });
    if (known) {
      return std::unexpected(refusal(
          "stale_version", std::format("draft {} is on spec version {}, and the latest is {}: drop it and draft it again; "
                                       "nothing was sent",
                                       item.id_, item.blob_, latest.content_.blob_)));
    }
    return std::unexpected(
        refusal("no_version",
                std::format("draft {} is on spec version {}, which the store {} does not hold for this run's spec gate: this "
                            "command resolved a store the run does not write (see CENTURION_STORE); nothing was sent",
                            item.id_, item.blob_, where.string())));
  }
  return &latest;
}

// Builds the batch of @p drafts for the gate @p gate on @p current after checking the bounds, before anything is written. The
// batch names the gate's row in the store, not the engine's question. Its id is the digest the store recomputes from its
// canonical form.
auto make_batch(std::vector<draft> const& drafts, store::stored_spec_version const& current, spec_gate_found const& gate,
                std::string_view principal) -> result<store::spec_batch> {
  if (drafts.size() > store::max_batch_comments) {
    return std::unexpected(refusal("too_many_comments", std::format("{} drafts: a batch holds at most {}; drop some",
                                                                    drafts.size(), store::max_batch_comments)));
  }
  if (!claimed_ok(principal)) {
    return std::unexpected(
        refusal("invalid_principal", "the principal cannot be claimed in a batch: 1 to 128 bytes of one line"));
  }
  auto made = store::spec_batch{.batch_id_    = {},
                                .gate_run_id_ = gate.run_id_,
                                .gate_key_    = gate.key_,
                                .spec_path_   = current.content_.path_,
                                .blob_        = current.content_.blob_,
                                .actor_kind_  = "person",
                                .by_claimed_  = std::string{principal},
                                .comments_    = {}};
  for (auto const& item : drafts) {
    made.comments_.push_back(to_comment(item));
  }
  made.batch_id_ = store::batch_id(made);
  if (auto const size = store::canonical(made).size(); size > store::max_batch_bytes) {
    return std::unexpected(
        refusal("batch_too_large", std::format("the batch is {} bytes and a batch holds at most {} (60 KiB); drop or shorten "
                                               "comments: nothing was sent",
                                               size, store::max_batch_bytes)));
  }
  if (auto const valid = store::validate(made); !valid) {
    return std::unexpected(refusal("invalid_batch", std::string{valid.error().message()}));
  }
  return made;
}

// What became of the gate a send answered, from the store's rows.
enum class gate_fate {
  pending,   // the engine's question still waits
  revised,   // the gate was settled with the revise answer of this send
  otherwise, // the gate was settled with another answer
  unsettled, // the engine's question is no longer pending, and the run has not recorded an outcome yet
};

// The attempt a send records, and the one its rerun looks for: derived from the principal and the request key of the batch, so
// a rerun is the same attempt (ADR-0094 section 4).
auto send_request_key(std::string_view batch_id) -> std::string {
  return std::format("annotate-{}", batch_id);
}

auto send_answer_id(std::string_view principal, std::string_view batch_id) -> std::string {
  return engine::crypto::sha256_hex(std::format("{}\n{}", principal, send_request_key(batch_id)));
}

// Decides the fate of the gate of a started send from the store (ADR-0092 section 6). The store is the record of the outcome:
// the workflow writes it after it resumes from the gate. A settlement that holds this send's attempt (the `answer_id` its record
// keeps) and the decision `revise` means the revise took effect; any other settlement means the gate was settled otherwise.
// With no settlement the engine is asked one thing, whether the gate's question is still pending in @p questions. It is never
// asked what the answer said, so the answer's text is not read. No settlement and no pending question is `unsettled`: the
// engine's question is answered, or gone, and the run has not recorded an outcome yet.
auto fate_of(engine::commands::context& invocation, std::filesystem::path const& where, std::string_view run,
             std::vector<tree_question> const& questions, sending const& started) -> result<gate_fate> {
  auto opened = open_store_reader(invocation, where);
  if (!opened) {
    return std::unexpected(opened.error());
  }
  if (*opened) {
    auto settlement = store::get_gate_settlement((*opened)->connection_, run, started.gate_run_id_, started.gate_key_);
    if (!settlement) {
      return std::unexpected(store_refusal(settlement.error()));
    }
    if (*settlement) {
      auto const& outcome = (*settlement)->content_;
      return outcome.answer_id_ == started.answer_id_ && outcome.decision_ == revise_decision ? gate_fate::revised
                                                                                              : gate_fate::otherwise;
    }
  }
  if (std::ranges::any_of(questions, [&](tree_question const& item) { return item.id_ == started.interaction_id_; })) {
    return gate_fate::pending;
  }
  return gate_fate::unsettled;
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// The history of a run's spec.
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

auto stamp(std::int64_t milliseconds) -> std::string {
  auto const time = std::chrono::sys_seconds{std::chrono::floor<std::chrono::seconds>(std::chrono::milliseconds{milliseconds})};
  return std::format("{:%FT%TZ}", time);
}

// The answer a version of the conductor gives to a comment of the batch @p batch_id, with the revision that gave it.
struct given {
  store::spec_answer const*         answer_{};
  store::stored_spec_version const* version_{};
};

auto answer_to(store::spec_conductor_record const& conductor, std::string_view batch_id, std::string_view comment) -> given {
  auto const* version = answered_by(conductor, batch_id);
  if (version == nullptr) {
    return {};
  }
  auto const found = std::ranges::find(version->answers_, comment, &store::spec_answer::comment_id_);
  return {found == version->answers_.end() ? nullptr : &*found, version};
}

// The record as the contract `centurion.spec.v1` (ADR-0092 section 6): optional members are absent when empty, and every list is
// in the store's order (revisions; batches by when they were sent, then identifier; comments by position).
auto history_json(store::spec_record const& record) -> std::string {
  auto out = json::writer{};
  out.begin_object()
      .key("format")
      .value(history_format)
      .key("run_id")
      .value(std::string_view{record.run_id_})
      .key("conductors")
      .begin_array();
  for (auto const& conductor : record.conductors_) {
    out.begin_object().key("conductor_run_id").value(std::string_view{conductor.conductor_run_id_}).key("versions").begin_array();
    for (auto const& version : conductor.versions_) {
      out.begin_object()
          .key("revision")
          .value(version.revision_)
          .key("path")
          .value(std::string_view{version.content_.path_})
          .key("blob")
          .value(std::string_view{version.content_.blob_})
          .key("bytes")
          .value(version.content_.bytes_)
          .key("lines")
          .value(version.content_.line_count_)
          .key("text")
          .value(std::string_view{version.content_.text_});
      if (version.batch_id_) {
        out.key("batch_id").value(std::string_view{*version.batch_id_});
      }
      out.key("recorded_at_ms").value(version.recorded_at_ms_).end_object();
    }
    out.end_array().key("batches").begin_array();
    for (auto const& stored : conductor.batches_) {
      auto const& batch = stored.content_;
      out.begin_object()
          .key("batch_id")
          .value(std::string_view{batch.batch_id_})
          .key("gate_run_id")
          .value(std::string_view{batch.gate_run_id_})
          .key("gate_key")
          .value(std::string_view{batch.gate_key_})
          .key("spec_path")
          .value(std::string_view{batch.spec_path_})
          .key("blob")
          .value(std::string_view{batch.blob_})
          .key("actor_kind")
          .value(std::string_view{batch.actor_kind_})
          .key("by_claimed")
          .value(std::string_view{batch.by_claimed_})
          .key("sent_at_ms")
          .value(stored.sent_at_ms_)
          .key("comments")
          .begin_array();
      for (auto const& comment : batch.comments_) {
        out.begin_object()
            .key("id")
            .value(std::string_view{comment.id_})
            .key("kind")
            .value(std::string_view{comment.kind_})
            .key("lines")
            .begin_object()
            .key("start")
            .value(comment.first_line_)
            .key("end")
            .value(comment.last_line_)
            .end_object()
            .key("quote")
            .value(std::string_view{comment.quote_});
        if (comment.requirement_id_) {
          out.key("requirement_id").value(std::string_view{*comment.requirement_id_});
        }
        out.key("text").value(std::string_view{comment.text_});
        if (comment.replacement_) {
          out.key("replacement").value(std::string_view{*comment.replacement_});
        }
        if (auto const reply = answer_to(conductor, batch.batch_id_, comment.id_); reply.answer_) {
          out.key("answer")
              .begin_object()
              .key("verdict")
              .value(std::string_view{reply.answer_->verdict_})
              .key("text")
              .value(std::string_view{reply.answer_->text_})
              .key("revision")
              .value(reply.version_->revision_)
              .end_object();
        }
        out.end_object();
      }
      out.end_array().end_object();
    }
    out.end_array().end_object();
  }
  out.end_array().end_object();
  return out.finish().value_or("{}");
}

auto history_text(engine::commands::context& invocation, store::spec_record const& record) -> void {
  if (record.conductors_.empty()) {
    invocation.out_ << std::format("no spec data recorded for run {}\n", display(record.run_id_));
    return;
  }
  invocation.out_ << std::format("spec record of run {}\n", display(record.run_id_));
  for (auto const& conductor : record.conductors_) {
    invocation.out_ << std::format("conductor {}\n", display(conductor.conductor_run_id_));
    for (auto const& version : conductor.versions_) {
      invocation.out_ << std::format(
          "  version {}  {}  blob {}  {} lines  recorded {}{}\n", version.revision_, display(version.content_.path_),
          version.content_.blob_, version.content_.line_count_, stamp(version.recorded_at_ms_),
          version.batch_id_ ? std::format("  answers batch {}", version.batch_id_->substr(0, 12)) : std::string{});
    }
    for (auto const& stored : conductor.batches_) {
      auto const& batch = stored.content_;
      invocation.out_ << std::format("  batch {}  {} comments  by {} ({})  gate {}  on {}  sent {}\n",
                                     batch.batch_id_.substr(0, 12), batch.comments_.size(), glance(batch.by_claimed_),
                                     display(batch.actor_kind_), display(batch.gate_key_), batch.blob_.substr(0, 12),
                                     stamp(stored.sent_at_ms_));
      for (auto const& comment : batch.comments_) {
        invocation.out_ << std::format("    {}  lines {}-{}  {}  {}\n", display(comment.id_), comment.first_line_,
                                       comment.last_line_, display(comment.kind_), glance(comment.text_));
        invocation.out_ << std::format("        quote: {}\n", glance(comment.quote_));
        if (comment.replacement_) {
          invocation.out_ << std::format("        with:  {}\n", glance(*comment.replacement_));
        }
        if (auto const reply = answer_to(conductor, batch.batch_id_, comment.id_); reply.answer_) {
          invocation.out_ << std::format("        revision {}: {}  {}\n", reply.version_->revision_,
                                         display(reply.answer_->verdict_), glance(reply.answer_->text_, 120));
        }
      }
    }
  }
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Commands.
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

auto parse_lines(std::string_view text) -> std::optional<std::pair<std::int64_t, std::int64_t>> {
  auto number = [](std::string_view digits) -> std::optional<std::int64_t> {
    if (digits.empty() || digits.size() > 8 || !std::ranges::all_of(digits, [](char c) { return c >= '0' && c <= '9'; })) {
      return std::nullopt;
    }
    return std::stoll(std::string{digits});
  };
  auto const dash  = text.find('-');
  auto const first = number(text.substr(0, dash));
  auto const last  = dash == std::string_view::npos ? first : number(text.substr(dash + 1));
  if (!first || !last || *first < 1 || *last < *first || *last > store::max_spec_line) {
    return std::nullopt;
  }
  return std::pair{*first, *last};
}

auto open_access(engine::commands::context& invocation) -> result<std::unique_ptr<run_access>> {
  auto from = open_run_access(invocation);
  if (!from) {
    return std::unexpected(refusal("failure", from.error()));
  }
  return std::move(*from);
}

///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// The send, through `centurion.spec.send`.
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

// What `centurion.spec.send` did.
struct sent_batch {
  bool        created_{};  // The batch was written by this send.
  bool        replayed_{}; // The engine replayed the answer under the request key.
  bool        achieved_{}; // The same answer was already committed: an earlier attempt of this send.
  bool        released_{}; // The run is runnable.
  std::string run_id_;     // The run that asked the gate.
};

// Why a send did not go through.
struct send_failure {
  std::string code_;    // The refusal's reason, when the operation gave one.
  std::string message_; // For people.
  exit_code   exit_{exit_code::failure};
  bool        settled_{};  // The engine refused the answer because the gate was settled otherwise.
  bool        reported_{}; // Already printed (the daemon route prints its own refusal).
};

// The reason a refusal names in its details, or empty.
auto reason_of(engine::wire::failure const& failure) -> std::string {
  auto details = json::document::parse(failure.details_json_);
  if (!details) {
    return {};
  }
  return details->root().at_key("reason").and_then([](json::value item) { return item.get<std::string>(); }).value_or("");
}

auto sent_from(std::string_view result_json) -> std::expected<sent_batch, send_failure> {
  auto document = json::document::parse(result_json);
  if (!document) {
    return std::unexpected(send_failure{.code_ = "failure", .message_ = "the send's result is not JSON"});
  }
  auto const root = document->root();
  auto const flag = [&](std::string_view key) {
    return root.at_key(key).and_then([](json::value item) { return item.get<bool>(); }).value_or(false);
  };
  return sent_batch{.created_ = flag("created"),
                    .replayed_ =
                        root.at_key("outcome").and_then([](json::value item) { return item.get<std::string>(); }).value_or("") ==
                        "replayed",
                    .achieved_ = flag("achieved"),
                    .released_ = flag("released"),
                    .run_id_   = string_of(root, "run_id").value_or("")};
}

// Sends @p batch through `centurion.spec.send` as the invocation's principal: the daemon's operation when one serves the
// database, else the same handler in this process.
auto send_through_operation(engine::cli::arguments const& args, engine::commands::context& invocation, run_access& access,
                            std::string_view run, spec_gate_found const& gate, store::spec_batch const& batch,
                            std::string_view request_key) -> std::expected<sent_batch, send_failure> {
  auto request = json::writer{};
  request.begin_object().key("run_id").value(run).key("conductor_run_id").value(std::string_view{gate.run_id_});
  request.key("blob").value(std::string_view{batch.blob_}).key("comments").begin_array();
  for (auto const& item : batch.comments_) {
    request.begin_object().key("id").value(std::string_view{item.id_}).key("kind").value(std::string_view{item.kind_});
    request.key("lines").begin_object().key("start").value(item.first_line_).key("end").value(item.last_line_).end_object();
    request.key("quote").value(std::string_view{item.quote_}).key("text").value(std::string_view{item.text_});
    if (item.replacement_) {
      request.key("replacement").value(std::string_view{*item.replacement_});
    }
    if (item.requirement_id_) {
      request.key("requirement_id").value(std::string_view{*item.requirement_id_});
    }
    request.end_object();
  }
  request.end_array().key("request_key").value(request_key).end_object();
  auto const args_json = request.finish();
  if (!args_json) {
    return std::unexpected(send_failure{.code_ = "invalid_batch", .message_ = "the batch cannot be encoded"});
  }

  auto const local = args.flag("local");
  if (auto refused = engine::commands::handlers::refuse_local(invocation, local)) {
    return std::unexpected(send_failure{.code_ = {}, .message_ = {}, .exit_ = *refused, .settled_ = false, .reported_ = true});
  }
  if (engine::commands::handlers::through_daemon(invocation, local)) {
    auto through = engine::commands::handlers::mutate_through_daemon(invocation, daemon::spec_send_operation, *args_json);
    if (!through) {
      return std::unexpected(
          send_failure{.code_ = {}, .message_ = {}, .exit_ = through.error(), .settled_ = false, .reported_ = true});
    }
    if (*through) {
      return sent_from(**through);
    }
    // Under `join` the daemon went away: go ahead in this process, as the engine's commands do.
  }
  // The store first: its identity check refuses a store that belongs to another engine database before anything is answered.
  auto writer = open_store_writer(invocation.options_.database_.path_, store_write::action);
  if (!writer) {
    auto const cause = store_refusal(writer.error());
    return std::unexpected(send_failure{.code_ = cause.code_, .message_ = cause.message_, .exit_ = cause.exit_});
  }
  auto on = local_engine(invocation, access);
  if (!on) {
    return std::unexpected(send_failure{.code_ = "failure", .message_ = std::move(on.error())});
  }
  auto done = daemon::write_operation(*writer, invocation.principal_, **on, daemon::spec_send_operation, *args_json);
  if (!done) {
    auto const reason = reason_of(done.error());
    // A conflict the engine raised settles nothing of this send's own: the gate was answered otherwise. The operation's own
    // conflicts (a request key used before, a version closed or superseded) carry their reason.
    auto const settled = done.error().code_ == engine::wire::status::conflict && reason.empty();
    return std::unexpected(
        send_failure{.code_     = reason,
                     .message_  = std::move(done.error().message_),
                     .exit_     = done.error().code_ == engine::wire::status::invalid ? exit_code::usage : exit_code::failure,
                     .settled_  = settled,
                     .reported_ = false});
  }
  return sent_from(*done);
}

} // namespace

/// @cond implementation
auto annotate_show(engine::cli::arguments const& args, engine::commands::context& invocation) -> exit_code {
  auto const run       = *args.value("run");
  auto const conductor = args.value("conductor");
  auto       current   = latest_version(invocation, run, conductor);
  if (!current) {
    return fail(invocation, current.error());
  }
  auto const& content = current->content_;
  if (invocation.json_) {
    auto out = json::writer{};
    out.begin_object()
        .key("revision")
        .value(current->revision_)
        .key("conductor_run_id")
        .value(std::string_view{current->conductor_run_id_})
        .key("path")
        .value(std::string_view{content.path_})
        .key("blob")
        .value(std::string_view{content.blob_})
        .key("bytes")
        .value(content.bytes_)
        .key("lines")
        .value(content.line_count_)
        .key("text")
        .value(std::string_view{content.text_})
        .end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  invocation.out_ << std::format("spec {}  revision {}  blob {}  {} lines\n", display(content.path_), current->revision_,
                                 content.blob_, content.line_count_);
  auto const lines = split_lines(content.text_);
  auto const width = std::to_string(lines.size()).size();
  for (auto number = std::size_t{1}; number <= lines.size(); ++number) {
    invocation.out_ << std::format("{:>{}}  {}\n", number, width, display(lines[number - 1]));
  }
  return exit_code::ok;
}

auto annotate_add(engine::cli::arguments const& args, engine::commands::context& invocation) -> exit_code {
  auto const run       = *args.value("run");
  auto const conductor = args.value("conductor");
  auto const kind      = args.value("kind").value_or("");
  auto const text      = args.value("text").value_or("");
  auto const with      = args.value("with");
  auto const need      = args.value("requirement");
  if (!(kind == "delete" || kind == "insert" || kind == "replace" || kind == "remark")) {
    return fail(invocation, usage_refusal("--kind is delete, insert, replace or remark"));
  }
  auto const range = parse_lines(args.value("lines").value_or(""));
  if (!range) {
    return fail(invocation, usage_refusal("--lines is N or N-M, with 1 <= N <= M"));
  }
  if (kind == "delete" && text.empty()) {
    // A delete may carry no text.
  } else if (auto const problem = text_problem(text, store::max_comment_text_bytes); !problem.empty()) {
    return fail(invocation, usage_refusal(std::format("--text {}", problem)));
  }
  if (kind == "insert" || kind == "replace") {
    if (!with) {
      return fail(invocation, usage_refusal(std::format("a {} comment needs its new text: --with TEXT", kind)));
    }
    if (auto const problem = text_problem(*with, store::max_replacement_bytes); !problem.empty()) {
      return fail(invocation, usage_refusal(std::format("--with {}", problem)));
    }
  } else if (with) {
    return fail(invocation, usage_refusal(std::format("--with is refused for a {} comment", kind)));
  }
  if (need && !requirement_ok(*need)) {
    return fail(invocation, usage_refusal("--requirement is 1 to 64 of letters, digits, '.', '_' and '-'"));
  }
  auto path = drafts_path(run);
  if (!path) {
    return fail(invocation, path.error());
  }
  auto current = latest_version(invocation, run, conductor);
  if (!current) {
    return fail(invocation, current.error());
  }
  auto const lines = split_lines(current->content_.text_);
  if (static_cast<std::uint64_t>(range->second) > lines.size()) {
    return fail(invocation, usage_refusal(std::format("--lines names lines past the end: the spec has {}", lines.size())));
  }
  auto quote = std::string{};
  for (auto number = range->first; number <= range->second; ++number) {
    quote += (number == range->first ? "" : "\n");
    quote += lines[static_cast<std::size_t>(number - 1)];
    if (quote.size() > store::max_quote_bytes) {
      return fail(invocation, usage_refusal(std::format("--lines names more than {} bytes of the spec; comment on fewer lines",
                                                        store::max_quote_bytes)));
    }
  }
  auto file = load_drafts(*path);
  if (!file) {
    return fail(invocation, file.error());
  }
  if (file->drafts_.size() >= store::max_batch_comments) {
    return fail(invocation, refusal("too_many_comments", std::format("{} drafts: a batch holds at most {}", file->drafts_.size(),
                                                                     store::max_batch_comments)));
  }
  auto next = std::int64_t{1};
  for (auto const& item : file->drafts_) {
    if (item.id_.size() > 1 && item.id_.front() == 'c' &&
        std::ranges::all_of(item.id_.substr(1), [](char c) { return c >= '0' && c <= '9'; }) && item.id_.size() < 12) {
      next = std::max(next, static_cast<std::int64_t>(std::stoll(item.id_.substr(1))) + 1);
    }
  }
  auto item         = draft{};
  item.id_          = std::format("c{}", next);
  item.kind_        = kind;
  item.first_       = range->first;
  item.last_        = range->second;
  item.quote_       = std::move(quote);
  item.requirement_ = need.value_or("");
  item.text_        = text;
  item.replacement_ = with.value_or("");
  item.blob_        = current->content_.blob_;
  item.path_        = current->content_.path_;
  if (!id_ok(item.id_)) {
    return fail(invocation, refusal("failure", "no draft id is free: drop some drafts"));
  }
  file->drafts_.push_back(item);
  // A new draft is a different batch from the one a send recorded.
  file->sending_.reset();
  if (auto saved = save_drafts(*path, *file); !saved) {
    return fail(invocation, saved.error());
  }
  if (invocation.json_) {
    auto out = json::writer{};
    encode_draft(out, item);
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  invocation.out_ << std::format("{}  lines {}  {}  on {} {}\n", item.id_, lines_text(item), item.kind_, display(item.path_),
                                 item.blob_.substr(0, 12));
  return exit_code::ok;
}

auto annotate_drop(engine::cli::arguments const& args, engine::commands::context& invocation) -> exit_code {
  auto const run  = *args.value("run");
  auto const id   = *args.value("id");
  auto       path = drafts_path(run);
  if (!path) {
    return fail(invocation, path.error());
  }
  auto file = load_drafts(*path);
  if (!file) {
    return fail(invocation, file.error());
  }
  auto const found = std::ranges::find(file->drafts_, id, &draft::id_);
  if (found == file->drafts_.end()) {
    return fail(invocation, refusal("not_found", std::format("no draft {} for run {}", id, run)));
  }
  file->drafts_.erase(found);
  file->sending_.reset();
  if (auto saved = save_drafts(*path, *file); !saved) {
    return fail(invocation, saved.error());
  }
  invocation.out_ << std::format("dropped {}\n", display(id));
  return exit_code::ok;
}

auto annotate_list(engine::cli::arguments const& args, engine::commands::context& invocation) -> exit_code {
  auto const run  = *args.value("run");
  auto       path = drafts_path(run);
  if (!path) {
    return fail(invocation, path.error());
  }
  auto from = open_access(invocation);
  if (!from) {
    return fail(invocation, from.error());
  }
  auto owned = (*from)->owns(run);
  if (!owned) {
    return fail(invocation, refusal("failure", owned.error()));
  }
  if (!*owned) {
    return fail(invocation, refusal("not_found", std::format("workflow run {} not found", run)));
  }
  auto file = load_drafts(*path);
  if (!file) {
    return fail(invocation, file.error());
  }
  // The sent batches and their answers are the store's: every batch it holds for the run, and the version that answered it.
  auto where = store_location(invocation);
  if (!where) {
    return fail(invocation, where.error());
  }
  auto history = read_history(invocation, *where, run);
  if (!history) {
    return fail(invocation, history.error());
  }
  struct sent_row {
    store::spec_conductor_record const* conductor_{};
    store::stored_spec_batch const*     batch_{};
    store::stored_spec_version const*   answer_{};
  };
  auto rows = std::vector<sent_row>{};
  for (auto const& conductor : history->conductors_) {
    for (auto const& item : conductor.batches_) {
      rows.push_back({&conductor, &item, answered_by(conductor, item.content_.batch_id_)});
    }
  }
  auto const verdicts = [](sent_row const& row, auto&& each) {
    if (!row.answer_) {
      return;
    }
    for (auto const& answer : row.answer_->answers_) {
      each(answer);
    }
  };
  if (invocation.json_) {
    auto out = json::writer{};
    out.begin_object().key("drafts").begin_array();
    for (auto const& item : file->drafts_) {
      encode_draft(out, item);
    }
    out.end_array().key("sent").begin_array();
    for (auto const& row : rows) {
      out.begin_object()
          .key("batch_id")
          .value(std::string_view{row.batch_->content_.batch_id_})
          .key("conductor_run_id")
          .value(std::string_view{row.conductor_->conductor_run_id_})
          .key("comments")
          .value(row.batch_->content_.comments_.size())
          .key("by_claimed")
          .value(std::string_view{row.batch_->content_.by_claimed_})
          .key("state")
          .value(row.answer_ ? "answered" : "waiting");
      if (row.answer_) {
        out.key("revision").value(row.answer_->revision_).key("answers").begin_array();
        verdicts(row, [&](store::spec_answer const& each) {
          out.begin_object()
              .key("id")
              .value(std::string_view{each.comment_id_})
              .key("verdict")
              .value(std::string_view{each.verdict_})
              .key("text")
              .value(std::string_view{each.text_})
              .end_object();
        });
        out.end_array();
      }
      out.end_object();
    }
    out.end_array().end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  invocation.out_ << std::format("drafts: {}\n", file->drafts_.size());
  for (auto const& item : file->drafts_) {
    invocation.out_ << std::format("  {}  lines {}  {}  {}\n", item.id_, lines_text(item), item.kind_, glance(item.text_));
    invocation.out_ << std::format("      quote: {}\n", glance(item.quote_));
    if (!item.replacement_.empty()) {
      invocation.out_ << std::format("      with:  {}\n", glance(item.replacement_));
    }
  }
  invocation.out_ << std::format("sent batches: {}\n", rows.size());
  for (auto const& row : rows) {
    invocation.out_ << std::format("  {}  {} comments  by {}  {}\n", row.batch_->content_.batch_id_.substr(0, 12),
                                   row.batch_->content_.comments_.size(), glance(row.batch_->content_.by_claimed_),
                                   row.answer_ ? std::format("answered in revision {}", row.answer_->revision_)
                                               : std::string{"waiting for the revision"});
    verdicts(row, [&](store::spec_answer const& each) {
      invocation.out_ << std::format("      {}  {}  {}\n", display(each.comment_id_), display(each.verdict_),
                                     glance(each.text_, 120));
    });
  }
  return exit_code::ok;
}

auto annotate_send(engine::cli::arguments const& args, engine::commands::context& invocation) -> exit_code {
  auto const run  = *args.value("run");
  auto       path = drafts_path(run);
  if (!path) {
    return fail(invocation, path.error());
  }
  auto from = open_access(invocation);
  if (!from) {
    return fail(invocation, from.error());
  }
  auto owned = (*from)->owns(run);
  if (!owned) {
    return fail(invocation, refusal("failure", owned.error()));
  }
  if (!*owned) {
    return fail(invocation, refusal("not_found", std::format("workflow run {} not found", run)));
  }
  auto file = load_drafts(*path);
  if (!file) {
    return fail(invocation, file.error());
  }
  if (file->drafts_.empty()) {
    invocation.out_ << "no drafts: nothing to send\n";
    return exit_code::ok;
  }
  // Every check is before any write: the gate, the store, the version and the bounds.
  auto questions = (*from)->questions(run);
  if (!questions) {
    return fail(invocation, refusal("failure", questions.error()));
  }
  auto where = store_location(invocation);
  if (!where) {
    return fail(invocation, where.error());
  }
  // The gates the run's tree recorded, read from the store: an absent store records none.
  auto gates = std::vector<store::stored_gate>{};
  {
    auto opened = open_store_reader(invocation, *where);
    if (!opened) {
      return fail(invocation, opened.error());
    }
    if (*opened) {
      auto listed = store::list_gates((*opened)->connection_, run);
      if (!listed) {
        return fail(invocation, store_refusal(listed.error()));
      }
      gates = std::move(*listed);
    }
  }
  auto gate = find_gate(*questions, gates);
  // A send that started is done once its batch is in the store and its gate is no longer the one pending: the gate is gone, or
  // the run went on to ask a new one. A rerun then sends nothing: the id of a batch binds its gate, so the same comments sent
  // again would be a second, different batch.
  auto const moved_on = file->sending_ && ((!gate && gate.error().code_ == "no_revise_gate") ||
                                           (gate && gate->id_ != file->sending_->interaction_id_));
  if (moved_on) {
    auto earlier = read_history(invocation, *where, run);
    if (!earlier) {
      return fail(invocation, earlier.error());
    }
    auto const found = locate(*earlier, file->sending_->batch_id_);
    if (found) {
      auto const id       = file->sending_->batch_id_;
      auto const old_gate = file->sending_->gate_key_;
      // Drafts go only when the revise is known to have taken effect: the store's record of the gate's outcome holds this send's
      // revise attempt, and the store holds the version that answers the batch. The outcome comes first. The run writes it after
      // it resumes from the gate, so the engine's question can be answered while the store has no outcome yet (`unsettled`:
      // nothing is touched, rerun after the run continues). This batch's revise stands but the run has not recorded the answers
      // yet (nothing is touched), or the gate was settled some other way, another batch's revise included (the revise took no
      // effect).
      auto fate = fate_of(invocation, *where, run, *questions, *file->sending_);
      if (!fate) {
        return fail(invocation, fate.error());
      }
      if (*fate == gate_fate::unsettled) {
        invocation.out_ << std::format(
            "batch {} was sent, but the run has not recorded the outcome of gate {} yet: unsettled; nothing new sent, drafts "
            "kept (rerun after the run continues: serve it with `centurion serve`, or run it with --local)\n",
            id, old_gate);
        return exit_code::ok;
      }
      auto const taken = answered_by(*found->conductor_, id) != nullptr;
      if (*fate == gate_fate::revised && !taken) {
        invocation.out_ << std::format("batch {} was sent and its revise answer stands on gate {}, but the run has not taken the "
                                       "batch yet: pending; nothing new sent, drafts kept (rerun later, see `centurion "
                                       "annotate list`)\n",
                                       id, old_gate);
        return exit_code::ok;
      }
      if (*fate == gate_fate::revised) {
        file->drafts_.clear();
        file->sending_.reset();
        if (auto saved = save_drafts(*path, *file); !saved) {
          return fail(invocation, saved.error());
        }
        invocation.out_ << std::format(
            "batch {} was already sent and gate {} is no longer pending: the run has taken the batch; nothing new sent, "
            "drafts dropped\n",
            id, old_gate);
        return exit_code::ok;
      }
      if (*fate == gate_fate::otherwise) {
        file->sending_.reset();
        if (auto saved = save_drafts(*path, *file); !saved) {
          return fail(invocation, saved.error());
        }
        return fail(invocation,
                    refusal("gate_answered", std::format("gate {} was settled otherwise, so batch {} was sent but its revise "
                                                         "answer took no effect; the drafts are kept",
                                                         old_gate, id)));
      }
      // The old gate still waits: this rerun goes on as a first send would.
    }
  }
  if (!gate) {
    return fail(invocation, gate.error());
  }
  auto history = read_history(invocation, *where, run);
  if (!history) {
    return fail(invocation, history.error());
  }
  auto const conductor =
      std::ranges::find((*history).conductors_, gate->run_id_, &store::spec_conductor_record::conductor_run_id_);
  auto const latest = latest_for(file->drafts_, conductor == history->conductors_.end() ? nullptr : &*conductor, *where);
  if (!latest) {
    return fail(invocation, latest.error());
  }
  auto made = make_batch(file->drafts_, **latest, *gate, invocation.principal_);
  if (!made) {
    return fail(invocation, made.error());
  }
  // Record the send before it starts, so that a rerun after a failure can tell what was begun. The answer attempt's identifier
  // derives from the principal and the request key, so a rerun by the same principal is the same attempt.
  auto const request_key = send_request_key(made->batch_id_);
  auto const answer_id   = send_answer_id(invocation.principal_, made->batch_id_);
  file->sending_         = sending{.batch_id_       = made->batch_id_,
                                   .gate_run_id_    = gate->run_id_,
                                   .gate_key_       = gate->key_,
                                   .interaction_id_ = gate->id_,
                                   .answer_id_      = answer_id};
  if (auto saved = save_drafts(*path, *file); !saved) {
    return fail(invocation, saved.error());
  }

  // The batch, its revise attempt and the answer are `centurion.spec.send` (ADR-0102 section 1): through the daemon when one
  // serves the database, else, or with --local, the same handler in this process, which answers through this command's run
  // access. The operation finds the gate and checks the version again, under the request key of the batch, so a rerun replays.
  auto sent = send_through_operation(args, invocation, **from, run, *gate, *made, request_key);
  if (!sent) {
    if (sent.error().settled_) {
      // Another answer settled the gate after the batch was stored (the engine refuses ours as a conflict, or as an illegal state
      // when the gate expired or was cancelled), so the revise took no effect: the batch is a row the run never reads. The drafts
      // stay for a later gate, and the record of the send goes, so a rerun does not report the batch as acted on.
      file->sending_.reset();
      if (auto saved = save_drafts(*path, *file); !saved) {
        return fail(invocation, saved.error());
      }
      return fail(invocation,
                  refusal("gate_answered",
                          std::format("gate {} was settled, expired or cancelled, or its run cannot take an answer now, so "
                                      "batch {} was stored but its revise answer took no effect; the drafts are "
                                      "kept: {}",
                                      gate->id_, made->batch_id_, sent.error().message_)));
    }
    if (sent.error().reported_) {
      return sent.error().exit_;
    }
    if (!sent.error().code_.empty()) {
      // The operation refused the send before it wrote anything (the version is closed or superseded, the grant is missing, the
      // request key was used for another batch): the drafts stay, and so does nothing of a send.
      file->sending_.reset();
      if (auto saved = save_drafts(*path, *file); !saved) {
        return fail(invocation, saved.error());
      }
      return fail(invocation,
                  refusal(sent.error().code_, std::format("{}; nothing was sent, the drafts are kept", sent.error().message_),
                          sent.error().exit_));
    }
    return fail(invocation,
                refusal("failure", std::format("the gate was not answered (rerun the command): {}", sent.error().message_),
                        sent.error().exit_));
  }
  // An answer the engine reports as achieved and not replayed was already committed identically: it is this command's own
  // revise answer, from an earlier attempt, so the revise took effect and the send is done.
  file->drafts_.clear();
  file->sending_.reset();
  if (auto saved = save_drafts(*path, *file); !saved) {
    return fail(invocation, saved.error());
  }
  auto const count = made->comments_.size();
  if (invocation.json_) {
    auto out = json::writer{};
    out.begin_object()
        .key("batch_id")
        .value(std::string_view{made->batch_id_})
        .key("comments")
        .value(count)
        .key("gate_key")
        .value(std::string_view{gate->key_})
        .key("interaction_id")
        .value(std::string_view{gate->id_})
        .key("conductor_run_id")
        .value(std::string_view{gate->run_id_})
        .key("store")
        .value(where->string())
        .key("created")
        .value(sent->created_)
        .key("answer_replayed")
        .value(sent->replayed_)
        .key("answer_achieved")
        .value(sent->achieved_ && !sent->replayed_)
        .key("released")
        .value(sent->released_)
        .end_object();
    invocation.out_ << out.finish().value_or("{}") << '\n';
    return exit_code::ok;
  }
  invocation.out_ << std::format("batch {}  {} comments  stored in {}{}  gate {} answered{}{}\n", made->batch_id_, count,
                                 display(where->string()), sent->created_ ? "" : " (already stored)", gate->key_,
                                 sent->replayed_   ? " (replayed)"
                                 : sent->achieved_ ? " (already answered)"
                                                   : "",
                                 sent->released_ ? std::format("  run {} is runnable", sent->run_id_) : std::string{});
  return exit_code::ok;
}

auto spec_ready(engine::cli::arguments const& args, engine::commands::context& invocation) -> exit_code {
  auto const run       = *args.value("run");
  auto const conductor = args.value("conductor");
  // The version marked ready is the latest the store holds for the conductor: the one a person has read.
  auto latest = latest_version(invocation, run, conductor ? std::optional<std::string_view>{*conductor} : std::nullopt);
  if (!latest) {
    return fail(invocation, latest.error());
  }
  auto request = json::writer{};
  request.begin_object().key("run_id").value(run).key("conductor_run_id").value(std::string_view{latest->conductor_run_id_});
  request.key("blob").value(std::string_view{latest->content_.blob_});
  auto const key = args.value("key");
  request.key("request_key").value(key ? *key : std::format("ready-{}", engine::crypto::uuid_v7_source{}())).end_object();
  auto const args_json = request.finish();
  if (!args_json) {
    return fail(invocation, usage_refusal("the request cannot be encoded"));
  }
  auto       result = std::string{};
  auto const local  = args.flag("local");
  if (auto refused = engine::commands::handlers::refuse_local(invocation, local)) {
    return *refused;
  }
  auto through = std::optional<std::string>{};
  if (engine::commands::handlers::through_daemon(invocation, local)) {
    auto sent = engine::commands::handlers::mutate_through_daemon(invocation, daemon::spec_ready_operation, *args_json);
    if (!sent) {
      return sent.error();
    }
    through = std::move(*sent);
  }
  if (through) {
    result = std::move(*through);
  } else {
    auto writer = open_store_writer(invocation.options_.database_.path_, store_write::action);
    if (!writer) {
      return fail(invocation, store_refusal(writer.error()));
    }
    auto from = open_access(invocation);
    if (!from) {
      return fail(invocation, from.error());
    }
    auto on = local_engine(invocation, **from);
    if (!on) {
      return fail(invocation, refusal("failure", std::move(on.error())));
    }
    auto done = daemon::write_operation(*writer, invocation.principal_, **on, daemon::spec_ready_operation, *args_json);
    if (!done) {
      auto reason = reason_of(done.error());
      return fail(invocation,
                  refusal(reason.empty() ? std::string{engine::wire::to_string(done.error().code_)} : reason,
                          std::move(done.error().message_),
                          done.error().code_ == engine::wire::status::invalid ? exit_code::usage : exit_code::failure));
    }
    result = std::move(*done);
  }
  if (invocation.json_) {
    invocation.out_ << result << '\n';
    return exit_code::ok;
  }
  auto document = json::document::parse(result);
  if (!document) {
    return fail(invocation, refusal("failure", "the result is not JSON"));
  }
  auto const root     = document->root();
  auto const text     = [&](std::string_view name) { return string_of(root, name).value_or(""); };
  auto const revision = integer_of(root, "revision").value_or(0);
  if (text("outcome") == "superseded") {
    invocation.out_ << std::format("verdict {}  version {} ({})  superseded: recorded, nothing sent\n", text("verdict_id"),
                                   revision, text("blob").substr(0, 12));
    return exit_code::ok;
  }
  invocation.out_ << std::format("verdict {}  version {} ({})  ready: conductor {} signalled ({}); the spec gate still waits "
                                 "for approve or reject\n",
                                 text("verdict_id"), revision, text("blob").substr(0, 12), display(text("conductor_run_id")),
                                 text("signal_outcome"));
  return exit_code::ok;
}

auto annotate_history(engine::cli::arguments const& args, engine::commands::context& invocation) -> exit_code {
  auto const run   = *args.value("run");
  auto       where = store_location(invocation);
  if (!where) {
    return fail(invocation, where.error());
  }
  auto record = read_history(invocation, *where, run);
  if (!record) {
    // Exit 1 means only that no store is configured, so a reader can tell it from a store it cannot read: a newer one, or a
    // damaged one, exits 2.
    auto cause  = record.error();
    cause.exit_ = exit_code::usage;
    return fail(invocation, cause);
  }
  if (invocation.json_) {
    invocation.out_ << history_json(*record) << '\n';
  } else {
    history_text(invocation, *record);
  }
  return exit_code::ok;
}
/// @endcond

} // namespace centurion::cmd::centurion
