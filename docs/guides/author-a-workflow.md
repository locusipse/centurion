# Author a workflow from a spec

Run the [author-workflow skill](../../plugins/centurion/skills/author-workflow/SKILL.md)
with the approved spec and acceptance-check paths, the target Centurion
executable and activity contracts, and the output directory. It writes Lua
bundles and a preflight handoff. In Claude Code, the
[workflow-author agent](../../plugins/centurion/agents/workflow-author.md) can do
the same job in a separate context.

From the repository root, register and install the plugin in your authoring
host:

```sh
# Codex
codex plugin marketplace add "$PWD"
codex plugin add centurion@centurion

# Claude Code
claude plugin marketplace add "$PWD"
claude plugin install centurion@centurion
```

Use [local runtime checks](../../plugins/centurion/skills/author-workflow/references/validation.md)
before handing a bundle to its submitter.

