# The Centurion plugin

The plugin for Claude Code and Codex that comes with Centurion. It holds:

| Part | Where | What it is |
|---|---|---|
| Skill | `skills/author-workflow/` | Writes a Centurion Lua workflow and its bundle from an approved spec, with its [references](skills/author-workflow/references/), [examples](skills/author-workflow/examples/) and the `agent-call` library bundles |
| Agent | `agents/workflow-author.md` | The role that authors one bundle from a spec (Claude Code) |
| Skill | `skills/update-workflow/` | Adapts existing workflows when Centurion's tools change: a changed copy, its difference and any new permission, for the person to accept |
| Agent | `agents/workflow-updater.md` | The role that changes the copy (Claude Code) |
| Translator | `skills/author-workflow/translate/js2lua.py` | Turns a Claude Code workflow script into a bundle; Python, standard library only |
| Manifests | `.claude-plugin/plugin.json`, `.codex-plugin/plugin.json` | One for each host |

## Where it is

- **An install** carries it under the home, `<home>/share/centurion/plugins/centurion`, with the marketplace file
  that lists it in `<home>/share/centurion/.claude-plugin/marketplace.json`. The home is `$CENTURION_HOME`, else
  `~/.centurion`. Updating the install replaces it together with the programs.
- **A checkout** has it in `plugins/centurion`, and the marketplace file in `.claude-plugin/marketplace.json` at the
  repository root. The installed copy has no `test_*.py` and no translator fixtures.

Both are laid out the same way, and the skill's references name files by their path inside the plugin. The skill's
evals are not part of the plugin: they are in the repository's `evals/` and no install carries them.

## Load it into Claude Code

Add the marketplace, then install the plugin from it, with the marketplace's directory: `<home>/share/centurion`
for an install, or the repository root for a checkout.

```sh
claude plugin marketplace add ~/.centurion/share/centurion     # or "$CENTURION_HOME/share/centurion"
claude plugin install centurion@centurion
```

Start a new session; the `author-workflow` and `update-workflow` skills and their agents are listed. The marketplace's name
and the plugin's are both `centurion`.

## Load it into Codex

Codex reads the same marketplace and the plugin's `.codex-plugin/plugin.json` manifest.

```sh
codex plugin marketplace add ~/.centurion/share/centurion      # or "$CENTURION_HOME/share/centurion"
codex plugin add centurion@centurion
```

Start a new session and select the `author-workflow` skill in the skill picker. Claude Code can also dispatch the
`workflow-author` role; the skill is the shared part.

## What it needs

The skill and its references name the `centurion` command, which the install puts on `PATH`
(`<home>/bin/centurion`). The translator needs `python3`, and nothing else in the plugin does: macOS has it once the
command line tools are installed, and most Linux distributions ship it. Run the translator by its path inside the
plugin:

```sh
python3 ~/.centurion/share/centurion/plugins/centurion/skills/author-workflow/translate/js2lua.py SCRIPT.js \
  --out DIR --repository /abs/path/to/repository
```

With `--run` in place of `--out`, it also installs the translation and runs it with `centurion delivery start`'s
budget, under a run cost ceiling. The [translation reference](skills/author-workflow/references/translation.md) has
its options and what it cannot translate.
