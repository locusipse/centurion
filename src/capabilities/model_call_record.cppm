/// @file
/// @brief The `model_calls` row of a finished turn or agent call: what the `turn.call` and `agent.run`
/// capabilities write to Centurion's store when a call ends.
///
/// A turn's row is read from the result the capability returns, so the row equals the recorded result: its outcome, the
/// `model_calls` entry's usage, cost, billing and latency. An agent call's row is read from its receipt. A call that never
/// reached its vendor (a CLI that is missing, a launch failure) has a row with no tokens, no cost and no billing.
export module centurion.capabilities.model_call_record;

import std;
import centurion.engine.capability;
import centurion.capabilities.agent_contract;
import centurion.capabilities.store_capability;
import centurion.store;

namespace centurion::capabilities::model_call_record {

/// The row of a finished model turn.
/// @param context The call's ids, as the engine gave them to the capability.
/// @param vendor The turn's vendor.
/// @param model The model the turn asked for; the result's own model replaces it.
/// @param result The turn's result as canonical JSON, as `turn_contract::to_result` or the anthropic turn made it.
/// @param wall_ms The call's wall time, used when the result carries no latency.
/// @return The row, or nothing when the result is not JSON with an outcome.
export [[nodiscard]] auto of_turn(engine::capability::capability_context const& context, std::string_view vendor,
                                  std::string_view model, std::string_view result, std::uint64_t wall_ms)
    -> std::optional<store::model_call_row>;

/// The row of a finished agent call.
/// @param context The call's ids, as the engine gave them to the capability.
/// @param call The validated call.
/// @param ran The vendor's result.
/// @param wall_ms The call's wall time, used when the receipt carries no duration.
/// @return The row.
export [[nodiscard]] auto of_agent(engine::capability::capability_context const& context, agent_contract::input const& call,
                                   agent_contract::result const& ran, std::uint64_t wall_ms) -> store::model_call_row;

/// Writes @p row to the store of @p where, stamped with the time it is written. A host with no store records nothing. A
/// failure is logged and never fails the call: its result stands, and the run's metrics miss this call.
/// @param where The store's file and the engine database's identity.
/// @param row The call.
export void record(store_capability::options const& where, store::model_call_row row);

} // namespace centurion::capabilities::model_call_record
