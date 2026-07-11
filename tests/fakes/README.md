# Scripted CLIProxyAPI fake

`cliproxyapi.py` is the deterministic provider boundary used by model-client
and orchestration tests. It uses only the Python standard library and never
contacts a real provider.

A scenario contains an optional model catalog, an optional required bearer
token, and an ordered response script:

```json
{
  "required_api_key": "test-key",
  "models": [{"id": "gpt-coder-test", "object": "model"}],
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

For a future process-level test, start the fake with an ephemeral port:

```sh
python3 tests/fakes/cliproxyapi.py \
  --scenario /path/to/scenario.json \
  --ready-file /tmp/centurion-fake-ready.json
```

The ready file contains the selected `/v1` base URL. Test-only health and
request-ledger endpoints are available at `/__fake/health` and
`/__fake/requests`.
