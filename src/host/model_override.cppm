/// @file
/// @brief The model override of a live eval (ADR-0125 section 4): `--model VENDOR=MODEL` replaces that vendor's model in every
/// turn the eval makes.
///
/// The override wraps the real `turn.call` in the eval's own runtime. It rewrites the `model` of a turn whose `vendor` has an
/// override and calls the wrapped capability, which checks the new model against the grant (the eval's grant names it in place
/// of the bundle's). The effect log keeps the input the activity made, so a recording is still keyed by the turn the workflow
/// asked for; the call's result and its `model_calls` row name the model that answered.
export module centurion.host.model_override;

import std;
import centurion.engine.capability;

namespace centurion::host::model_override {

/// Wraps @p inner, which must be `turn.call`. The wrapper has @p inner's descriptor, so the engine records the same contract and
/// implementation.
/// @param inner The real `turn.call`.
/// @param models The model to use for each vendor; a vendor with none is left as asked.
/// @return The wrapper.
export [[nodiscard]] auto wrap(std::shared_ptr<engine::capability::capability> inner,
                               std::map<std::string, std::string, std::less<>> models)
    -> std::shared_ptr<engine::capability::capability>;

} // namespace centurion::host::model_override
