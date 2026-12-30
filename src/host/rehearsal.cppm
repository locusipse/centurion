/// @file
/// @brief The rehearsal of a bundle: its cases are walked with every activity answered from a script, and what they took is
/// compared with what the manifest lists.
///
/// A rehearsal opens a runtime on a database of its own, installs the bundle with the bundles it may start, and registers in
/// place of every activity one that answers from `rehearsal.json`. No capability is in the runtime, so no program is started,
/// no model is called and no store is written.
export module centurion.host.rehearsal;

import std;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::host::rehearsal {

/// The file of a bundle's cases, beside its manifest.
export inline constexpr std::string_view script_file = "rehearsal.json";

/// Whether a listed id or name stands for a taken key: `*` matches any characters, and an entry that repeats also
/// stands for its numbered keys.
/// @param listed The id or name as the manifest writes it.
/// @param repeats Whether the entry has `repeats`.
/// @param taken The key, or gate name, that a case took.
/// @return Whether it does.
auto covers(std::string_view listed, bool repeats, std::string_view taken) -> bool;

/// The kinds of step a rehearsal tells apart.
export inline constexpr std::string_view exec_kind     = "exec";     ///< An activity that runs a program.
export inline constexpr std::string_view model_kind    = "model";    ///< An activity that calls a model: a model turn.
export inline constexpr std::string_view gate_kind     = "gate";     ///< A stop for a person.
export inline constexpr std::string_view child_kind    = "child";    ///< One or more child runs under one key.
export inline constexpr std::string_view activity_kind = "activity"; ///< Any other activity.

/// A step of a bundle's own, a Lua activity its manifest lists under `activities`, and what its source shows.
export struct own_step {
  std::string name_;    ///< The name the manifest gives it.
  std::string module_;  ///< The module that holds its code.
  bool        calls_{}; ///< Its module, or one it names, mentions `capability`.
  std::string refused_; ///< A capability no step may call today that its own module calls in so many words, or empty.
  std::string named_;   ///< One that it, or a module it names, has in a string of its code, or empty.
};

/// The steps of the bundle in @p directory, read from the source: what a step does is not certain from it.
/// @param directory The bundle's folder.
/// @param manifest The text of its `bundle.json`; one that does not read lists none.
/// @return Each step.
export [[nodiscard]] auto own_steps(std::filesystem::path const& directory, std::string_view manifest) -> std::vector<own_step>;

/// Why a call of @p capability from a step fails, as a real run and a rehearsal say it.
/// @param capability The capability's name.
/// @return The words.
export [[nodiscard]] auto refused_to_steps(std::string_view capability) -> std::string;

/// What the host serves, which a rehearsal stands in for.
export struct served {
  std::vector<engine::store::activity_contract_identity> activities_; ///< Its activities.
  std::vector<engine::runtime::lua_module>               modules_;    ///< Its Lua modules.
};

/// One step a case took.
export struct step {
  std::string key_;    ///< Its key, or the name of the gate.
  std::string kind_;   ///< One of the kinds above.
  std::string bundle_; ///< For a child run, the bundle as `name@version`.
};

/// One gate a case stopped at.
export struct gate {
  std::string name_; ///< Its name.
  std::string kind_; ///< `approval` or `question`.
};

/// What one case did.
export struct case_record {
  std::string              name_;            ///< The case.
  std::string              expected_;        ///< How the script says it ends: `completed` or `failed`.
  std::string              ended_;           ///< How it ended; `not started` or `waiting` among others.
  std::string              failure_;         ///< Why, when it did not end completed.
  std::string              expected_code_{}; ///< The code the script says a failed end has, or empty.
  std::string              code_{};          ///< The code of the run's error.
  std::vector<std::string> unused_{};        ///< Scripted answers no call or gate took, as `answers.KEY` or `gates.NAME`.
  std::vector<step>        steps_;           ///< In the order the root run took them.
  std::vector<gate>        gates_;           ///< The gates the root run stopped at.
  std::vector<std::string> children_;        ///< The bundles the root run started, as `name@version`.
  std::vector<std::string> activities_{};    ///< Every activity any run of the case called, each once, in name order.
};

/// What a rehearsal did.
export struct record {
  std::vector<case_record> cases_;      ///< In the script's order.
  bool                     defaults_;   ///< Whether there was no script, so one case with default answers ran.
  std::vector<std::string> held_{};     ///< What the script's `holds` adds to the capabilities the manifest's `needs` lists.
  std::vector<std::string> warnings_{}; ///< What a step that was answered or run may meet in a run.
};

/// Where the steps taken and the manifest's lists differ.
export struct differences {
  std::vector<std::string> unlisted_;  ///< Taken and not listed; each is a failure.
  std::vector<std::string> unreached_; ///< Listed and taken by no case.
  std::vector<std::string> broken_;    ///< Cases that did not end as the script says; each is a failure.
};

/// What a case did not do that its script says: the code of its end, and every scripted answer taken.
/// @param each What the case did.
/// @return A line for each, without the case's name.
export [[nodiscard]] auto unmet(case_record const& each) -> std::vector<std::string>;

/// Walks the cases of a bundle. The bundle and those it may start are rehearsed whatever the form of their manifests.
/// @param folder The bundle's directory.
/// @param script The text of its `rehearsal.json`, or empty for one case with default answers.
/// @param with More bundle directories, or directories of them, that a child run may name.
/// @param host What the host serves.
/// @param scratch An empty directory the caller made and removes; the rehearsal's database is in it.
/// @return What each case did, or why nothing could be rehearsed.
export [[nodiscard]] auto rehearse(std::filesystem::path const& folder, std::optional<std::string> const& script,
                                   std::span<std::filesystem::path const> with, served const& host,
                                   std::filesystem::path const& scratch) -> std::expected<record, std::string>;

/// Compares what the cases took with what a manifest lists. In a listed id, `*` matches any characters. A listed step
/// with `repeats` matches its id or `id-<anything>`; one without matches only its id. Gates are matched by name the same
/// way.
/// @param manifest The text of `bundle.json`.
/// @param done The rehearsal.
/// @return The differences.
export [[nodiscard]] auto compare(std::string_view manifest, record const& done) -> differences;

/// A manifest of the earlier form, rewritten.
export struct conversion {
  std::string              manifest_;  ///< The new text of `bundle.json`.
  std::uint64_t            version_{}; ///< Its version, one above the old one.
  std::vector<std::string> notes_;     ///< Where steps that differ are listed under one id.
  bool                     unshown_{}; ///< Whether a gate says nothing of what it shows.
};

/// Rewrites a manifest of the earlier form: `needs` from `grants` and the version raised. A field of the new form that the
/// old file already has is kept as it is written; `steps`, `gates` and `children` gain what a rehearsal took and they do
/// not cover. A field that is absent is added, `purpose`, `requires`, `effects` and `output_contract` as the string `TODO`,
/// which a person or a model has to fill in. Keys that end in `-<number>` become one step that repeats, and the number of
/// a phase becomes `*`.
/// @param manifest The text of `bundle.json`, of `schema_version` 1.
/// @param done The bundle's rehearsal.
/// @return The new manifest, or why this text is not converted, as when it has both `needs` and `grants`.
export [[nodiscard]] auto convert(std::string_view manifest, record const& done) -> std::expected<conversion, std::string>;

} // namespace centurion::host::rehearsal
