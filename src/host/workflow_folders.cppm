/// @file
/// @brief Workflow folders: the folders `config.toml` lists, the workflows in them and their prefixed names.
///
/// Each entry of the setting is its own table, `[workflow_folder."<label>"]`, with the folder in `path`: an installer
/// appends its table and never edits another's. `path` is absolute, or relative to Centurion's home and inside it. A folder
/// declares its prefix in `workflows.json`, so moving or copying the folder keeps its workflows' names. Each directory in
/// the folder that holds a `bundle.json` is one workflow, named `<prefix>/<name of its manifest>`.
///
/// Reading a folder parses JSON and reads the Lua files as bytes; it never runs them.
export module centurion.host.workflow_folders;

import std;
import centurion.config;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::host::workflow_folders {

/// The table of `config.toml` under which each entry is written.
export inline constexpr std::string_view setting = "workflow_folder";

/// The file in a folder that declares its prefix.
export inline constexpr std::string_view declaration_file = "workflows.json";

/// One entry of the setting.
export struct entry {
  std::string           label_; ///< The quoted name of the table; it only identifies the entry.
  std::filesystem::path path_;  ///< The folder, absolute.
};

/// One listed folder, as read.
export struct folder {
  std::string              label_;    ///< The entry's label.
  std::filesystem::path    path_;     ///< The folder.
  std::string              prefix_;   ///< The declared prefix; empty when none could be read.
  std::vector<std::string> problems_; ///< Why none, some or all of its workflows are missing.
};

/// One workflow found in a folder.
export struct workflow {
  std::string              name_;      ///< `<prefix>/<name>`; empty when the manifest gives no usable name.
  std::uint64_t            version_{}; ///< The manifest's version; zero when unread.
  std::filesystem::path    directory_; ///< The bundle directory.
  std::string              label_;     ///< The entry that lists its folder.
  std::vector<std::string> problems_;  ///< Why it cannot be run; empty when it can.

  /// @return True when the workflow can be installed and started.
  [[nodiscard]] auto ready() const -> bool {
    return problems_.empty();
  }
};

/// Everything the listed folders hold.
export struct catalogue {
  std::vector<folder>   folders_;   ///< In the order of the entries' labels.
  std::vector<workflow> workflows_; ///< In name order; those without a name first.
};

/// The command that rewrites a bundle of the earlier form, which a refusal of one names before its folder.
export inline constexpr std::string_view convert_command = "centurion workflow convert";

/// What a converted manifest still has to be told: the fields among `purpose`, `requires`, `effects` and `output_contract`
/// that hold the string `TODO`. A bundle with one is not installed.
/// @param manifest The text of `bundle.json`.
/// @return Their names; none for text that is not a JSON object.
export [[nodiscard]] auto unfilled_fields(std::string_view manifest) -> std::vector<std::string>;

/// Why a grant's blank is refused: it stands where the approval question does not show what a start gives. A blank is
/// taken only as a program or a folder that the question names.
/// @param capability The grant's capability.
/// @param limits_json The grant's limits, blanks unfilled.
/// @param input_contract_json The bundle's input contract, which says what a blank's field holds.
/// @return The place and the reason, or nothing.
export [[nodiscard]] auto unshown_blank(std::string_view capability, std::string_view limits_json,
                                        std::string_view input_contract_json) -> std::optional<std::string>;

/// Why the blanks of a workflow's grants are refused together: a start's input could use in one place a program or a
/// folder that was approved for another, since an approval holds for it wherever the workflow names it. A blank for a
/// program stands only where no other place names a program; a blank for a folder that is written in, only where no other
/// input or written folder is named for another use.
/// @param grants Each grant's capability and limits, blanks unfilled, in the manifest's order.
/// @return The two places and what to do, or nothing.
export [[nodiscard]] auto swapped_blank(std::span<std::pair<std::string_view, std::string_view> const> grants)
    -> std::optional<std::string>;

/// Why an install of the bundle at @p path, or of the bundles in it, is refused here: a manifest that still holds the
/// converter's placeholders, or one in which a start's input fills what the approval question does not show.
/// @param path A bundle's folder, or a folder of them.
/// @return One line for each refused manifest, or nothing.
export [[nodiscard]] auto install_problem(std::filesystem::path const& path) -> std::optional<std::string>;

/// Whether @p text is a prefix: a lower-case letter, then up to 31 of `a-z`, `0-9` and `-`.
/// @param text The text.
/// @return True when it is.
export [[nodiscard]] auto valid_prefix(std::string_view text) -> bool;

/// Whether @p text is a workflow's own name: a lower-case letter or digit, then up to 63 of `a-z`, `0-9`, `.`, `_`, `-`.
/// @param text The text.
/// @return True when it is.
export [[nodiscard]] auto valid_name(std::string_view text) -> bool;

/// The entries of the setting.
/// @param settings The settings of `config.toml`.
/// @param home Centurion's home, which a relative path starts at.
/// @return The entries, none when the setting is not written; or an error that names the key.
export [[nodiscard]] auto entries(config::document const& settings, std::filesystem::path const& home)
    -> std::expected<std::vector<entry>, std::string>;

/// Reads the folders. A folder or a workflow that cannot be read is reported in the result and hides no other. Two
/// workflows with one name are both refused. A folder listed twice, or reached by two paths, is read once.
/// @param listed The entries.
/// @return What they hold.
export [[nodiscard]] auto load(std::span<entry const> listed) -> catalogue;

/// Reads `config.toml` in Centurion's home and the folders it lists.
/// @return What they hold, or what is wrong with the file or the setting.
export [[nodiscard]] auto load_configured() -> std::expected<catalogue, std::string>;

/// The workflow with a name.
/// @param found The folders' content.
/// @param name A prefixed name, without a version.
/// @return The workflow; null when no folder holds the name; or why it cannot be run.
export [[nodiscard]] auto find(catalogue const& found, std::string_view name) -> std::expected<workflow const*, std::string>;

/// What installing one workflow did.
export struct installed {
  std::string qualified_name_;      ///< `<prefix>/<name>@<version>`.
  std::string source_sha256_;       ///< Digest of the entry's source.
  bool        reinstalled_{};       ///< An identical bundle was already installed.
  bool        kept_host_modules_{}; ///< It keeps the copy of the host's modules it was first installed with.
};

/// What to tell a person whose install kept another copy of the host's modules than the host has now.
/// @param host The runtime that installed it.
/// @param qualified The installed `name@version`.
/// @return One line, without its newline; empty when the stored copy cannot be compared or is the host's.
export [[nodiscard]] auto kept_modules_note(engine::runtime::runtime& host, std::string_view qualified) -> std::string;

/// Installs and publishes a workflow under its prefixed name, frozen as the files are now. A changed bundle under an
/// installed name and version is refused, as `bundle install` refuses it.
/// @param bundles The bundle repository.
/// @param found A ready workflow.
/// @param identifiers Identifier source.
/// @param installed_at Installation time.
/// @param host_modules The runtime's modules.
/// @return What was installed, or why not.
export [[nodiscard]] auto install(engine::store::bundle_repository& bundles, workflow const& found,
                                  std::function<std::string()> const& identifiers, engine::store::timestamp installed_at,
                                  std::span<engine::runtime::lua_module const> host_modules)
    -> std::expected<installed, std::string>;

} // namespace centurion::host::workflow_folders
