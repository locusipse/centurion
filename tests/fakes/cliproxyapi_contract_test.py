#!/usr/bin/env python3
"""Contract tests for the deterministic CLIProxyAPI test double."""

from __future__ import annotations

import json
import http.client
import pathlib
import sys
import threading
import unittest
import urllib.error
import urllib.request

sys.path.insert(0, str(pathlib.Path(__file__).parent))

from cliproxyapi import ScenarioError, ScriptedCLIProxyAPIServer  # noqa: E402


class RunningFake:
    """Own a fake server and its serving thread for one test."""

    def __init__(self, scenario: dict):
        self.server = ScriptedCLIProxyAPIServer("127.0.0.1", 0, scenario)
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)

    def __enter__(self) -> "RunningFake":
        self.thread.start()
        return self

    def __exit__(self, *_error: object) -> None:
        self.server.shutdown()
        self.thread.join()
        self.server.server_close()

    def request(
        self,
        path: str,
        *,
        method: str = "GET",
        body: dict | None = None,
        authorized: bool = True,
    ) -> urllib.response.addinfourl:
        data = None if body is None else json.dumps(body).encode()
        headers = {"Content-Type": "application/json"}
        if authorized:
            headers["Authorization"] = "Bearer test-key"
        request = urllib.request.Request(
            f"{self.server.base_url.removesuffix('/v1')}{path}",
            data=data,
            headers=headers,
            method=method,
        )
        return urllib.request.urlopen(request, timeout=2)


class CLIProxyAPIFakeContractTest(unittest.TestCase):
    def test_discovers_scripted_models_and_requires_authentication(self) -> None:
        scenario = {
            "required_api_key": "test-key",
            "models": [
                {"id": "claude-opus-test", "object": "model", "owned_by": "anthropic"},
                {"id": "gpt-coder-test", "object": "model", "owned_by": "openai"},
            ],
            "responses": [],
        }
        with RunningFake(scenario) as fake:
            with fake.request("/v1/models") as response:
                payload = json.load(response)
            self.assertEqual(
                [model["id"] for model in payload["data"]],
                ["claude-opus-test", "gpt-coder-test"],
            )
            with self.assertRaises(urllib.error.HTTPError) as rejected:
                fake.request("/v1/models", authorized=False)
            self.assertEqual(rejected.exception.code, 401)
            rejected.exception.close()

    def test_scripts_rate_limit_then_streaming_completion_and_records_requests(self) -> None:
        request_body = {"model": "gpt-coder-test", "messages": [{"role": "user", "content": "work"}], "stream": True}
        scenario = {
            "required_api_key": "test-key",
            "responses": [
                {
                    "request": {"method": "POST", "path": "/v1/chat/completions", "json": request_body},
                    "response": {
                        "status": 429,
                        "headers": {"Retry-After": "7"},
                        "json": {"error": {"type": "rate_limit_error", "message": "slow down"}},
                    },
                },
                {
                    "request": {"method": "POST", "path": "/v1/chat/completions", "json": request_body},
                    "response": {
                        "status": 200,
                        "stream": [
                            {"choices": [{"delta": {"content": "done"}}]},
                            "[DONE]",
                        ],
                    },
                },
            ],
        }
        with RunningFake(scenario) as fake:
            with self.assertRaises(urllib.error.HTTPError) as limited:
                fake.request("/v1/chat/completions", method="POST", body=request_body)
            self.assertEqual(limited.exception.code, 429)
            self.assertEqual(limited.exception.headers["Retry-After"], "7")
            limited.exception.close()

            with fake.request("/v1/chat/completions", method="POST", body=request_body) as response:
                stream = response.read().decode()
            self.assertEqual(response.headers["Content-Type"], "text/event-stream")
            self.assertIn('data: {"choices":[{"delta":{"content":"done"}}]}', stream)
            self.assertTrue(stream.endswith("data: [DONE]\n\n"))
            self.assertEqual(len(fake.server.request_snapshot()), 2)
            self.assertEqual(
                fake.server.request_snapshot()[0]["headers"]["authorization"],
                "<redacted>",
            )

    def test_scripts_model_discovery_failure(self) -> None:
        scenario = {
            "responses": [
                {
                    "request": {"method": "GET", "path": "/v1/models"},
                    "response": {
                        "status": 503,
                        "json": {"error": {"type": "provider_unavailable"}},
                    },
                }
            ]
        }
        with RunningFake(scenario) as fake:
            with self.assertRaises(urllib.error.HTTPError) as unavailable:
                fake.request("/v1/models")
            self.assertEqual(unavailable.exception.code, 503)
            unavailable.exception.close()

    def test_fragments_and_disconnects_mid_response(self) -> None:
        scenario = {
            "responses": [
                {
                    "request": {"method": "POST", "path": "/v1/chat/completions"},
                    "response": {
                        "status": 200,
                        "headers": {"Content-Type": "text/event-stream"},
                        "fragments": ["data: {\"split", "\":true}\n\n", "data: [DONE]\n\n"],
                        "disconnect_after_fragments": 2,
                    },
                }
            ]
        }
        with RunningFake(scenario) as fake:
            with fake.request("/v1/chat/completions", method="POST", body={}) as response:
                with self.assertRaises(http.client.IncompleteRead):
                    response.read()

    def test_mismatch_does_not_consume_the_scripted_response(self) -> None:
        scenario = {
            "responses": [
                {
                    "request": {"method": "POST", "path": "/v1/chat/completions"},
                    "response": {"status": 200, "json": {"id": "expected"}},
                }
            ]
        }
        with RunningFake(scenario) as fake:
            with self.assertRaises(urllib.error.HTTPError) as mismatch:
                fake.request("/v1/responses", method="POST", body={})
            self.assertEqual(mismatch.exception.code, 409)
            mismatch.exception.close()
            with fake.request("/v1/chat/completions", method="POST", body={}) as response:
                self.assertEqual(json.load(response)["id"], "expected")

    def test_rejects_ambiguous_response_shapes(self) -> None:
        with self.assertRaises(ScenarioError):
            ScriptedCLIProxyAPIServer(
                "127.0.0.1",
                0,
                {"responses": [{"response": {"status": 200, "json": {}, "body": "duplicate"}}]},
            )

    def test_generates_a_bounded_repeated_response_without_a_large_fixture(self) -> None:
        scenario = {
            "responses": [
                {
                    "request": {"method": "GET", "path": "/v1/generated"},
                    "response": {
                        "status": 200,
                        "repeat": {"fragment": "abcd", "count": 1024},
                    },
                }
            ]
        }
        with RunningFake(scenario) as fake:
            with fake.request("/v1/generated") as response:
                body = response.read()
            self.assertEqual(len(body), 4096)
            self.assertTrue(body.startswith(b"abcdabcd"))
            self.assertTrue(body.endswith(b"abcdabcd"))

    def test_rejects_non_loopback_binding(self) -> None:
        with self.assertRaises(ScenarioError):
            ScriptedCLIProxyAPIServer("0.0.0.0", 0, {"responses": []})

    def test_allows_explicit_isolated_container_binding(self) -> None:
        server = ScriptedCLIProxyAPIServer(
            "0.0.0.0", 0, {"responses": []}, allow_non_loopback=True
        )
        server.server_close()


if __name__ == "__main__":
    unittest.main(verbosity=2)
