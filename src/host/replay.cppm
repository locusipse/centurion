/// @file
/// @brief The replay backend: a substitute `turn.call` that answers each model turn from a recordings file, and
/// the substitutes that refuse the calls replay cannot make.
///
/// A replayed run is a new run: its workflow and its Lua activities run in full, and only the model is substituted. The
/// substitute is registered under the name `turn.call` with the implementation label `replay`, so the effect log never reads
/// a replayed call as a real one. It starts no CLI and opens no connection. `agent.run` and `session.run` change a
/// worktree, which a recorded answer cannot, so their substitutes fail `not_replayable` before anything starts.
export module centurion.host.replay;

import std;
import centurion.capability;
import centurion.host.recording;
import centurion.capabilities.store_capability;

namespace centurion::host::replay {

/// The implementation label of every substitute, and of the `model_calls` row of a replayed turn.
export inline constexpr std::string_view implementation = "replay";
/// The failure of a turn whose key is not in the recordings.
export inline constexpr std::string_view not_recorded = "not_recorded";
/// The failure of an `agent.run` or `session.run` call in a replay runtime.
export inline constexpr std::string_view not_replayable = "not_replayable";

/// Builds the replay `turn.call`. A call is admitted and validated against its grant as the real capability does, then its
/// input is hashed (`recording::input_digest`) and the recording with that key is returned as the result, unchanged. A key
/// that is not recorded fails `not_recorded`, naming the activity and the key. Each replayed turn writes a `model_calls` row
/// with implementation `replay`, which keeps the recorded usage and cost and is counted apart in every sum.
/// @param recordings The recordings, shared and never changed.
/// @param store Centurion's store file and identity, for the `model_calls` row; empty when the host has none.
/// @return The capability.
export [[nodiscard]] auto make_turn(std::shared_ptr<recording::file const>  recordings,
                                    capabilities::store_capability::options store = {})
    -> std::shared_ptr<capability::declared_capability>;

/// Builds the substitutes that fail every call `not_replayable`: one for `agent.run` and one for `session.run`.
/// @return The capabilities, labelled `replay`.
export [[nodiscard]] auto make_refusals() -> std::vector<std::shared_ptr<capability::declared_capability>>;

} // namespace centurion::host::replay
