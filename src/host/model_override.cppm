/// @file
/// @brief The model override: the models a run uses in place of its script's, in every `turn.call` and `agent.run` it makes.
///
/// A live eval's `--model VENDOR=MODEL` and a start's `--model VENDOR=MODEL` or `--model OLD=MODEL` both rewrite the `model` of
/// a call before the wrapped capability sees it. The wrapper has the wrapped capability's descriptor and calls it with the
/// rewritten input, which it checks against the grant (the replacement must be granted). The effect log keeps the input the
/// activity made, so a recording is still keyed by the call the workflow asked for; the call's result and its `model_calls` row
/// name the model that answered.
export module centurion.host.model_override;

import std;
import centurion.capability;
import centurion.engine.capability;
import centurion.engine.json;
import centurion.store;

namespace centurion::host::model_override {

/// The models in force for one call: none for a run that chose none, or why they cannot be read.
export using chooser =
    std::function<std::expected<std::optional<store::start_models>, std::string>(engine::capability::capability_context const&)>;

/// Rewrites the model of a call.
/// @param models The choices: the model that replaces an old one, else the one that replaces its vendor's.
/// @param input A call's input: a JSON object with `vendor` and `model`.
/// @return The input with its replacement model, or nothing when the call is left as it is.
export [[nodiscard]] auto apply(store::start_models const& models, engine::json::value input)
    -> std::optional<engine::json::document>;

/// Wraps @p inner, which must be `turn.call`, for a live eval: a vendor's model is replaced by @p models. The wrapper has
/// @p inner's descriptor, so the engine records the same contract and implementation.
/// @param inner The real `turn.call`.
/// @param models The model to use for each vendor; a vendor with none is left as asked.
/// @return The wrapper.
export [[nodiscard]] auto wrap(std::shared_ptr<capability::declared_capability> inner,
                               std::map<std::string, std::string, std::less<>>  models)
    -> std::shared_ptr<capability::declared_capability>;

/// Wraps @p inner, `turn.call` or `agent.run`, for a start's models: the models are read for each call, by the call's root run,
/// from what its start chose. A call whose models cannot be read is refused `start_choices_unavailable` before anything runs.
/// @param inner The real capability.
/// @param models Reads the models of the call's run tree.
/// @return The wrapper, with @p inner's descriptor.
export [[nodiscard]] auto wrap_chosen(std::shared_ptr<capability::declared_capability> inner, chooser models)
    -> std::shared_ptr<capability::declared_capability>;

} // namespace centurion::host::model_override
