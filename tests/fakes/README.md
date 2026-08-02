# Scripted CLIProxyAPI fake

`cliproxyapi.py` is the deterministic provider boundary used by model-client
and orchestration tests. It uses only the Python standard library and never
contacts a real provider.

A scenario contains an optional fallback model catalog, optional successive
`model_catalogs` consumed by `/v1/models` refreshes, an optional required bearer
token, and an ordered response script:

```json
{
  "required_api_key": "test-key",
  "models": [{"id": "gpt-coder-test", "object": "model"}],
  "model_catalogs": [
    [{"id": "gpt-coder-test", "object": "model"}],
    []
  ],
  "responses": [
    {
      "request": {
        "method": "POST",
        "path": "/v1/chat/completions"
      },
      "response": {
        "status": 429,
        "headers": {"Retry-After": "7"},
        "json": {"error": {"type": "rate_limit_error"}}
      }
    }
  ]
}
```

Script entries are consumed only when the method, path, optional exact JSON,
and optional header expectations match. A mismatch returns HTTP 409 and leaves
the entry queued. Responses can contain exactly one of `json`, `body`, or
`stream`; stream entries are encoded as server-sent `data:` events.

Successive `model_catalogs` make add/remove and empty-refresh transitions
deterministic. After that sequence is exhausted, `/v1/models` returns the
fallback `models` array. An explicitly scripted matching `/v1/models` response
takes precedence, so transport, authentication, malformed-catalog, and other
classified failures can be interleaved with successful refreshes.

For a future process-level test, start the fake with an ephemeral port:

```sh
python3 tests/fakes/cliproxyapi.py \
  --scenario /path/to/scenario.json \
  --ready-file /tmp/centurion-fake-ready.json
```

The ready file contains the selected `/v1` base URL. Test-only health and
request-ledger endpoints are available at `/__fake/health` and
`/__fake/requests`.

The checked-in `fixtures/` corpus is shared by the fake contract and daemon
qualification tests. `model_catalog_34.json` freezes the reviewed evidence
inventory, while the changed, empty, and duplicate catalogs exercise refresh
and fail-closed transitions. `model_adapter_profiles.json` covers the three
compiled adapter profiles with fragmented content, tool calls, structured
output, exact/alias/mismatched identities, and stable provider failure shapes.

Daemon-facing generalized-turn scripts live in `tests/daemon/fixtures/` and
are exercised through this same fake without network access or provider
credentials. `chat_workspace_tool_twice.json` deliberately splits every
tool-call argument and terminal response across legal SSE events. The partial,
ambiguous, and deadline fixtures model the three non-success terminal
boundaries: an explicit `length` finish, a disconnect after dispatched output,
and a response stalled before any terminal bytes. The fake contract test
consumes each script so an added fixture cannot be silently skipped.
