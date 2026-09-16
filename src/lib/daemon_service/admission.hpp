/**
 * @file
 * @brief Declares the drain-aware admission seam shared by the run service and the listeners that
 *        thread a host's lifecycle into it (ADR-0050, task 6475).
 *
 * These two aliases live in their own header because `unix_listener.hpp` forward-declares the
 * service layer rather than including `run_service.hpp`, and a type alias cannot be
 * forward-declared. Redeclaring them there would put the seam's definition in two places; this
 * keeps one source of truth and costs both sides only `<functional>` and `<memory>`.
 *
 * The seam is deliberately type-erased. `centurion::host::admission_gate` is what issues these
 * leases, but nothing here needs to know that, so `daemon_service` gains no link edge to
 * `centurion::host` and the dependency direction stays host -> service.
 *
 * @see docs/adr/0050-host-retirement-and-admission-drain-serialization.md
 */
#pragma once

#include <functional>
#include <memory>

namespace centurion::service {

/**
 * @brief An opaque lease proving the host still admitted new work when the lease was taken.
 *
 * Held across the durable write rather than probed and dropped: the issuing gate does not finish
 * draining while a lease is outstanding, so a submission holding one commits *before* the host can
 * consider itself quiesced. A `bool`-valued probe would leave that window open.
 */
using admission_lease = std::shared_ptr<void>;

/**
 * @brief Asks the owning host whether one new submission may be admitted right now.
 *
 * An **empty** probe admits everything, which is what every embedded, test, and CLI composition
 * that owns no host lifecycle gets: those have nothing to drain, so gating them would refuse work
 * for a transition that can never happen. A non-empty probe returns an engaged lease while the host
 * accepts, or `nullptr` once draining has begun.
 */
using admission_probe = std::function<admission_lease()>;

/**
 * @brief An opaque lease proving a durable write against *existing* state had not finished.
 *
 * The same erased type as `admission_lease`, and the same issuing gate, but it answers a different
 * question. ADR-0050's drain proves "no admitted **submission** is in flight", which is narrower
 * than "no durable write": run control, console mutations, resumes and interaction answers take no
 * admission lease because none of them is a new submission to admit. A shutdown that *terminates*
 * needs the stronger property, and ADR-0051 supplies it by taking more leases rather than by
 * reading the existing one more strongly.
 *
 * Coverage is per transport and is still partial. The owner-only Unix listener leases the five
 * mutating methods it serves, and `tcp_listener` leases the seventeen it serves -- including run
 * pause/resume and interaction answers, which no other transport serves -- deriving that set from
 * `rpc_semantics(operation).mutating_` rather than from a method list. `tls_listener` and
 * `inprocess_server` take no probe of either class yet (task 6743), and bundle installation is a
 * host-side call (ADR-0047) no transport probe can reach. Those are named gaps in ADR-0051, not
 * promises this type keeps.
 */
using quiescence_lease = std::shared_ptr<void>;

/**
 * @brief Asks the owning host whether one durable write against existing state may still start.
 *
 * An **empty** probe permits everything, exactly as an empty `admission_probe` admits everything,
 * and for the same reason: a composition with no host lifecycle has nothing to drain.
 *
 * Where a non-empty probe is *called* differs from `admission_probe`, and the difference is the
 * point. An admission lease is a decision, so it must be taken at the durable boundary, under the
 * mutex that moves the lifecycle state. A quiescence lease is only a *wait*, so it may be taken
 * anywhere that strictly encloses the write -- which is why the listener takes one for the whole of
 * a mutating call rather than threading it through every service method. Enclosing more than the
 * write is conservative in the safe direction: the drain waits slightly longer than it must, and
 * never less.
 *
 * ADR-0048's positional rule is satisfied trivially rather than by placement, because a refusal
 * here writes nothing to any ledger: a caller whose operation already committed is answered a
 * retryable `unavailable` and resolves it from the same durable state against the next host.
 */
using quiescence_probe = std::function<quiescence_lease()>;

} // namespace centurion::service
