/**
 * @file
 * @brief Verifies on-demand shared-host bootstrap: exclusive startup, ownership lifetime, bounded
 *        readiness, profile/catalog compatibility, and stale-endpoint recovery (ADR-0049).
 *
 * Two claims here are the ones a test can most easily *look* like it is making without actually
 * making, so both carry a control that fails when the mechanism is removed.
 *
 * The first is exclusive startup. A racing harness that never observes a double start proves
 * nothing unless the same harness can observe one, so the concurrency case runs its threads twice:
 * once through `acquire_host`, where exactly one launch is required, and once through a bootstrap
 * with the lock deliberately bypassed, where more than one launch is *required* to occur. If the
 * second run were quiet, the first would be measuring the harness rather than the lock.
 *
 * The second is that stale-endpoint recovery may not remove a live owner on reused-pid evidence.
 * That is asserted across the classifier's whole truth table -- so it cannot pass by always
 * answering `live_owner` -- and again end to end against a real live process whose recorded start
 * token has been mutated, which is exactly what a recycled pid looks like.
 * @see docs/adr/0049-on-demand-shared-host-ownership.md
 */
#include <catch2/catch_test_macros.hpp>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

import centurion.config;
import centurion.crypto;
import centurion.extension;
import centurion.host;
import centurion.store;
import std;

