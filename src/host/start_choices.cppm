/// @file
/// @brief What a start chooses beyond its bundle: the models that replace the script's, named on the command line and
/// checked against the bundle's grants before any call.
///
/// A `--model` value is `VENDOR=MODEL`, which replaces the model of every call of that vendor, or `OLD=MODEL`, which replaces
/// every call that names the model OLD; the old-model form wins over the vendor form. A replacement must already be granted for
/// the vendor by every grant of `agent.run` and `turn.call` that names the vendor, so the operator has seen every model a run may
/// use when the bundle was installed.
export module centurion.host.start_choices;

import std;
import centurion.engine.store;
import centurion.store;

namespace centurion::host::start_choices {

/// Adds the models of one `--model` value to @p into. A value may name several pairs, separated by commas.
/// @param into The choices so far.
/// @param text `VENDOR=MODEL` or `OLD=MODEL`, where VENDOR is `claude`, `codex` or `anthropic`; each name is letters, digits,
///        `.`, `_` and `-`, at most 128 bytes.
/// @return Success, or what is wrong, including a name given twice.
export [[nodiscard]] auto add_model_choice(store::start_models& into, std::string_view text) -> std::expected<void, std::string>;

/// Checks that every chosen model is granted: a vendor's replacement against the models each grant lists for that vendor, an old
/// model's replacement against the vendor lists that hold the old model.
/// @param models The choices.
/// @param grants The bundle's grants; those of `agent.run` and `turn.call` are read, the rest ignored.
/// @return Success, or a reason that names the vendor and the model.
export [[nodiscard]] auto check_models_granted(store::start_models const&                       models,
                                               std::span<engine::store::capability_grant const> grants)
    -> std::expected<void, std::string>;

/// The model that replaces a call's, if any.
/// @param models The choices.
/// @param vendor The call's vendor.
/// @param model The call's model.
/// @return The replacement: the old model's when it has one, else the vendor's; none when the call is left as it is.
export [[nodiscard]] auto replacement(store::start_models const& models, std::string_view vendor, std::string_view model)
    -> std::optional<std::string_view>;

/// Where a host finds the choices of a run's start: the engine database, whose admission names the start's key, and Centurion's
/// store, which holds the row written under it.
export struct where {
  std::filesystem::path                engine_database_; ///< The engine database the host serves.
  std::optional<std::filesystem::path> store_file_;      ///< Centurion's store; none when the host has none.
  std::string                          identity_;        ///< The engine database's identity, as `store::identity_of` names it.
};

/// Reads what a run's start chose. A run's choices never change once it has started, so each root run is read once.
export class reader {
  struct impl;
  std::shared_ptr<impl> _impl;

public:
  /// @param source Where the engine database and the store are.
  explicit reader(where source);

  /// The choices of the start that made a root run: found from the request key its bundle admission names, under the
  /// admission's principal.
  /// @param root_run_id The root run of the call's tree; a child run's calls name their root.
  /// @return The row, none when the run was not started with choices (or the host has no file database or store to hold
  ///         them), or why the choices cannot be read.
  [[nodiscard]] auto of_run(std::string_view root_run_id) const
      -> std::expected<std::optional<store::start_choices_row>, std::string>;
};

} // namespace centurion::host::start_choices
