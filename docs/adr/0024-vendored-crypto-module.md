# 0024 — Vendored cryptographic primitives behind one crypto module

- Status: accepted
- Date: 2026-07-17

## Context

Cryptographic primitives were hand-rolled and duplicated across the codebase:
eight anonymous-namespace copies of SHA-256 (six daemon translation units,
`centurion.lua`, `centurion.store`), a SHA-384/512 implementation in the store
(migration checksums), a base64 encoder, a constant-time comparator, a bearer
token generator drawing from `std::random_device`, and a UUIDv7 generator in
`centurion.identity` seeded with a single 32-bit value into `std::mt19937_64`.

Review found the duplication had already drifted: the `console_engine.cpp` copy
carried a corrupted round constant (`0x4ed8aa4f` where FIPS 180-4 defines
K[53] = `0x4ed8aa4a`), so every digest it produced — ConsoleService ledger
`request_sha256` values and derived nested request identifiers — was not
SHA-256 at all. It went unnoticed because the copy was self-consistent and had
no known-answer test. The UUIDv7 generator's 32-bit seed and eleven
independently seeded `static` instances also made cross-process random-stream
collisions and identifier predictability plausible for what are durable
idempotency keys.

## Decision

Adopt two vendored dependencies and one architectural rule:

- **Botan 3.12.0** supplies SHA-256, SHA-384, base64, hex, the operating-system
  CSPRNG, and constant-time comparison. Botan has no CMake build, so the
  pristine release archive is vendored under `vendor/` (CPM `DOWNLOAD_ONLY`,
  URL + SHA-256, hash corroborated against Conan Center's independent pin) and
  a *minimized amalgamation* — only the modules above plus per-architecture
  hardware SHA-2 — is generated at configure time by upstream `configure.py`
  into the build tree and compiled as a static library. Generation touches no
  network, never writes into `vendor/`, and regenerates when the module list
  changes. Python 3 is already required by both toolchains.
- **uuidv7-h 0.1.6** supplies the RFC 9562 UUIDv7 field-assembly and
  same-millisecond monotonicity primitive; `centurion::crypto` feeds it the
  clock, CSPRNG bytes, and per-source previous-identifier state.
- **`centurion::crypto` is the only consumer.** All primitives are exposed
  through the `centurion.crypto` module (`sha256_hex`, `sha384`,
  `base64_encode`, `constant_time_equal`, `random_hex_token`,
  `uuid_v7_source`); no other target may include `botan_all.h` or `uuidv7.h`.
  `uuid_v7_source` moved from `centurion.identity` (which retains the builtin
  definition-id constants) into `centurion.crypto`.

FIPS 180-4 / RFC 4648 known-answer tests plus UUIDv7 canonical-form,
monotonicity, and collision tests live in `tests/crypto` and pin the module's
behavior independently of whose implementation runs underneath.

## Consequences

- Correcting the corrupted constant changes every digest the console engine
  produces: `request_sha256` ledger values and derived nested request ids for
  ConsoleService methods differ from those recorded by earlier builds. A
  database whose console ledger rows were written by a pre-fix build will
  fail idempotent replay identity checks for those requests. No released
  deployment carries such rows; no data migration is provided.
- UUIDv7 identifiers are now CSPRNG-backed and strictly monotonic per source
  within a millisecond (previously random ordering within a millisecond).
- Configure requires `python3` on first build and after a Botan upgrade or
  module-list change; subsequent builds reuse the generated amalgamation.
- Upgrading Botan is the standard three-place version bump; the amalgamation
  regenerates automatically. Tracking upstream CVEs against the enabled
  module subset (hashes, base64, hex, system RNG — no TLS/X.509/BER surface)
  becomes this project's responsibility.

## Alternatives considered

- **Consolidate the hand-rolled code into one in-tree module.** Rejected:
  keeps custom implementations of standardized primitives permanently in
  scope; no hardware acceleration; the drift that motivated this ADR shows
  the maintenance risk.
- **Commit pre-generated per-architecture amalgamations.** Rejected: three
  generated trees to regenerate and commit on every upgrade, with silent
  cross-architecture drift possible; generation-at-configure keeps `vendor/`
  pristine and per-target output correct by construction.
- **Drive Botan's full `configure.py`/make build from CMake.** Rejected: a
  foreign build system inside the configure step, far heavier than compiling
  one generated translation unit.
- **modern-uuid for UUIDv7.** A clean CMake-native fit, but it brings its own
  RNG and generator state; uuidv7-h is a stateless primitive that lets
  `centurion::crypto` supply the already-adopted Botan CSPRNG and keep one
  entropy source for everything.
