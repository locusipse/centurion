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
 * ## Which arms take one (the rule, stated once)
 *
 * Every transport the runtime composes carries both probes, and every durable mutation any of them
 * serves is leased. There are exactly four -- `unix_listener`, `tcp_listener`, `tls_listener` and
 * `inprocess_server` (engine.cpp's `start_transport`) -- and the only durable write reachable
 * without passing through one of them is bundle installation, a host-side call (ADR-0047) no
 * transport probe can reach; its remedy is host-side and named in ADR-0051.
 *
 * Three of the four gate *every* mutating arm, the new-submission arm included:
 *
 *  * `tcp_listener` derives the gated set from `rpc_semantics(operation).mutating_` rather than
 *    from a method list, so all seventeen mutations it routes -- including run pause/resume and
 *    interaction answers, which no other transport serves -- are gated by construction. Excluding
 *    `StartRun` there would mean writing the exception down, and an exception list is how an arm
 *    gets missed.
 *  * `tls_listener` gates its five (`StartRun` plus the four artifact-upload lifecycle methods).
 *  * `inprocess_server` gates its one, which *is* `StartRun`: a transport whose only durable
 *    mutation is a new submission would otherwise carry a quiescence probe nothing ever calls, and
 *    a probe nothing calls is indistinguishable from one that was forgotten -- the very confusion
 *    decision 1096's both-or-neither rule exists to remove.
 *
 * `unix_listener` leases only its five non-submission writes (`CancelRun` and the four console
 * mutations) and leaves `StartRun` to its admission lease alone. Both shapes are safe, and the
 * difference is refusal *position*, not coverage: the same gate issues both lease classes and its
 * drain waits on both, so a `StartRun` holding an admission lease across its durable write is
 * waited out exactly as a quiescence lease would be. What the uniform shape buys is a quieter
 * refusal -- taken at the transport arm, ahead of the shared dispatch boundary, it writes nothing
 * at all, where an admission refusal at the durable boundary is preceded by that boundary's
 * redacted `rpc_audit_entries` record. Taking one is conservative in the safe direction (the drain
 * waits slightly longer than it must, never less), which is why a transport adding a mutating arm
 * should gate it here rather than reason about whether the admission lease already covers it.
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
