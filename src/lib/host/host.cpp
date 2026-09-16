/**
 * @file
 * @brief Implements exclusive startup, endpoint publication, compatibility, and stale-endpoint
 *        recovery for the on-demand shared host (ADR-0049, task 6474).
 *
 * The ordering in `acquire_host` is the design, not an implementation detail, and two steps carry
 * the guarantees:
 *
 * - **The lock is attempted before anything is believed.** A caller that cannot take the lock knows
 *   a live process owns the identity; a caller that can take it knows the previous owner is gone,
 *   because the kernel releases `flock` on process death. Nothing else in this file establishes
 *   liveness, and nothing may reclaim without holding it.
 * - **A new owner retracts the previous record before it launches.** Publication happens only after
 *   readiness, so between an owner taking the lock and its host serving, no record is visible for a
 *   waiter to join. The residual window between acquiring the lock and retracting is closed on the
 *   reader's side by `endpoint_answers`, which will not join a socket that does not answer.
 * - **A matching identifier is never taken for liveness.** `verify_session_current` asks the lock
 *   the same question `acquire_host` asks it, because a crashed owner leaves a record that still
 *   matches. Every "is this host still there?" answer in this file traces back to the lock.
 * @see host.cppm
 * @see docs/adr/0049-on-demand-shared-host-ownership.md
 */
module;

#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

module centurion.host;

import centurion.crypto;
import etc.json;
import std;

