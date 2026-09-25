# Recorded vendor streams

Real stdout from each vendor CLI, recorded 2026-09-25 (plan 1045, tech spec
D15). Adapter tests and the fixture vendor's conformance test read these, so
they describe what a real CLI emits rather than what its documentation says.

| File | CLI | Command |
|---|---|---|
| `claude-2.1.282-succeed.jsonl` | Claude Code 2.1.282 | `claude -p --output-format stream-json --verbose --permission-mode dontAsk --allowedTools=Read,Grep,Glob "Reply with exactly the word: ok"` |
| `claude-2.1.282-blocked-auth.jsonl` | Claude Code 2.1.282 | same, with an empty `CLAUDE_CONFIG_DIR` and an invalid `ANTHROPIC_API_KEY` |
| `codex-0.157.0-succeed.jsonl` | codex-cli 0.157.0 | `codex exec --json --sandbox read-only "Reply with exactly the word: ok"`, stdin `/dev/null`, in a git repository |
| `codex-0.157.0-blocked-auth.jsonl` | codex-cli 0.157.0 | same, with an empty `CODEX_HOME` and an invalid `CODEX_API_KEY` |

## What they showed

- **Authentication failures retry before they fail.** Claude announces each
  retry as `{"type":"system","subtype":"api_retry","error_status":401,...}`
  (up to ten, with backoff, about three minutes in total), then ends with a
  `result` whose `subtype` is still `success` but `is_error` is `true` and
  `api_error_status` is `401`. Codex emits `error` events reading
  `Reconnecting... n/5 (unexpected status 401 ...)` before its final `error`
  and `turn.failed`. Blocked detection can therefore act on the first
  retry's status instead of waiting out the backoff.
- **Codex reads `CODEX_API_KEY`**, and echoes a masked fragment of it
  (`sk-inval***6599`, the key's first 8 and last 4 characters) into its
  stream. A transcript canary scan must look for fragments, not only the
  whole value.
- **`codex exec` reads stdin when it is not a terminal** and waits for EOF;
  the supervisor's `/dev/null` stdin is what lets it start.
- **Codex 0.157.0 reports usage on `turn.completed`** (tech spec's open
  question), with no cost figure. Claude reports usage and `total_cost_usd`
  on its `result`.
- **Claude's `init` lists every tool** (Bash and Edit included) even under
  `--allowedTools=Read,Grep,Glob`: the flag governs permission, not the
  advertised list.

## Sanitisation

Claude's `init` event describes the operator's own configuration, since the
child runs against the operator's state directory (tech spec D5). Before
committing, `mcp_servers`, `plugins`, `skills`, `slash_commands`,
`terminal_slash_commands` and `agents` were emptied, `memory_paths` cleared,
`messaging_socket_path` redacted, MCP tool names removed from `tools`, local
paths rewritten to `/workspace` and `/home/operator`, and Codex's `cf-ray`
and request ids redacted. The keys used for the failure captures were
invalid by construction. Event order, types and every field a parser reads
are unchanged.
