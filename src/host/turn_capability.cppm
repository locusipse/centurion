/// @file
/// @brief The `turn.call` capability behind `centurion.turn@1` (ADR-0110, names from ADR-0112): admits a call by the
/// provenance of its definitions, validates it against its grant, checks a Codex turn against the run's Codex token
/// ceiling, runs one model turn through `agent_run::run_turn`, or for the `anthropic` vendor through
/// `anthropic_turn::run` (ADR-0116), and returns the turn's result.
export module centurion.host.turn_capability;

import std;
import centurion.engine.capability;
import centurion.host.agent_run;
import centurion.host.anthropic_turn;
import centurion.host.store_capability;

namespace centurion::host::turn_capability {

/// Builds the `turn.call` v1 capability. Its default rule is `once`: a retry returns the memoized turn, and a turn whose
/// outcome is unclear is never launched again. A Codex turn's tokens count toward the run's Codex token ceiling with the
/// run's agent calls, in Centurion's store. A CLI turn runs on a worker of the capability's own pool, so the engine's Lua
/// executor is never blocked; an `anthropic` turn awaits its transfer on the HTTPS driver and holds no worker, and its
/// progress row is written on the pool at most once a second while it streams.
/// @param settings The agent runner's host settings.
/// @param store The store's file and the engine database's identity, as `store.put` takes them.
/// @param anthropic The `anthropic` vendor's settings: the key read at start, the base URL and a CA bundle.
/// @return The capability.
export [[nodiscard]] auto make(agent_run::options settings = {}, store_capability::options store = {},
                               anthropic_turn::settings anthropic = {}) -> std::shared_ptr<engine::capability::capability>;

} // namespace centurion::host::turn_capability