namespace {

namespace ext = centurion::extension;
namespace hst = centurion::host;
namespace st  = centurion::store;

/** @brief An isolated `~/.centurion`-shaped layout plus short socket paths for probe listeners. */
class host_workspace {
  std::filesystem::path              _path;
  std::vector<std::filesystem::path> _sockets;
  std::vector<int>                   _listeners;
  // Launchers run on the racing threads, so this helper is called concurrently. It therefore takes
  // a lock and reports failure by value: a Catch2 assertion raised off the main thread aborts the
  // process instead of failing the case.
  mutable std::mutex _guard;

public:
  explicit host_workspace(std::string_view name)
      : _path(std::filesystem::temp_directory_path() /
              std::format("centurion-host-{}-{}", name, std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::filesystem::create_directories(_path);
  }

  ~host_workspace() {
    for (const int descriptor : _listeners) {
      ::close(descriptor);
    }
    std::error_code ignored;
    for (const auto& socket : _sockets) {
      std::filesystem::remove(socket, ignored);
    }
    std::filesystem::remove_all(_path, ignored);
  }

  host_workspace(const host_workspace&)                    = delete;
  auto operator=(const host_workspace&) -> host_workspace& = delete;

  [[nodiscard]] auto layout() const -> centurion::config::paths {
    const auto resolved = centurion::config::resolve_paths(_path);
    REQUIRE(resolved.has_value());
    return *resolved;
  }

  [[nodiscard]] auto database_path() const -> std::filesystem::path {
    return _path / "centurion.db";
  }

  /**
   * @brief Bind and listen on a real `AF_UNIX` socket, so a published endpoint genuinely answers.
   *
   * Kept in the system temporary directory rather than beneath the workspace because `sun_path` is
   * about a hundred bytes and a nested workspace path can exceed it.
   */
  auto open_listener() -> std::expected<std::string, std::string> {
    static std::atomic<std::uint64_t> counter{0};
    const auto      path = std::filesystem::temp_directory_path() /
                           std::format("cent-h-{}-{}.sock", ::getpid(), counter.fetch_add(1, std::memory_order_relaxed));
    std::error_code ignored;
    std::filesystem::remove(path, ignored);

    const std::string text = path.string();
    sockaddr_un       address{};
    if (text.size() >= sizeof(address.sun_path)) {
      return std::unexpected(std::format("socket path {} exceeds sun_path", text));
    }
    const int descriptor = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (descriptor < 0) {
      return std::unexpected(std::string("socket() failed"));
    }
    address.sun_family = AF_UNIX;
    std::memcpy(static_cast<void*>(address.sun_path), text.data(), text.size());
    if (::bind(descriptor, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 || ::listen(descriptor, 8) != 0) {
      ::close(descriptor);
      return std::unexpected(std::format("failed to listen on {}", text));
    }

    const std::scoped_lock held(_guard);
    _listeners.push_back(descriptor);
    _sockets.push_back(path);
    return std::format("unix:{}", text);
  }
};

auto sample_identity(const host_workspace& workspace, std::string fingerprint = "fingerprint-a") -> hst::host_identity {
  return hst::host_identity{.protocol_version_    = std::string(hst::canonical_protocol_version),
                            .state_digest_        = hst::canonical_state_digest(workspace.database_path()),
                            .profile_fingerprint_ = std::move(fingerprint)};
}

auto empty_catalog_digest() -> std::string {
  return hst::catalog_digest({});
}

/** @brief A launcher that opens a real listening socket and counts how many times it was invoked. */
auto counting_launcher(host_workspace& workspace, std::atomic<int>& launches, std::string catalog = empty_catalog_digest())
    -> hst::host_launcher {
  return [&workspace, &launches,
          catalog = std::move(catalog)](std::chrono::milliseconds) -> std::expected<hst::host_launch, std::string> {
    launches.fetch_add(1, std::memory_order_relaxed);
    auto listener = workspace.open_listener();
    if (!listener) {
      return std::unexpected(listener.error());
    }
    return hst::host_launch{
        .socket_target_ = *listener, .catalog_digest_ = catalog, .idle_retirement_ms_ = hst::default_idle_retirement.count()};
  };
}

/**
 * @brief Strict UTF-8 validator, so a truncation claim is checked rather than assumed.
 *
 * Deliberately strict: it rejects overlong encodings, surrogates, and anything above U+10FFFF, so a
 * truncation that leaves a lone continuation byte or a half-written sequence cannot pass.
 */
auto is_valid_utf8(std::string_view text) -> bool {
  std::size_t index = 0;
  while (index < text.size()) {
    const auto    lead      = static_cast<unsigned char>(text[index]);
    std::size_t   length    = 0;
    std::uint32_t codepoint = 0;
    if (lead < 0x80U) {
      length    = 1;
      codepoint = lead;
    } else if ((lead & 0xE0U) == 0xC0U) {
      length    = 2;
      codepoint = lead & 0x1FU;
    } else if ((lead & 0xF0U) == 0xE0U) {
      length    = 3;
      codepoint = lead & 0x0FU;
    } else if ((lead & 0xF8U) == 0xF0U) {
      length    = 4;
      codepoint = lead & 0x07U;
    } else {
      return false;
    }
    if (index + length > text.size()) {
      return false;
    }
    for (std::size_t offset = 1; offset < length; ++offset) {
      const auto continuation = static_cast<unsigned char>(text[index + offset]);
      if ((continuation & 0xC0U) != 0x80U) {
        return false;
      }
      codepoint = (codepoint << 6U) | (continuation & 0x3FU);
    }
    if ((length == 2 && codepoint < 0x80U) || (length == 3 && codepoint < 0x800U) || (length == 4 && codepoint < 0x10000U) ||
        codepoint > 0x10FFFFU || (codepoint >= 0xD800U && codepoint <= 0xDFFFU)) {
      return false;
    }
    index += length;
  }
  return true;
}

} // namespace

TEST_CASE("a cold caller becomes the startup owner, publishes readiness, and a later caller joins that same instance",
          "[host][bootstrap][SCN-2666]") {
  host_workspace   workspace("happy-path");
  std::atomic<int> launches{0};
  const auto       layout   = workspace.layout();
  const auto       identity = sample_identity(workspace);

  const hst::bootstrap_options options{.layout_             = layout,
                                       .requirement_        = {.identity_ = identity, .catalog_digest_ = empty_catalog_digest()},
                                       .readiness_deadline_ = std::chrono::milliseconds{2'000},
                                       .poll_interval_      = std::chrono::milliseconds{5},
                                       .idle_retirement_ms_ = hst::default_idle_retirement.count()};

  auto owner = hst::acquire_host(options, counting_launcher(workspace, launches));
  INFO((owner.has_value() ? std::string_view{} : owner.error().detail_));
  REQUIRE(owner.has_value());
  CHECK(owner->role_ == hst::bootstrap_role::owner);
  CHECK(owner->ownership_.held());
  CHECK(owner->record_.identity_ == identity);
  CHECK(owner->record_.pid_ == static_cast<std::int64_t>(::getpid()));
  CHECK(owner->record_.ready_at_ms_ > 0);
  CHECK(launches.load() == 1);

  // Readiness is published, and only after the launcher returned.
  const auto paths     = hst::resolve_host_paths(layout, identity);
  auto       published = hst::read_endpoint_record(paths.endpoint_);
  REQUIRE(published.has_value());
  REQUIRE(published->has_value());
  CHECK((*published)->instance_id_ == owner->record_.instance_id_);

  // The record is owner-only, like every other file beneath `~/.centurion/runtime`.
  CHECK((std::filesystem::status(paths.endpoint_).permissions() & ~std::filesystem::perms::owner_all) ==
        std::filesystem::perms::none);

  // A second caller verifies compatibility and attaches; it must not start a second host, which is
  // the assertion that fails the moment the join path stops consulting the published record.
  auto joined = hst::acquire_host(options, counting_launcher(workspace, launches));
  INFO((joined.has_value() ? std::string_view{} : joined.error().detail_));
  REQUIRE(joined.has_value());
  CHECK(joined->role_ == hst::bootstrap_role::joined);
  CHECK_FALSE(joined->ownership_.held());
  CHECK(joined->record_.instance_id_ == owner->record_.instance_id_);
  CHECK(joined->record_.socket_target_ == owner->record_.socket_target_);
  CHECK(launches.load() == 1);

  // The session still names the instance it bound to.
  CHECK(hst::verify_session_current(layout, *joined).has_value());
}

TEST_CASE("an inspection against a valid new profile starts, reports an empty catalog, and keeps nothing alive by itself",
          "[host][bootstrap][SCN-2667]") {
  host_workspace   workspace("empty-inspection");
  std::atomic<int> launches{0};
  const auto       layout   = workspace.layout();
  const auto       identity = sample_identity(workspace);

  // An empty catalog is a fact, not a missing one: it digests to a stable value that differs from
  // every non-empty catalog, so "this host has installed nothing" is comparable rather than an error.
  const auto empty = empty_catalog_digest();
  CHECK_FALSE(empty.empty());
  CHECK(empty == hst::catalog_digest({}));
  const std::array populated{hst::catalog_entry{.name_ = "acme.reindex", .version_ = 1, .published_ = true}};
  CHECK(hst::catalog_digest(populated) != empty);

  // Enumeration order must not change the digest, or two callers reading one catalog would disagree.
  const std::array forward{hst::catalog_entry{.name_ = "a", .version_ = 1, .published_ = true},
                           hst::catalog_entry{.name_ = "b", .version_ = 2, .published_ = false}};
  const std::array reversed{hst::catalog_entry{.name_ = "b", .version_ = 2, .published_ = false},
                            hst::catalog_entry{.name_ = "a", .version_ = 1, .published_ = true}};
  CHECK(hst::catalog_digest(forward) == hst::catalog_digest(reversed));

  const hst::bootstrap_options options{.layout_             = layout,
                                       .requirement_        = {.identity_ = identity, .catalog_digest_ = empty},
                                       .readiness_deadline_ = std::chrono::milliseconds{2'000},
                                       .poll_interval_      = std::chrono::milliseconds{5},
                                       .idle_retirement_ms_ = hst::default_idle_retirement.count()};

  auto owner = hst::acquire_host(options, counting_launcher(workspace, launches, empty));
  INFO((owner.has_value() ? std::string_view{} : owner.error().detail_));
  REQUIRE(owner.has_value());
  CHECK(owner->record_.catalog_digest_ == empty);
  // The idle policy is carried, not applied: task 6475 owns retirement, and nothing here holds the
  // host open on history's behalf.
  CHECK(owner->record_.idle_retirement_ms_ == hst::default_idle_retirement.count());

  const auto paths = hst::resolve_host_paths(layout, identity);
  SECTION("a joined session holds nothing that keeps the host alive") {
    {
      auto joined = hst::acquire_host(options, counting_launcher(workspace, launches, empty));
      REQUIRE(joined.has_value());
      REQUIRE(joined->role_ == hst::bootstrap_role::joined);
      CHECK_FALSE(joined->ownership_.held());
    }
    // Releasing the inspection changed nothing: the owner still holds the identity and its record
    // is untouched. A joined caller has no lease to expire and no record to retract.
    CHECK(owner->ownership_.held());
    auto still = hst::read_endpoint_record(paths.endpoint_);
    REQUIRE(still.has_value());
    REQUIRE(still->has_value());
    CHECK((*still)->instance_id_ == owner->record_.instance_id_);
  }

  SECTION("releasing ownership frees the identity for the next startup owner") {
    owner->ownership_.release();
    CHECK_FALSE(owner->ownership_.held());
    auto reacquired = hst::acquire_startup_lock(paths.lock_);
    REQUIRE(reacquired.has_value());
    CHECK(reacquired->has_value());
  }
}

TEST_CASE("a failed launch releases startup ownership, publishes nothing, and lets the next caller recover",
          "[host][bootstrap][SCN-2668]") {
  host_workspace workspace("initialization-failure");
  const auto     layout   = workspace.layout();
  const auto     identity = sample_identity(workspace);
  const auto     paths    = hst::resolve_host_paths(layout, identity);

  const hst::bootstrap_options options{.layout_             = layout,
                                       .requirement_        = {.identity_ = identity, .catalog_digest_ = std::nullopt},
                                       .readiness_deadline_ = std::chrono::milliseconds{500},
                                       .poll_interval_      = std::chrono::milliseconds{5},
                                       .idle_retirement_ms_ = hst::default_idle_retirement.count()};

  auto refused = hst::acquire_host(options, [](std::chrono::milliseconds) -> std::expected<hst::host_launch, std::string> {
    return std::unexpected(std::string(600, 'x'));
  });
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == hst::bootstrap_error_code::initialization_failed);
  // Diagnostics are bounded, so a launcher cannot grow the message it is reported through.
  CHECK(refused.error().detail_.size() <= hst::max_diagnostic_bytes);
  CHECK_FALSE(refused.error().detail_.empty());

  // Nothing was published, because publication happens only after readiness. This is the assertion
  // that fails if publication is ever hoisted ahead of the launcher.
  auto published = hst::read_endpoint_record(paths.endpoint_);
  REQUIRE(published.has_value());
  CHECK_FALSE(published->has_value());

  // And ownership was released, so the next caller is not locked out by the failed attempt.
  std::atomic<int> launches{0};
  auto             recovered = hst::acquire_host(options, counting_launcher(workspace, launches));
  INFO((recovered.has_value() ? std::string_view{} : recovered.error().detail_));
  REQUIRE(recovered.has_value());
  CHECK(recovered->role_ == hst::bootstrap_role::owner);
  CHECK(launches.load() == 1);
}

TEST_CASE("a waiter whose owner never publishes times out with a bounded diagnostic and starts nothing",
          "[host][bootstrap][SCN-2668]") {
  host_workspace workspace("readiness-timeout");
  const auto     layout   = workspace.layout();
  const auto     identity = sample_identity(workspace);
  const auto     paths    = hst::resolve_host_paths(layout, identity);
  REQUIRE((std::filesystem::create_directories(paths.runtime_) || std::filesystem::is_directory(paths.runtime_)));

  // Stand in for an owner that took the lock and is still coming up.
  auto held = hst::acquire_startup_lock(paths.lock_);
  REQUIRE(held.has_value());
  REQUIRE(held->has_value());

  std::atomic<int>             launches{0};
  const hst::bootstrap_options options{.layout_             = layout,
                                       .requirement_        = {.identity_ = identity, .catalog_digest_ = std::nullopt},
                                       .readiness_deadline_ = std::chrono::milliseconds{80},
                                       .poll_interval_      = std::chrono::milliseconds{5},
                                       .idle_retirement_ms_ = hst::default_idle_retirement.count()};

  auto waited = hst::acquire_host(options, counting_launcher(workspace, launches));
  REQUIRE_FALSE(waited.has_value());
  CHECK(waited.error().code_ == hst::bootstrap_error_code::readiness_timeout);
  CHECK(waited.error().detail_.size() <= hst::max_diagnostic_bytes);
  // The waiter never launched a competing host, which is the whole point of losing the lock.
  CHECK(launches.load() == 0);

  // Once the owner goes away the identity is recoverable, with no cleanup of any kind.
  (*held)->release();
  auto recovered = hst::acquire_host(options, counting_launcher(workspace, launches));
  INFO((recovered.has_value() ? std::string_view{} : recovered.error().detail_));
  REQUIRE(recovered.has_value());
  CHECK(recovered->role_ == hst::bootstrap_role::owner);
  CHECK(launches.load() == 1);
}

TEST_CASE("a live host whose catalog the caller does not accept is reported, never displaced", "[host][bootstrap][SCN-2668]") {
  host_workspace   workspace("incompatible-catalog");
  std::atomic<int> launches{0};
  const auto       layout   = workspace.layout();
  const auto       identity = sample_identity(workspace);
  const auto       paths    = hst::resolve_host_paths(layout, identity);

  const std::array installed{hst::catalog_entry{.name_ = "acme.reindex", .version_ = 1, .published_ = true}};
  const auto       served = hst::catalog_digest(installed);

  hst::bootstrap_options options{.layout_             = layout,
                                 .requirement_        = {.identity_ = identity, .catalog_digest_ = served},
                                 .readiness_deadline_ = std::chrono::milliseconds{2'000},
                                 .poll_interval_      = std::chrono::milliseconds{5},
                                 .idle_retirement_ms_ = hst::default_idle_retirement.count()};

  auto owner = hst::acquire_host(options, counting_launcher(workspace, launches, served));
  REQUIRE(owner.has_value());
  REQUIRE(owner->role_ == hst::bootstrap_role::owner);

  // A caller that requires a catalog this host does not offer.
  const std::array wanted{hst::catalog_entry{.name_ = "acme.reindex", .version_ = 2, .published_ = true}};
  options.requirement_.catalog_digest_ = hst::catalog_digest(wanted);

  auto refused = hst::acquire_host(options, counting_launcher(workspace, launches, served));
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == hst::bootstrap_error_code::incompatible);
  REQUIRE(refused.error().incompatibility_.has_value());
  CHECK(refused.error().incompatibility_->reason_ == hst::incompatibility_reason::catalog_digest);
  CHECK(refused.error().detail_.size() <= hst::max_diagnostic_bytes);

  // Nothing was attached, and nothing was displaced. The refusal cannot reclaim because reclamation
  // needs the lock, which the live host is holding -- these three assertions fail together if that
  // ever stops being true.
  CHECK(launches.load() == 1);
  CHECK(owner->ownership_.held());
  auto untouched = hst::read_endpoint_record(paths.endpoint_);
  REQUIRE(untouched.has_value());
  REQUIRE(untouched->has_value());
  CHECK((*untouched)->instance_id_ == owner->record_.instance_id_);
}

TEST_CASE("compatibility refuses every disagreement it is given, with bounded digest-only detail",
          "[host][bootstrap][SCN-2668]") {
  host_workspace workspace("compatibility");
  const auto     identity = sample_identity(workspace);
  const auto     catalog  = empty_catalog_digest();

  const hst::host_endpoint_record record{.schema_version_     = hst::endpoint_record_schema_version,
                                         .instance_id_        = "instance-1",
                                         .identity_           = identity,
                                         .socket_target_      = "unix:/tmp/absent.sock",
                                         .pid_                = 4242,
                                         .process_identity_   = std::nullopt,
                                         .attestation_detail_ = "",
                                         .catalog_digest_     = catalog,
                                         .ready_at_ms_        = 1,
                                         .idle_retirement_ms_ = hst::default_idle_retirement.count()};

  CHECK(hst::verify_compatibility(record, {.identity_ = identity, .catalog_digest_ = std::nullopt}).has_value());
  CHECK(hst::verify_compatibility(record, {.identity_ = identity, .catalog_digest_ = catalog}).has_value());

  const auto expect = [&record](hst::host_requirement requirement, hst::incompatibility_reason reason) {
    auto result = hst::verify_compatibility(record, requirement);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().reason_ == reason);
    CHECK(result.error().detail_.size() <= hst::max_diagnostic_bytes);
    CHECK_FALSE(result.error().detail_.empty());
  };

  auto other              = identity;
  other.protocol_version_ = "centurion.v2";
  expect({.identity_ = other, .catalog_digest_ = std::nullopt}, hst::incompatibility_reason::protocol_version);

  other               = identity;
  other.state_digest_ = centurion::crypto::sha256_hex("a different database");
  expect({.identity_ = other, .catalog_digest_ = std::nullopt}, hst::incompatibility_reason::state_digest);

  other                      = identity;
  other.profile_fingerprint_ = "fingerprint-b";
  expect({.identity_ = other, .catalog_digest_ = std::nullopt}, hst::incompatibility_reason::profile_fingerprint);

  expect({.identity_ = identity, .catalog_digest_ = centurion::crypto::sha256_hex("another catalog")},
         hst::incompatibility_reason::catalog_digest);

  auto ancient            = record;
  ancient.schema_version_ = hst::endpoint_record_schema_version + 1U;
  auto stale              = hst::verify_compatibility(ancient, {.identity_ = identity, .catalog_digest_ = std::nullopt});
  REQUIRE_FALSE(stale.has_value());
  CHECK(stale.error().reason_ == hst::incompatibility_reason::record_schema);

  // A digest never appears in full in a diagnostic, so a refusal cannot be used to read one back.
  auto leaked = hst::verify_compatibility(
      record, {.identity_ = identity, .catalog_digest_ = centurion::crypto::sha256_hex("another catalog")});
  REQUIRE_FALSE(leaked.has_value());
  CHECK_FALSE(leaked.error().detail_.contains(catalog));
}

TEST_CASE("an endpoint record round-trips, and fails closed on every shape a placeholder identity would arrive in",
          "[host][bootstrap][SCN-2668]") {
  host_workspace workspace("record-grammar");
  const auto     identity = sample_identity(workspace);

  hst::host_endpoint_record record{
      .schema_version_   = hst::endpoint_record_schema_version,
      .instance_id_      = "instance-7",
      .identity_         = identity,
      .socket_target_    = R"(unix:/tmp/with "quotes" and \backslash.sock)",
      .pid_              = 4242,
      .process_identity_ = st::effect_process_identity{.pid_ = 4242, .start_token_ = "boot-7:191919", .process_group_ = "pgid-1"},
      .attestation_detail_ = "",
      .catalog_digest_     = empty_catalog_digest(),
      .ready_at_ms_        = 1'792'000'000'000,
      .idle_retirement_ms_ = 60'000};

  auto decoded = hst::decode_endpoint_record(hst::encode_endpoint_record(record));
  INFO((decoded.has_value() ? std::string_view{} : decoded.error()));
  REQUIRE(decoded.has_value());
  CHECK(decoded->instance_id_ == record.instance_id_);
  CHECK(decoded->socket_target_ == record.socket_target_);
  CHECK(decoded->identity_ == record.identity_);
  CHECK(decoded->process_identity_ == record.process_identity_);
  CHECK(decoded->attested());

  record.process_identity_   = std::nullopt;
  record.attestation_detail_ = "no authoritative start marker on this platform";
  auto unattested            = hst::decode_endpoint_record(hst::encode_endpoint_record(record));
  REQUIRE(unattested.has_value());
  CHECK_FALSE(unattested->attested());
  CHECK_FALSE(unattested->process_identity_.has_value());
  // The flag is derived from the identity's presence, so the two can never disagree on the wire.
  CHECK(hst::encode_endpoint_record(record).contains(R"("attested":false)"));
  CHECK(hst::encode_endpoint_record(record).contains(R"("process":null)"));

  const auto rejected = [](std::string_view text) {
    auto result = hst::decode_endpoint_record(text);
    REQUIRE_FALSE(result.has_value());
    CHECK_FALSE(result.error().empty());
  };

  const std::string valid = hst::encode_endpoint_record(*decoded);
  rejected(R"([])");
  rejected(R"({"schema":1})");
  // A record that claims attestation while carrying no identity is the exact shape a substituted
  // placeholder would need; refuse it rather than trusting half of it.
  {
    std::string contradiction = valid;
    const auto  position      = contradiction.find(R"("process":{)");
    REQUIRE(position != std::string::npos);
    const auto end = contradiction.find('}', position);
    contradiction.replace(position, end + 1 - position, R"("process":null)");
    rejected(contradiction);
  }
  {
    std::string mismatched = valid;
    const auto  position   = mismatched.find(R"("process":{"pid":4242)");
    REQUIRE(position != std::string::npos);
    mismatched.replace(position, std::string_view{R"("process":{"pid":4242)"}.size(), R"("process":{"pid":4243)");
    rejected(mismatched);
  }
  {
    std::string unknown_key = valid;
    unknown_key.insert(1, R"("surprise":1,)");
    rejected(unknown_key);
  }
  {
    // Every declared member is required, so a reader never fills one in from a default and then
    // trusts the rest of the record.
    std::string missing  = valid;
    const auto  position = missing.find(R"("attestation_detail":)");
    REQUIRE(position != std::string::npos);
    const auto end = missing.find(',', missing.find(':', position + 21));
    missing.erase(position, end + 1 - position);
    rejected(missing);
  }
  {
    std::string wrong_schema = valid;
    wrong_schema.replace(wrong_schema.find(R"("schema":1)"), std::string_view{R"("schema":1)"}.size(), R"("schema":2)");
    rejected(wrong_schema);
  }
}

TEST_CASE("a catalog digest cannot be forged by a bundle name that impersonates a field or entry boundary",
          "[host][bootstrap][SCN-2667]") {
  // Two entries, canonicalized and joined.
  const std::array honest{hst::catalog_entry{.name_ = "a", .version_ = 1, .published_ = true},
                          hst::catalog_entry{.name_ = "b", .version_ = 2, .published_ = false}};

  // One entry whose *name* replays the separators the canonical form uses, so that without a length
  // prefix it would canonicalize byte-for-byte into the two-entry form above. This is a real
  // collision, not a hypothetical one: the two catalogs describe different hosts.
  const std::array forged{
      hst::catalog_entry{.name_ = std::string("a\x1f") + "1\x1f" + "1\x1e" + "b", .version_ = 2, .published_ = false}};

  CHECK(hst::catalog_digest(honest) != hst::catalog_digest(forged));

  // The same for a field boundary inside a single entry.
  const std::array plain{hst::catalog_entry{.name_ = "acme", .version_ = 11, .published_ = true}};
  const std::array shifted{hst::catalog_entry{.name_ = std::string("acme\x1f") + "1", .version_ = 1, .published_ = true}};
  CHECK(hst::catalog_digest(plain) != hst::catalog_digest(shifted));
}

TEST_CASE("a bounded diagnostic is truncated at every offset without ever splitting a character", "[host][bootstrap][SCN-2668]") {
  host_workspace workspace("bounded-truncation");
  const auto     identity = sample_identity(workspace);

  // Sweep the cut across every position of a multi-byte run, at each of the three multi-byte
  // widths, so no single lucky alignment can carry the claim.
  for (const std::string_view character : {"\u00e9", "\u20ac", "\U0001f600"}) {
    for (std::size_t pad = 0; pad <= 8; ++pad) {
      std::string detail(pad, 'x');
      while (detail.size() < hst::max_diagnostic_bytes + 32U) {
        detail += character;
      }
      REQUIRE(is_valid_utf8(detail));

      const hst::host_endpoint_record record{.schema_version_     = hst::endpoint_record_schema_version,
                                             .instance_id_        = "instance-truncation",
                                             .identity_           = identity,
                                             .socket_target_      = "unix:/tmp/absent.sock",
                                             .pid_                = 4242,
                                             .process_identity_   = std::nullopt,
                                             .attestation_detail_ = detail,
                                             .catalog_digest_     = empty_catalog_digest(),
                                             .ready_at_ms_        = 1,
                                             .idle_retirement_ms_ = 60'000};
      auto                            decoded = hst::decode_endpoint_record(hst::encode_endpoint_record(record));
      INFO(std::format("width={} pad={}", character.size(), pad));
      REQUIRE(decoded.has_value());
      CHECK(decoded->attestation_detail_.size() <= hst::max_diagnostic_bytes);
      // The load-bearing half: bounded output is still well-formed text, not a severed sequence.
      CHECK(is_valid_utf8(decoded->attestation_detail_));
      CHECK(decoded->attestation_detail_ == detail.substr(0, decoded->attestation_detail_.size()));
      // And it is trimmed no further than necessary: at most one character was dropped past the cap.
      CHECK(decoded->attestation_detail_.size() + character.size() > hst::max_diagnostic_bytes);
    }
  }
}

TEST_CASE("exactly one of many concurrent first callers owns an identity, and the rest reach that same owner",
          "[host][bootstrap][concurrency][SCN-2669]") {
  constexpr int contenders = 8;

  host_workspace   workspace("concurrent-startup");
  std::atomic<int> launches{0};
  const auto       layout   = workspace.layout();
  const auto       identity = sample_identity(workspace);

  const hst::bootstrap_options options{.layout_             = layout,
                                       .requirement_        = {.identity_ = identity, .catalog_digest_ = empty_catalog_digest()},
                                       .readiness_deadline_ = std::chrono::milliseconds{5'000},
                                       .poll_interval_      = std::chrono::milliseconds{2},
                                       .idle_retirement_ms_ = hst::default_idle_retirement.count()};

  std::mutex               guard;
  std::vector<std::string> instances;
  std::atomic<int>         owners{0};
  std::atomic<int>         joins{0};
  std::latch               ready(contenders);
  {
    std::vector<std::jthread> racers;
    racers.reserve(contenders);
    for (int index = 0; index < contenders; ++index) {
      racers.emplace_back([&] {
        // Release every thread at once so they contend on the lock rather than queueing behind
        // each other's setup.
        ready.arrive_and_wait();
        auto session = hst::acquire_host(options, counting_launcher(workspace, launches));
        if (!session) {
          return;
        }
        if (session->role_ == hst::bootstrap_role::owner) {
          owners.fetch_add(1, std::memory_order_relaxed);
          // The owner must outlive every waiter, or the identity would be released mid-race and a
          // second thread could legitimately become a second owner.
          std::this_thread::sleep_for(std::chrono::milliseconds{200});
        } else {
          joins.fetch_add(1, std::memory_order_relaxed);
        }
        const std::scoped_lock held(guard);
        instances.push_back(session->record_.instance_id_);
      });
    }
  }

  // Exactly one live host owns that identity, and every successful call reached it.
  CHECK(owners.load() == 1);
  CHECK(launches.load() == 1);
  CHECK(joins.load() == contenders - 1);
  REQUIRE(instances.size() == static_cast<std::size_t>(contenders));
  CHECK(std::ranges::all_of(instances, [&](const std::string& value) { return value == instances.front(); }));
}

TEST_CASE("negative control: the same racing harness does observe a double start when the startup lock is bypassed",
          "[host][bootstrap][concurrency][negative-control][SCN-2669]") {
  constexpr int contenders = 8;

  host_workspace   workspace("concurrent-startup-control");
  std::atomic<int> launches{0};
  const auto       layout   = workspace.layout();
  const auto       identity = sample_identity(workspace);
  const auto       paths    = hst::resolve_host_paths(layout, identity);
  REQUIRE((std::filesystem::create_directories(paths.runtime_) || std::filesystem::is_directory(paths.runtime_)));

  // Deliberately the *same* check-then-launch shape `acquire_host` performs, minus the one thing
  // that makes it safe: the lock. Without this control, the case above would be measuring whether
  // eight threads happen to serialize, not whether the lock excludes them.
  const auto bypassed = [&] {
    auto published = hst::read_endpoint_record(paths.endpoint_);
    if (published && published->has_value()) {
      return;
    }
    auto launcher = counting_launcher(workspace, launches);
    auto launched = launcher(std::chrono::milliseconds{1'000});
    if (!launched) {
      return;
    }
    hst::host_endpoint_record record{.schema_version_     = hst::endpoint_record_schema_version,
                                     .instance_id_        = centurion::crypto::random_hex_token(),
                                     .identity_           = identity,
                                     .socket_target_      = launched->socket_target_,
                                     .pid_                = static_cast<std::int64_t>(::getpid()),
                                     .process_identity_   = std::nullopt,
                                     .attestation_detail_ = "control",
                                     .catalog_digest_     = launched->catalog_digest_,
                                     .ready_at_ms_        = 1,
                                     .idle_retirement_ms_ = hst::default_idle_retirement.count()};
    static_cast<void>(hst::publish_endpoint_record(paths.endpoint_, record));
  };

  std::latch ready(contenders);
  {
    std::vector<std::jthread> racers;
    racers.reserve(contenders);
    for (int index = 0; index < contenders; ++index) {
      racers.emplace_back([&] {
        ready.arrive_and_wait();
        bypassed();
      });
    }
  }

  // The harness can see the failure. If this ever stops being true the exclusivity case above stops
  // proving anything, and this control fails loudly rather than the real case passing quietly.
  CHECK(launches.load() > 1);
}

TEST_CASE("the startup lock, and only the startup lock, decides whether a published endpoint may be reclaimed",
          "[host][bootstrap][SCN-2669]") {
  using hst::endpoint_liveness;
  constexpr std::array ownerships{ext::process_ownership::owned, ext::process_ownership::reused, ext::process_ownership::foreign,
                                  ext::process_ownership::unknown};

  // Whole truth table, so this cannot pass by answering `live_owner` to everything.
  for (const auto ownership : ownerships) {
    for (const bool present : {false, true}) {
      // Without the lock the answer is `live_owner` for every classification there is. This is the
      // assertion that fails the instant reclamation is allowed to turn on pid evidence.
      CHECK(hst::classify_stale_endpoint({.lock_acquired_ = false, .ownership_ = ownership, .endpoint_present_ = present}) ==
            endpoint_liveness::live_owner);
    }
  }

  // With the lock, an absent endpoint is trivially reclaimable whatever a stray classification says.
  for (const auto ownership : ownerships) {
    CHECK(hst::classify_stale_endpoint({.lock_acquired_ = true, .ownership_ = ownership, .endpoint_present_ = false}) ==
          endpoint_liveness::reclaimable);
  }

  // With the lock and a published endpoint, `owned` is a contradiction and refuses to act; `unknown`
  // -- a host that could never attest itself -- is reclaimable rather than deadlocked, because the
  // lock already established that the owner is gone.
  CHECK(hst::classify_stale_endpoint(
            {.lock_acquired_ = true, .ownership_ = ext::process_ownership::owned, .endpoint_present_ = true}) ==
        endpoint_liveness::indeterminate);
  CHECK(hst::classify_stale_endpoint(
            {.lock_acquired_ = true, .ownership_ = ext::process_ownership::reused, .endpoint_present_ = true}) ==
        endpoint_liveness::reclaimable);
  CHECK(hst::classify_stale_endpoint(
            {.lock_acquired_ = true, .ownership_ = ext::process_ownership::foreign, .endpoint_present_ = true}) ==
        endpoint_liveness::reclaimable);
  CHECK(hst::classify_stale_endpoint(
            {.lock_acquired_ = true, .ownership_ = ext::process_ownership::unknown, .endpoint_present_ = true}) ==
        endpoint_liveness::reclaimable);
}

TEST_CASE("a live owner survives reused-pid evidence, and its endpoint is not reclaimed", "[host][bootstrap][SCN-2669]") {
  host_workspace   workspace("reused-pid");
  std::atomic<int> launches{0};
  const auto       layout   = workspace.layout();
  const auto       identity = sample_identity(workspace);
  const auto       paths    = hst::resolve_host_paths(layout, identity);

  const hst::bootstrap_options options{.layout_             = layout,
                                       .requirement_        = {.identity_ = identity, .catalog_digest_ = empty_catalog_digest()},
                                       .readiness_deadline_ = std::chrono::milliseconds{2'000},
                                       .poll_interval_      = std::chrono::milliseconds{5},
                                       .idle_retirement_ms_ = hst::default_idle_retirement.count()};

  auto owner = hst::acquire_host(options, counting_launcher(workspace, launches));
  INFO((owner.has_value() ? std::string_view{} : owner.error().detail_));
  REQUIRE(owner.has_value());
  REQUIRE(owner->role_ == hst::bootstrap_role::owner);

  // This host really can attest itself, so the record it published classifies as `owned` -- which is
  // the control proving the mutation below is the only thing producing `reused`.
  auto genuine = hst::read_endpoint_record(paths.endpoint_);
  REQUIRE(genuine.has_value());
  REQUIRE(genuine->has_value());
  REQUIRE((*genuine)->attested());
  REQUIRE(hst::observe_record_ownership(**genuine) == ext::process_ownership::owned);

  // Now republish the *same live owner's* record with the start token of a process that no longer
  // exists. The pid is still live and still ours; only the marker disagrees. That is exactly what a
  // recycled pid looks like to a recoverer.
  auto recycled                            = **genuine;
  recycled.process_identity_->start_token_ = recycled.process_identity_->start_token_ + ".recycled";
  REQUIRE(hst::publish_endpoint_record(paths.endpoint_, recycled).has_value());
  REQUIRE(hst::observe_record_ownership(recycled) == ext::process_ownership::reused);

  // A second caller sees `reused` and must still not touch anything, because the owner holds the
  // lock. It joins the live host instead.
  auto joined = hst::acquire_host(options, counting_launcher(workspace, launches));
  INFO((joined.has_value() ? std::string_view{} : joined.error().detail_));
  REQUIRE(joined.has_value());
  CHECK(joined->role_ == hst::bootstrap_role::joined);
  CHECK(joined->record_.instance_id_ == recycled.instance_id_);
  CHECK(launches.load() == 1);
  CHECK(owner->ownership_.held());

  // The endpoint is still there, untouched.
  auto surviving = hst::read_endpoint_record(paths.endpoint_);
  REQUIRE(surviving.has_value());
  REQUIRE(surviving->has_value());
  CHECK((*surviving)->instance_id_ == recycled.instance_id_);
  CHECK((*surviving)->process_identity_->start_token_ == recycled.process_identity_->start_token_);

  // Negative control on the recovery path itself: with the owner gone, that *identical* reused-pid
  // evidence is reclaimable. So the survival above is the lock's doing and not a recoverer that
  // never reclaims anything.
  owner->ownership_.release();
  auto reclaimed = hst::acquire_host(options, counting_launcher(workspace, launches));
  INFO((reclaimed.has_value() ? std::string_view{} : reclaimed.error().detail_));
  REQUIRE(reclaimed.has_value());
  CHECK(reclaimed->role_ == hst::bootstrap_role::owner);
  CHECK(reclaimed->record_.instance_id_ != recycled.instance_id_);
  CHECK(launches.load() == 2);
}

TEST_CASE("an abandoned endpoint whose owner cannot be attested at all is recovered rather than deadlocked",
          "[host][bootstrap][SCN-2669]") {
  host_workspace   workspace("abandoned-endpoint");
  std::atomic<int> launches{0};
  const auto       layout   = workspace.layout();
  const auto       identity = sample_identity(workspace);
  const auto       paths    = hst::resolve_host_paths(layout, identity);
  REQUIRE((std::filesystem::create_directories(paths.runtime_) || std::filesystem::is_directory(paths.runtime_)));

  // A record left behind by a host that died: its pid names nothing, and it published no typed
  // identity because it could not attest itself.
  constexpr std::int64_t          departed = 2'147'483'647;
  const hst::host_endpoint_record abandoned{.schema_version_     = hst::endpoint_record_schema_version,
                                            .instance_id_        = "instance-departed",
                                            .identity_           = identity,
                                            .socket_target_      = "unix:/tmp/centurion-host-absent.sock",
                                            .pid_                = departed,
                                            .process_identity_   = std::nullopt,
                                            .attestation_detail_ = "no authoritative start marker",
                                            .catalog_digest_     = empty_catalog_digest(),
                                            .ready_at_ms_        = 1,
                                            .idle_retirement_ms_ = hst::default_idle_retirement.count()};
  REQUIRE(hst::publish_endpoint_record(paths.endpoint_, abandoned).has_value());
  REQUIRE(hst::observe_record_ownership(abandoned) == ext::process_ownership::unknown);

  const hst::bootstrap_options options{.layout_             = layout,
                                       .requirement_        = {.identity_ = identity, .catalog_digest_ = empty_catalog_digest()},
                                       .readiness_deadline_ = std::chrono::milliseconds{2'000},
                                       .poll_interval_      = std::chrono::milliseconds{5},
                                       .idle_retirement_ms_ = hst::default_idle_retirement.count()};

  auto recovered = hst::acquire_host(options, counting_launcher(workspace, launches));
  INFO((recovered.has_value() ? std::string_view{} : recovered.error().detail_));
  REQUIRE(recovered.has_value());
  CHECK(recovered->role_ == hst::bootstrap_role::owner);
  CHECK(recovered->record_.instance_id_ != abandoned.instance_id_);
  CHECK(launches.load() == 1);

  // The new owner attests itself, so the identity it publishes is real rather than inherited.
  CHECK(recovered->record_.pid_ == static_cast<std::int64_t>(::getpid()));
}

TEST_CASE("a session learns it reached a different host instance rather than assuming it did not",
          "[host][bootstrap][SCN-2668]") {
  host_workspace   workspace("instance-replacement");
  std::atomic<int> launches{0};
  const auto       layout   = workspace.layout();
  const auto       identity = sample_identity(workspace);
  const auto       paths    = hst::resolve_host_paths(layout, identity);

  const hst::bootstrap_options options{.layout_             = layout,
                                       .requirement_        = {.identity_ = identity, .catalog_digest_ = empty_catalog_digest()},
                                       .readiness_deadline_ = std::chrono::milliseconds{2'000},
                                       .poll_interval_      = std::chrono::milliseconds{5},
                                       .idle_retirement_ms_ = hst::default_idle_retirement.count()};

  auto first = hst::acquire_host(options, counting_launcher(workspace, launches));
  REQUIRE(first.has_value());
  CHECK(hst::verify_session_current(layout, *first).has_value());

  // Replace the instance the way a restart does: retract the record, *then* release ownership --
  // the ordering ADR-0049 requires of task 6476, so no waiter can join a host that is going away.
  REQUIRE(hst::retract_endpoint_record(paths.endpoint_).has_value());
  first->ownership_.release();
  auto second = hst::acquire_host(options, counting_launcher(workspace, launches));
  INFO((second.has_value() ? std::string_view{} : second.error().detail_));
  REQUIRE(second.has_value());
  REQUIRE(second->record_.instance_id_ != first->record_.instance_id_);

  auto stale = hst::verify_session_current(layout, *first);
  REQUIRE_FALSE(stale.has_value());
  CHECK(stale.error().code_ == hst::bootstrap_error_code::incompatible);
  CHECK(stale.error().detail_.size() <= hst::max_diagnostic_bytes);
  CHECK(hst::verify_session_current(layout, *second).has_value());

  // A retracted record is reported as no longer published rather than as still current.
  REQUIRE(hst::retract_endpoint_record(paths.endpoint_).has_value());
  auto gone = hst::verify_session_current(layout, *second);
  REQUIRE_FALSE(gone.has_value());
  CHECK(gone.error().code_ == hst::bootstrap_error_code::readiness_timeout);
}

TEST_CASE("an endpoint naming a demonstrably live process while its lock is free is refused, not reclaimed",
          "[host][bootstrap][SCN-2669]") {
  host_workspace   workspace("indeterminate-owner");
  std::atomic<int> launches{0};
  const auto       layout   = workspace.layout();
  const auto       identity = sample_identity(workspace);
  const auto       paths    = hst::resolve_host_paths(layout, identity);

  const hst::bootstrap_options options{.layout_             = layout,
                                       .requirement_        = {.identity_ = identity, .catalog_digest_ = empty_catalog_digest()},
                                       .readiness_deadline_ = std::chrono::milliseconds{500},
                                       .poll_interval_      = std::chrono::milliseconds{5},
                                       .idle_retirement_ms_ = hst::default_idle_retirement.count()};

  auto owner = hst::acquire_host(options, counting_launcher(workspace, launches));
  REQUIRE(owner.has_value());
  REQUIRE(owner->role_ == hst::bootstrap_role::owner);
  REQUIRE(hst::observe_record_ownership(owner->record_) == ext::process_ownership::owned);

  // Release ownership *without* retracting -- the ordering ADR-0049 forbids task 6476 from using.
  // The lock is now free while the record still names a process that is provably alive and is
  // provably the one that published it. Those two facts contradict each other.
  owner->ownership_.release();

  auto refused = hst::acquire_host(options, counting_launcher(workspace, launches));
  REQUIRE_FALSE(refused.has_value());
  CHECK(refused.error().code_ == hst::bootstrap_error_code::indeterminate_owner);
  CHECK(refused.error().detail_.size() <= hst::max_diagnostic_bytes);
  // Nothing was launched and nothing was removed: fail closed rather than displace a process that
  // is measurably alive. This is the assertion that fails if `owned` is ever folded in with the
  // other classifications as reclaimable.
  CHECK(launches.load() == 1);
  auto untouched = hst::read_endpoint_record(paths.endpoint_);
  REQUIRE(untouched.has_value());
  REQUIRE(untouched->has_value());
  CHECK((*untouched)->instance_id_ == owner->record_.instance_id_);

  // Retracting the record resolves the contradiction, so this is a refusal an operator (or task
  // 6476, following the required ordering) can clear -- not a permanent deadlock.
  REQUIRE(hst::retract_endpoint_record(paths.endpoint_).has_value());
  auto recovered = hst::acquire_host(options, counting_launcher(workspace, launches));
  INFO((recovered.has_value() ? std::string_view{} : recovered.error().detail_));
  REQUIRE(recovered.has_value());
  CHECK(recovered->role_ == hst::bootstrap_role::owner);
  CHECK(launches.load() == 2);
}

TEST_CASE("an identity partitions the coordination namespace, and the lock excludes within one identity",
          "[host][bootstrap][SCN-2669]") {
  host_workspace workspace("identity-partition");
  const auto     layout = workspace.layout();

  const auto identity_a = sample_identity(workspace, "fingerprint-a");
  const auto identity_b = sample_identity(workspace, "fingerprint-b");
  CHECK(hst::identity_digest(identity_a) != hst::identity_digest(identity_b));
  CHECK(hst::identity_digest(identity_a).size() == 32);
  CHECK(hst::identity_digest(identity_a) == hst::identity_digest(sample_identity(workspace, "fingerprint-a")));

  const auto paths_a = hst::resolve_host_paths(layout, identity_a);
  const auto paths_b = hst::resolve_host_paths(layout, identity_b);
  CHECK(paths_a.lock_ != paths_b.lock_);
  CHECK(paths_a.endpoint_ != paths_b.endpoint_);
  REQUIRE((std::filesystem::create_directories(paths_a.runtime_) || std::filesystem::is_directory(paths_a.runtime_)));

  auto first = hst::acquire_startup_lock(paths_a.lock_);
  REQUIRE(first.has_value());
  REQUIRE(first->has_value());

  // A second acquisition of the same identity is refused -- the lock genuinely excludes rather than
  // always succeeding -- while a different identity is unaffected.
  auto contended = hst::acquire_startup_lock(paths_a.lock_);
  REQUIRE(contended.has_value());
  CHECK_FALSE(contended->has_value());

  auto other = hst::acquire_startup_lock(paths_b.lock_);
  REQUIRE(other.has_value());
  CHECK(other->has_value());

  // Releasing frees it again, with no file removed and no timeout waited out.
  (*first)->release();
  auto reacquired = hst::acquire_startup_lock(paths_a.lock_);
  REQUIRE(reacquired.has_value());
  CHECK(reacquired->has_value());
  CHECK(std::filesystem::exists(paths_a.lock_));
}

TEST_CASE("a state digest is one identity per database, whatever spelling names it", "[host][bootstrap][SCN-2666]") {
  host_workspace workspace("state-digest");
  const auto     direct   = workspace.database_path();
  const auto     indirect = direct.parent_path() / "." / direct.filename();

  CHECK(hst::canonical_state_digest(direct) == hst::canonical_state_digest(indirect));
  CHECK(hst::canonical_state_digest(direct) != hst::canonical_state_digest(direct.parent_path() / "other.db"));
  CHECK_FALSE(hst::canonical_state_digest(direct).empty());
}