namespace centurion::host {

// Declared with module linkage in `host.cppm` so `retirement.cpp` shares this implementation
// instead of re-deriving its own UTF-8-safe truncation.
auto bounded(std::string text, std::size_t limit) -> std::string {
  if (text.size() <= limit) {
    return text;
  }
  // Never split a UTF-8 sequence, and never trim a byte more than necessary: back off only while
  // the first *dropped* byte is a continuation byte, which is exactly when the cut lands inside a
  // multi-byte character.
  std::size_t cut = limit;
  while (cut > 0U && (static_cast<unsigned char>(text[cut]) & 0xC0U) == 0x80U) {
    --cut;
  }
  text.resize(cut);
  return text;
}

namespace {

constexpr std::size_t      max_record_bytes = 64U * 1024U;
constexpr std::string_view record_context   = "host endpoint record";

/** @brief Truncate a diagnostic to the fixed ceiling so no input can grow a formatted message. */
auto bounded(std::string text) -> std::string {
  // Qualified: the two-argument overload is declared in the enclosing namespace, and unqualified
  // lookup would otherwise stop at this anonymous-namespace name before ever considering it.
  return centurion::host::bounded(std::move(text), max_diagnostic_bytes);
}

/** @brief Show only a digest's leading characters, so a diagnostic never carries a whole identity. */
auto abbreviate(std::string_view digest) -> std::string {
  constexpr std::size_t shown = 12U;
  if (digest.size() <= shown) {
    return std::string(digest);
  }
  return std::format("{}…", digest.substr(0, shown));
}

auto fail(incompatibility_reason reason, std::string detail) -> std::unexpected<incompatibility> {
  return std::unexpected(incompatibility{.reason_ = reason, .detail_ = bounded(std::move(detail))});
}

auto boot_error(bootstrap_error_code code, std::string detail) -> std::unexpected<bootstrap_error> {
  return std::unexpected(bootstrap_error{.code_ = code, .detail_ = bounded(std::move(detail)), .incompatibility_ = {}});
}

auto escape_json(std::string_view text) -> std::string {
  std::string escaped;
  escaped.reserve(text.size() + 8U);
  for (const char character : text) {
    switch (character) {
    case '"':
      escaped += R"(\")";
      break;
    case '\\':
      escaped += R"(\\)";
      break;
    case '\n':
      escaped += R"(\n)";
      break;
    case '\r':
      escaped += R"(\r)";
      break;
    case '\t':
      escaped += R"(\t)";
      break;
    case '\b':
      escaped += R"(\b)";
      break;
    case '\f':
      escaped += R"(\f)";
      break;
    default:
      if (static_cast<unsigned char>(character) < 0x20U) {
        escaped += std::format(R"(\u{:04x})", static_cast<unsigned>(static_cast<unsigned char>(character)));
      } else {
        escaped += character;
      }
    }
  }
  return escaped;
}

auto member_at(const etc::json::object& object, std::string_view key) -> std::optional<etc::json::value> {
  for (const auto& member : object) {
    if (member.key_ == key) {
      return member.value_;
    }
  }
  return std::nullopt;
}

/**
 * @brief Reject anything the grammar does not name, in both directions.
 *
 * A closed grammar matters more here than for an operator-edited configuration file: this record is
 * written by one Centurion build and read by another, and a member a reader does not understand is
 * exactly the case where "ignore it and carry on" attaches a caller to a host it does not agree
 * with.
 */
auto validate_keys(const etc::json::object& object, std::span<const std::string_view> allowed)
    -> std::expected<void, std::string> {
  std::vector<std::string_view> observed;
  observed.reserve(object.size());
  for (const auto& member : object) {
    if (!std::ranges::contains(allowed, member.key_)) {
      return std::unexpected(std::format("{}: unknown key \"{}\"", record_context, bounded(std::string(member.key_))));
    }
    if (std::ranges::contains(observed, member.key_)) {
      return std::unexpected(std::format("{}: duplicate key \"{}\"", record_context, bounded(std::string(member.key_))));
    }
    observed.push_back(member.key_);
  }
  return {};
}

auto required_string(const etc::json::object& object, std::string_view key) -> std::expected<std::string, std::string> {
  const auto value = member_at(object, key);
  if (!value) {
    return std::unexpected(std::format("{}: missing \"{}\"", record_context, key));
  }
  auto text = value->get<std::string>();
  if (!text) {
    return std::unexpected(std::format("{}: \"{}\" must be a string", record_context, key));
  }
  return std::move(*text);
}

auto required_integer(const etc::json::object& object, std::string_view key) -> std::expected<std::int64_t, std::string> {
  const auto value = member_at(object, key);
  if (!value) {
    return std::unexpected(std::format("{}: missing \"{}\"", record_context, key));
  }
  if (value->type() == etc::json::value_type::signed_integer) {
    if (auto number = value->get<std::int64_t>()) {
      return *number;
    }
  } else if (value->type() == etc::json::value_type::unsigned_integer) {
    if (auto number = value->get<std::uint64_t>()) {
      if (*number > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return std::unexpected(std::format("{}: \"{}\" exceeds the representable range", record_context, key));
      }
      return static_cast<std::int64_t>(*number);
    }
  }
  return std::unexpected(std::format("{}: \"{}\" must be an integer", record_context, key));
}

auto required_bool(const etc::json::object& object, std::string_view key) -> std::expected<bool, std::string> {
  const auto value = member_at(object, key);
  if (!value) {
    return std::unexpected(std::format("{}: missing \"{}\"", record_context, key));
  }
  auto flag = value->get<bool>();
  if (!flag) {
    return std::unexpected(std::format("{}: \"{}\" must be a boolean", record_context, key));
  }
  return *flag;
}

auto now_epoch_ms() -> std::int64_t {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

/** @brief Create the owner-only runtime directory if absent, and confirm it is owner-only. */
auto ensure_runtime_directory(const std::filesystem::path& directory) -> std::expected<void, std::string> {
  std::error_code file_error;
  std::filesystem::create_directories(directory, file_error);
  if (file_error && !std::filesystem::is_directory(directory)) {
    return std::unexpected(std::format("failed to create {}: {}", directory.string(), file_error.message()));
  }
  std::filesystem::permissions(directory, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, file_error);
  if (file_error) {
    return std::unexpected(
        std::format("failed to set owner-only permissions on {}: {}", directory.string(), file_error.message()));
  }
  return {};
}

/**
 * @brief Ask whether a Unix socket target has a listener that answers right now.
 *
 * The same probe `unix_listener::socket_has_live_listener` performs, for the opposite purpose: the
 * listener asks so it does not replace a live socket, and a waiter asks so it does not join a
 * record whose host has died. It is never an authority on ownership — only the lock is — but it
 * closes the narrow window between a new owner taking the lock and retracting the record its dead
 * predecessor left behind.
 */
auto endpoint_answers(std::string_view socket_target) -> bool {
  constexpr std::string_view prefix = "unix:";
  if (!socket_target.starts_with(prefix)) {
    return false;
  }
  const std::string path(socket_target.substr(prefix.size()));
  sockaddr_un       address{};
  if (path.empty() || path.size() >= sizeof(address.sun_path)) {
    return false;
  }
  const int probe = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (probe < 0) {
    return false;
  }
  address.sun_family = AF_UNIX;
  std::memcpy(static_cast<void*>(address.sun_path), path.data(), path.size());
  const int connected = ::connect(probe, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
  ::close(probe);
  return connected == 0;
}

/**
 * @brief Whether some process still holds a host identity's exclusive startup lock.
 *
 * Asked with a *shared* request rather than by attempting the exclusive lock, and the difference is
 * load-bearing. An exclusive probe conflicts with another exclusive probe, so two callers asking
 * this question about the same dead owner at the same moment would see *each other* and one would
 * report the owner alive. Shared requests are compatible with one another and incompatible with the
 * owner's `LOCK_EX`, which is precisely the question: is anyone holding this exclusively? The lock
 * is dropped by closing the descriptor before returning, so the probe never delays a real owner.
 *
 * @param lock_path Per-identity lock file.
 * @return Whether the lock is held, or a redacted I/O failure.
 */
auto identity_lock_is_held(const std::filesystem::path& lock_path) -> std::expected<bool, std::string> {
  const int descriptor = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, S_IRUSR | S_IWUSR);
  if (descriptor < 0) {
    return std::unexpected(std::format("failed to open {}: {}", lock_path.string(), std::strerror(errno)));
  }
  const bool acquired = ::flock(descriptor, LOCK_SH | LOCK_NB) == 0;
  const int  reason   = errno;
  ::close(descriptor);
  if (!acquired && reason != EWOULDBLOCK) {
    return std::unexpected(std::format("failed to probe {}: {}", lock_path.string(), std::strerror(reason)));
  }
  return !acquired;
}

auto operation_key_for(const host_endpoint_record& record) -> std::string {
  return std::format("host:{}", record.instance_id_);
}

} // namespace

auto canonical_state_digest(const std::filesystem::path& database_path) -> std::string {
  std::error_code file_error;
  auto            canonical = std::filesystem::weakly_canonical(database_path, file_error);
  if (file_error || canonical.empty()) {
    canonical = std::filesystem::absolute(database_path, file_error);
  }
  if (file_error || canonical.empty()) {
    canonical = database_path.lexically_normal();
  }
  return crypto::sha256_hex(canonical.string());
}

auto identity_digest(const host_identity& identity) -> std::string {
  // Keyed on what exclusive startup protects, and on nothing else. The durable state is protected
  // because it is named here; the socket is not, because it is a single fixed name shared by every
  // identity in a runtime directory (ADR-0049, "What the identity keys on").
  //
  // `profile_fingerprint_` is deliberately absent. Were it a key, two callers holding different
  // configuration profiles over one database would take *different* locks, contend over nothing,
  // and both launch a runtime against that database -- the collision this module exists to prevent,
  // arrived at through the module itself. Excluded, they contend for one lock, and the loser is
  // refused by `verify_compatibility`, which is what makes that check load-bearing rather than
  // defense in depth.
  //
  // The separator cannot appear in a hex digest or in the canonical protocol version, so no two
  // distinct identities can produce one canonical string by shifting a boundary.
  const auto canonical = std::format("centurion.host.v1\n{}\n{}", identity.protocol_version_, identity.state_digest_);
  return crypto::sha256_hex(canonical).substr(0, 32);
}

auto catalog_digest(std::span<const catalog_entry> entries) -> std::string {
  std::vector<std::string> canonical;
  canonical.reserve(entries.size());
  for (const auto& entry : entries) {
    // The name is length-prefixed, so a name containing a separator byte cannot shift a boundary
    // and make two different catalogs canonicalize the same way.
    canonical.push_back(
        std::format("{}:{}\x1f{}\x1f{}", entry.name_.size(), entry.name_, entry.version_, entry.published_ ? 1 : 0));
  }
  std::ranges::sort(canonical);
  std::string joined = "centurion.catalog.v1";
  for (const auto& line : canonical) {
    joined += '\x1e';
    joined += line;
  }
  // An empty catalog is a valid catalog: it digests the bare prefix rather than an empty string, so
  // "no bundles installed" is a stable, comparable fact rather than a missing one (scenario 2667).
  return crypto::sha256_hex(joined);
}

auto encode_endpoint_record(const host_endpoint_record& record) -> std::string {
  std::string process = "null";
  if (record.process_identity_) {
    process =
        std::format(R"({{"pid":{},"start_token":"{}","process_group":"{}"}})", record.process_identity_->pid_,
                    escape_json(record.process_identity_->start_token_), escape_json(record.process_identity_->process_group_));
  }
  return std::format(
      R"({{"schema":{},"instance_id":"{}","protocol_version":"{}","state_digest":"{}","profile_fingerprint":"{}",)"
      R"("socket_target":"{}","pid":{},"attested":{},"process":{},"attestation_detail":"{}","catalog_digest":"{}",)"
      R"("ready_at_ms":{},"idle_retirement_ms":{}}})",
      record.schema_version_, escape_json(record.instance_id_), escape_json(record.identity_.protocol_version_),
      escape_json(record.identity_.state_digest_), escape_json(record.identity_.profile_fingerprint_),
      escape_json(record.socket_target_), record.pid_, record.attested() ? "true" : "false", process,
      escape_json(record.attestation_detail_), escape_json(record.catalog_digest_), record.ready_at_ms_,
      record.idle_retirement_ms_);
}

auto decode_endpoint_record(std::string_view text) -> std::expected<host_endpoint_record, std::string> {
  if (text.size() > max_record_bytes) {
    return std::unexpected(std::format("{}: exceeds the {} byte ceiling", record_context, max_record_bytes));
  }
  auto document = etc::json::document::parse(text);
  if (!document) {
    return std::unexpected(std::format("{}: {}", record_context, bounded(std::string(document.error().message()))));
  }
  auto root = document->root().get_object();
  if (!root) {
    return std::unexpected(std::format("{}: root must be an object", record_context));
  }
  constexpr std::array keys{std::string_view{"schema"},
                            std::string_view{"instance_id"},
                            std::string_view{"protocol_version"},
                            std::string_view{"state_digest"},
                            std::string_view{"profile_fingerprint"},
                            std::string_view{"socket_target"},
                            std::string_view{"pid"},
                            std::string_view{"attested"},
                            std::string_view{"process"},
                            std::string_view{"attestation_detail"},
                            std::string_view{"catalog_digest"},
                            std::string_view{"ready_at_ms"},
                            std::string_view{"idle_retirement_ms"}};
  if (const auto validated = validate_keys(*root, keys); !validated) {
    return std::unexpected(validated.error());
  }

  host_endpoint_record record;
  const auto           schema = required_integer(*root, "schema");
  if (!schema) {
    return std::unexpected(schema.error());
  }
  if (*schema != static_cast<std::int64_t>(endpoint_record_schema_version)) {
    return std::unexpected(std::format("{}: unsupported schema {}", record_context, *schema));
  }
  record.schema_version_ = endpoint_record_schema_version;

  const auto instance = required_string(*root, "instance_id");
  if (!instance) {
    return std::unexpected(instance.error());
  }
  record.instance_id_ = *instance;
  if (record.instance_id_.empty()) {
    return std::unexpected(std::format("{}: \"instance_id\" must not be empty", record_context));
  }

  for (const auto& [key, target] : std::initializer_list<std::pair<std::string_view, std::string*>>{
           {"protocol_version", &record.identity_.protocol_version_},
           {"state_digest", &record.identity_.state_digest_},
           {"profile_fingerprint", &record.identity_.profile_fingerprint_},
           {"socket_target", &record.socket_target_},
           {"catalog_digest", &record.catalog_digest_}}) {
    const auto value = required_string(*root, key);
    if (!value) {
      return std::unexpected(value.error());
    }
    *target = *value;
  }

  const auto detail = required_string(*root, "attestation_detail");
  if (!detail) {
    return std::unexpected(detail.error());
  }
  record.attestation_detail_ = bounded(*detail);

  for (const auto& [key, target] : std::initializer_list<std::pair<std::string_view, std::int64_t*>>{
           {"pid", &record.pid_}, {"ready_at_ms", &record.ready_at_ms_}, {"idle_retirement_ms", &record.idle_retirement_ms_}}) {
    const auto value = required_integer(*root, key);
    if (!value) {
      return std::unexpected(value.error());
    }
    *target = *value;
  }

  const auto attested = required_bool(*root, "attested");
  if (!attested) {
    return std::unexpected(attested.error());
  }
  const auto process_value = member_at(*root, "process");
  if (!process_value) {
    return std::unexpected(std::format("{}: missing \"process\"", record_context));
  }
  const auto process = process_value->get_object();

  // The flag and the identity must agree, and the writer derives the flag from the identity's
  // presence. A record claiming attestation while carrying no identity, or carrying an identity it
  // says is not attested, is the shape a placeholder token would arrive in: refuse it rather than
  // trust half of it.
  if (*attested != process.has_value()) {
    return std::unexpected(std::format("{}: \"attested\" contradicts \"process\"", record_context));
  }
  if (process) {
    constexpr std::array process_keys{std::string_view{"pid"}, std::string_view{"start_token"},
                                      std::string_view{"process_group"}};
    if (const auto validated = validate_keys(*process, process_keys); !validated) {
      return std::unexpected(validated.error());
    }
    const auto identity_pid = required_integer(*process, "pid");
    if (!identity_pid) {
      return std::unexpected(identity_pid.error());
    }
    if (*identity_pid != record.pid_) {
      return std::unexpected(std::format("{}: \"process\" names a different pid than the record", record_context));
    }
    const auto start_token = required_string(*process, "start_token");
    if (!start_token) {
      return std::unexpected(start_token.error());
    }
    const auto process_group = required_string(*process, "process_group");
    if (!process_group) {
      return std::unexpected(process_group.error());
    }
    if (start_token->empty()) {
      return std::unexpected(std::format("{}: an attested \"process\" needs a start token", record_context));
    }
    record.process_identity_ =
        store::effect_process_identity{.pid_ = *identity_pid, .start_token_ = *start_token, .process_group_ = *process_group};
  }

  return record;
}

auto verify_compatibility(const host_endpoint_record& record, const host_requirement& requirement)
    -> std::expected<void, incompatibility> {
  if (record.schema_version_ != endpoint_record_schema_version) {
    return fail(incompatibility_reason::record_schema,
                std::format("host publishes endpoint record schema {}; this build reads {}", record.schema_version_,
                            endpoint_record_schema_version));
  }
  if (record.identity_.protocol_version_ != requirement.identity_.protocol_version_) {
    return fail(incompatibility_reason::protocol_version,
                std::format("host serves protocol {}; caller requires {}", bounded(record.identity_.protocol_version_),
                            bounded(requirement.identity_.protocol_version_)));
  }
  if (record.identity_.state_digest_ != requirement.identity_.state_digest_) {
    return fail(incompatibility_reason::state_digest,
                std::format("host owns durable state {}; caller requires {}", abbreviate(record.identity_.state_digest_),
                            abbreviate(requirement.identity_.state_digest_)));
  }
  if (record.identity_.profile_fingerprint_ != requirement.identity_.profile_fingerprint_) {
    return fail(incompatibility_reason::profile_fingerprint,
                std::format("host froze configuration {}; caller requires {}", abbreviate(record.identity_.profile_fingerprint_),
                            abbreviate(requirement.identity_.profile_fingerprint_)));
  }
  if (requirement.catalog_digest_ && *requirement.catalog_digest_ != record.catalog_digest_) {
    return fail(incompatibility_reason::catalog_digest,
                std::format("host offers catalog {}; caller requires {}", abbreviate(record.catalog_digest_),
                            abbreviate(*requirement.catalog_digest_)));
  }
  return {};
}

auto classify_stale_endpoint(const stale_endpoint_evidence& evidence) -> endpoint_liveness {
  // The lock is the authority, and it is checked first and alone. No process classification can
  // promote a decision past this line, which is what makes a reused pid unable to displace a live
  // owner: a live owner holds this lock, so `lock_acquired_` is false and nothing else is read.
  if (!evidence.lock_acquired_) {
    return endpoint_liveness::live_owner;
  }
  if (!evidence.endpoint_present_) {
    return endpoint_liveness::reclaimable;
  }
  // We hold the lock, yet the recorded process is provably still the one that published the record.
  // Those two facts contradict each other, so refuse to act rather than displace a process that is
  // measurably alive.
  if (evidence.ownership_ == extension::process_ownership::owned) {
    return endpoint_liveness::indeterminate;
  }
  // `reused`, `foreign`, and `unknown` are all reclaimable, and for one reason: the lock already
  // established that the owner is gone. In particular `unknown` -- a host that could never attest
  // itself -- must not deadlock recovery, because there is nothing further that could ever resolve
  // it.
  return endpoint_liveness::reclaimable;
}

auto observe_record_ownership(const host_endpoint_record& record) -> extension::process_ownership {
  const auto                              key = operation_key_for(record);
  std::optional<extension::process_claim> recorded;
  if (record.process_identity_) {
    recorded = extension::process_claim{.identity_ = *record.process_identity_, .operation_key_ = key};
  }
  return extension::classify_process_ownership(recorded, extension::observe_process_start(record.pid_, key));
}

startup_lock::startup_lock(int descriptor, std::filesystem::path path) : _descriptor(descriptor), _path(std::move(path)) {
}

startup_lock::~startup_lock() {
  release();
}

startup_lock::startup_lock(startup_lock&& other) noexcept
    : _descriptor(std::exchange(other._descriptor, -1)), _path(std::move(other._path)) {
}

auto startup_lock::operator=(startup_lock&& other) noexcept -> startup_lock& {
  if (this != &other) {
    release();
    _descriptor = std::exchange(other._descriptor, -1);
    _path       = std::move(other._path);
  }
  return *this;
}

void startup_lock::release() {
  if (_descriptor >= 0) {
    // Closing the descriptor releases the `flock`. The lock *file* is deliberately left in place:
    // unlinking it would let the next caller create a fresh inode and lock that instead, so two
    // callers could hold "the" lock at once.
    ::close(_descriptor);
    _descriptor = -1;
  }
}

auto acquire_startup_lock(const std::filesystem::path& lock_path) -> std::expected<std::optional<startup_lock>, std::string> {
  const int descriptor = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, S_IRUSR | S_IWUSR);
  if (descriptor < 0) {
    return std::unexpected(std::format("failed to open {}: {}", lock_path.string(), std::strerror(errno)));
  }
  if (::flock(descriptor, LOCK_EX | LOCK_NB) != 0) {
    const int reason = errno;
    ::close(descriptor);
    if (reason == EWOULDBLOCK) {
      return std::optional<startup_lock>{};
    }
    return std::unexpected(std::format("failed to lock {}: {}", lock_path.string(), std::strerror(reason)));
  }
  return std::optional<startup_lock>{startup_lock{descriptor, lock_path}};
}

auto resolve_host_paths(const config::paths& layout, const host_identity& identity) -> host_paths {
  const auto digest = identity_digest(identity);
  return host_paths{
      .runtime_  = layout.runtime_,
      .lock_     = layout.runtime_ / std::format("host-{}.lock", digest),
      .endpoint_ = layout.runtime_ / std::format("host-{}.json", digest),
  };
}

auto publish_endpoint_record(const std::filesystem::path& endpoint_path, const host_endpoint_record& record)
    -> std::expected<void, std::string> {
  const auto encoded   = encode_endpoint_record(record);
  auto       temporary = endpoint_path;
  temporary += std::format(".{}.tmp", ::getpid());
  {
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output) {
      return std::unexpected(std::format("failed to open {}", temporary.string()));
    }
    output.write(encoded.data(), static_cast<std::streamsize>(encoded.size()));
    output.flush();
    if (!output) {
      return std::unexpected(std::format("failed to write {}", temporary.string()));
    }
  }
  std::error_code file_error;
  std::filesystem::permissions(temporary, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
                               std::filesystem::perm_options::replace, file_error);
  if (file_error) {
    std::filesystem::remove(temporary, file_error);
    return std::unexpected(std::format("failed to set owner-only permissions on {}", temporary.string()));
  }
  // Rename, not write-in-place: a concurrent reader observes the previous record or this one, never
  // a half-written one.
  std::filesystem::rename(temporary, endpoint_path, file_error);
  if (file_error) {
    std::error_code cleanup_error;
    std::filesystem::remove(temporary, cleanup_error);
    return std::unexpected(std::format("failed to publish {}: {}", endpoint_path.string(), file_error.message()));
  }
  return {};
}

