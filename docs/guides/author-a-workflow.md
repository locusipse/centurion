# Author a workflow from a spec

Run the [author-workflow skill](../../plugins/centurion/skills/author-workflow/SKILL.md)
with the approved spec and acceptance-check paths, the target Centurion
executable and activity contracts, and the output directory. It writes Lua
bundles and a preflight handoff. In Claude Code, the
[workflow-author agent](../../plugins/centurion/agents/workflow-author.md) can do
the same job in a separate context.

An installed Centurion carries the plugin under `<home>/share/centurion` (the
home is `$CENTURION_HOME`, else `~/.centurion`), and `cmake --install` puts it in
the prefix's `share/centurion`. Register and install it in your authoring host
from that directory, or from the repository root for a checkout
([the plugin's README](../../plugins/centurion/README.md) has both, and what the
translator needs):

```sh
# Codex
codex plugin marketplace add ~/.centurion/share/centurion   # or "$PWD" in a checkout
codex plugin add centurion@centurion

# Claude Code
claude plugin marketplace add ~/.centurion/share/centurion   # or "$PWD" in a checkout
claude plugin install centurion@centurion
```

To install the delivery chain's bundles for a repository, run
`centurion delivery install --repository PATH`
([the bundles' guide](../../plugins/centurion/delivery/README.md#install-it)).

Use [local runtime checks](../../plugins/centurion/skills/author-workflow/references/validation.md)
before handing a bundle to its submitter.