auto read_endpoint_record(const std::filesystem::path& endpoint_path)
    -> std::expected<std::optional<host_endpoint_record>, std::string> {
  std::error_code file_error;
  if (!std::filesystem::exists(endpoint_path, file_error) || file_error) {
    return std::optional<host_endpoint_record>{};
  }
  std::ifstream input(endpoint_path, std::ios::binary);
  if (!input) {
    return std::optional<host_endpoint_record>{};
  }
  const std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  auto              decoded = decode_endpoint_record(text);
  if (!decoded) {
    return std::unexpected(decoded.error());
  }
  return std::optional<host_endpoint_record>{std::move(*decoded)};
}

auto retract_endpoint_record(const std::filesystem::path& endpoint_path) -> std::expected<void, std::string> {
  std::error_code file_error;
  std::filesystem::remove(endpoint_path, file_error);
  if (file_error) {
    return std::unexpected(std::format("failed to retract {}: {}", endpoint_path.string(), file_error.message()));
  }
  return {};
}

auto acquire_host(const bootstrap_options& options, const host_launcher& launcher)
    -> std::expected<host_session, bootstrap_error> {
  const auto paths = resolve_host_paths(options.layout_, options.requirement_.identity_);
  if (const auto prepared = ensure_runtime_directory(paths.runtime_); !prepared) {
    return boot_error(bootstrap_error_code::io, prepared.error());
  }

  const auto started  = std::chrono::steady_clock::now();
  const auto deadline = started + options.readiness_deadline_;

  for (;;) {
    // Step 1. Try to become the owner. This is the only liveness question asked, and its answer is
    // the kernel's: a live host holds this lock for its entire lifetime and the kernel releases it
    // on death, so failing here means a process owns the identity right now.
    auto lock = acquire_startup_lock(paths.lock_);
    if (!lock) {
      return boot_error(bootstrap_error_code::io, lock.error());
    }

    if (lock->has_value()) {
      // Step 2. We own startup. Anything published belongs to a previous owner that is provably
      // gone, but classify before removing it so a contradiction stops us rather than being
      // rounded off.
      auto                                published = read_endpoint_record(paths.endpoint_);
      std::optional<host_endpoint_record> previous;
      // An unreadable or unparsable record is one we can neither trust nor join. Holding the lock we
      // are entitled to replace it, and refusing to would leave the identity permanently unusable --
      // so it counts as present (it must be retracted) but yields no process claim at all.
      const bool endpoint_present = !published.has_value() || published->has_value();
      if (published && published->has_value()) {
        previous = **published;
      }

      const stale_endpoint_evidence evidence{
          .lock_acquired_    = true,
          .ownership_        = previous ? observe_record_ownership(*previous) : extension::process_ownership::unknown,
          .endpoint_present_ = endpoint_present,
      };
      switch (classify_stale_endpoint(evidence)) {
      case endpoint_liveness::indeterminate:
        return boot_error(bootstrap_error_code::indeterminate_owner,
                          std::format("endpoint at {} names a live process while its startup lock is free; refusing to "
                                      "reclaim it",
                                      paths.endpoint_.string()));
      case endpoint_liveness::live_owner:
        // Unreachable while `lock_acquired_` is true; the switch is exhaustive so a future rule
        // change cannot fall through into a launch.
        return boot_error(bootstrap_error_code::indeterminate_owner, "stale-endpoint evidence contradicts the held lock");
      case endpoint_liveness::reclaimable:
        break;
      }

      // Retract before launching, never after. Publication happens only at readiness, so from here
      // until this host serves there is no record for a waiter to join -- least of all the dead
      // predecessor's.
      if (evidence.endpoint_present_) {
        if (const auto retracted = retract_endpoint_record(paths.endpoint_); !retracted) {
          return boot_error(bootstrap_error_code::io, retracted.error());
        }
      }

      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
      auto launched = launcher(remaining > std::chrono::milliseconds::zero() ? remaining : std::chrono::milliseconds::zero());
      if (!launched) {
        // The lock is released with the returned `startup_lock` going out of scope, and nothing was
        // published, so the next caller finds a free identity and no record: "another caller can
        // recover" is a property of publishing last rather than of a timeout.
        return boot_error(bootstrap_error_code::initialization_failed, launched.error());
      }

      const auto pid         = static_cast<std::int64_t>(::getpid());
      const auto attestation = extension::attest_process_start(pid);

      host_endpoint_record record{
          .schema_version_ = endpoint_record_schema_version,
          .instance_id_    = crypto::random_hex_token(),
          .identity_       = options.requirement_.identity_,
          .socket_target_  = launched->socket_target_,
          .pid_            = pid,
          // No placeholder exists to write here. A host that cannot attest itself publishes no
          // typed identity at all, so a later `classify_process_ownership` receives `nullopt` and
          // answers `unknown` rather than comparing two invented tokens and concluding `owned`.
          .process_identity_   = attestation.identity_,
          .attestation_detail_ = bounded(attestation.detail_),
          .catalog_digest_     = launched->catalog_digest_,
          .ready_at_ms_        = now_epoch_ms(),
          // The caller's option is the policy, and the launcher overrides it only by saying so
          // explicitly. Reading the launch value unconditionally -- which is what this line did
          // before task 6740 -- meant `bootstrap_options::idle_retirement_ms_` was read by nothing,
          // so a caller that configured a grace published the launcher's default instead and the
          // record named a policy the host was not applying.
          .idle_retirement_ms_ = launched->idle_retirement_ms_.value_or(options.idle_retirement_ms_),
      };
      if (const auto write = publish_endpoint_record(paths.endpoint_, record); !write) {
        return boot_error(bootstrap_error_code::io, write.error());
      }
      return host_session{.role_ = bootstrap_role::owner, .record_ = std::move(record), .ownership_ = std::move(**lock)};
    }

    // Step 3. Another process owns startup. We never touch the lock again in this iteration and we
    // never touch the record at all: a waiter has no authority to reclaim anything.
    auto published = read_endpoint_record(paths.endpoint_);
    if (published && published->has_value()) {
      const auto& record = **published;
      // Probe before judging. A record left by a dead predecessor -- which the current owner has
      // taken the lock but not yet retracted -- must not be reported as an incompatible live host,
      // and must not be joined either.
      if (endpoint_answers(record.socket_target_)) {
        if (const auto compatible = verify_compatibility(record, options.requirement_); !compatible) {
          // A live host disagrees. Report it; never displace it. Reclamation needs the lock, which
          // this host is holding, so an incompatible host is structurally safe from us.
          return std::unexpected(bootstrap_error{.code_            = bootstrap_error_code::incompatible,
                                                 .detail_          = compatible.error().detail_,
                                                 .incompatibility_ = compatible.error()});
        }
        return host_session{.role_ = bootstrap_role::joined, .record_ = record, .ownership_ = {}};
      }
    }

    if (std::chrono::steady_clock::now() >= deadline) {
      return boot_error(bootstrap_error_code::readiness_timeout,
                        std::format("no compatible host became ready for {} within {} ms",
                                    abbreviate(identity_digest(options.requirement_.identity_)),
                                    options.readiness_deadline_.count()));
    }
    std::this_thread::sleep_for(options.poll_interval_);
  }
}

auto verify_session_current(const config::paths& layout, const host_session& session) -> std::expected<void, bootstrap_error> {
  const auto paths     = resolve_host_paths(layout, session.record_.identity_);
  auto       published = read_endpoint_record(paths.endpoint_);
  if (!published) {
    return boot_error(bootstrap_error_code::io, published.error());
  }
  if (!published->has_value()) {
    // Retracted, not timed out. Nothing was waited for and no deadline elapsed: the record was
    // removed, which is precisely what task 6476's drain does before releasing ownership. Reporting
    // that as `readiness_timeout` would tell every drained caller it timed out.
    return boot_error(bootstrap_error_code::instance_retired,
                      std::format("instance {} retracted its endpoint", abbreviate(session.record_.instance_id_)));
  }
  const auto& current = **published;
  if (current.instance_id_ != session.record_.instance_id_) {
    return std::unexpected(bootstrap_error{
        .code_   = bootstrap_error_code::incompatible,
        .detail_ = bounded(std::format("a different host instance {} now serves this identity; the session bound {}",
                                       abbreviate(current.instance_id_), abbreviate(session.record_.instance_id_))),
        .incompatibility_ =
            incompatibility{.reason_ = incompatibility_reason::state_digest, .detail_ = "host instance was replaced"}});
  }

  // The record matching proves only that nobody *replaced* it, and that is the weakest of the three
  // questions. A crashed owner never retracts, so after the failure this module is built around the
  // record is still on disk and still matches -- a session bound to a host that no longer exists
  // looks byte-for-byte like a session bound to a healthy one. Liveness must be established, not
  // inferred from the identifier.
  //
  // The lock is the authoritative question, and it is asked first, exactly as `acquire_host` asks
  // it. An owner holds it for its whole lifetime and the kernel releases it on death by any means,
  // so finding it free proves the bound owner is gone. `flock` conflicts per open file description
  // rather than per process, so this stays decisive when the caller *is* the owner: its own held
  // descriptor refuses the probe. The probe is shared rather than exclusive so that two callers
  // asking about one dead owner at the same moment cannot mistake each other for it.
  const auto held = identity_lock_is_held(paths.lock_);
  if (!held) {
    return boot_error(bootstrap_error_code::io, held.error());
  }
  if (!*held) {
    return boot_error(bootstrap_error_code::instance_retired,
                      std::format("instance {} left its endpoint published but no longer holds this identity's startup "
                                  "lock; its host is gone",
                                  abbreviate(session.record_.instance_id_)));
  }

  // Then the endpoint, which answers the one question the lock cannot: a process can hold the lock
  // while its listener has stopped serving. This is corroboration, never authority -- and it is not
  // interchangeable with the lock probe in the other direction either, because a socket that
  // answers may be answered by a *different* identity's host. The socket path is fixed and shared
  // across identities, so the record and the answering listener can disagree about whose they are;
  // only the free lock above catches that.
  if (!endpoint_answers(current.socket_target_)) {
    return boot_error(bootstrap_error_code::instance_retired,
                      std::format("instance {} still holds this identity but its endpoint no longer answers",
                                  abbreviate(session.record_.instance_id_)));
  }
  return {};
}

} // namespace centurion::host
