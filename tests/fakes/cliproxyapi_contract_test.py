#!/usr/bin/env python3
"""Contract tests for the deterministic CLIProxyAPI test double."""

from __future__ import annotations

import json
import http.client
import pathlib
import socket
import sys
import threading
import unittest
import urllib.error
import urllib.request

sys.path.insert(0, str(pathlib.Path(__file__).parent))

from cliproxyapi import ScenarioError, ScriptedCLIProxyAPIServer  # noqa: E402


FIXTURES = pathlib.Path(__file__).parent / "fixtures"
DAEMON_FIXTURES = pathlib.Path(__file__).parents[1] / "daemon" / "fixtures"


def load_fixture(name: str) -> dict:
    """Load one checked-in deterministic provider fixture."""

    return json.loads((FIXTURES / name).read_text(encoding="utf-8"))


def load_daemon_fixture(name: str) -> dict:
    """Load a daemon-facing scenario consumed through the same fake boundary."""

    return json.loads((DAEMON_FIXTURES / name).read_text(encoding="utf-8"))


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
    def test_agent_runtime_fixtures_consume_fragmented_batches_and_terminal_streams(self) -> None:
        """Keep every generalized-turn fixture executable without credentials or a network."""

        with RunningFake(load_daemon_fixture("chat_workspace_tool_twice.json")) as fake:
            streams = [
                fake.request("/v1/chat/completions", method="POST", body={}).read().decode()
                for _ in range(3)
            ]
        self.assertIn('"provider-call-read-one"', streams[0])
        self.assertIn('"provider-call-read-two"', streams[0])
        self.assertIn('"provider-call-read-three"', streams[1])
        self.assertIn('"content":"grounded "', streams[2])
        self.assertIn('"content":"after two reads"', streams[2])
        self.assertTrue(all(stream.endswith("data: [DONE]\n\n") for stream in streams))

        with RunningFake(load_daemon_fixture("chat_response_partial.json")) as fake:
            partial = fake.request("/v1/chat/completions", method="POST", body={}).read().decode()
        self.assertIn('"finish_reason":"length"', partial)
        self.assertTrue(partial.endswith("data: [DONE]\n\n"))

        with RunningFake(load_daemon_fixture("chat_response_ambiguous.json")) as fake:
            with fake.request("/v1/chat/completions", method="POST", body={}) as response:
                with self.assertRaises(http.client.IncompleteRead):
                    response.read()

    def test_deadline_fixture_stalls_before_any_terminal_provider_bytes(self) -> None:
        """A deadline test must observe a timeout rather than silently accepting late output."""

        with RunningFake(load_daemon_fixture("chat_deadline_stall.json")) as fake:
            request = urllib.request.Request(
                f"{fake.server.base_url}/chat/completions",
                data=b"{}",
                headers={"Content-Type": "application/json", "Authorization": "Bearer test-key"},
                method="POST",
            )
            with urllib.request.urlopen(request, timeout=0.05) as response:
                with self.assertRaises(socket.timeout):
                    response.read()

    def test_sequences_exact_catalog_refreshes_then_returns_the_fallback(self) -> None:
        full = load_fixture("model_catalog_34.json")
        changed = load_fixture("model_catalog_changed.json")
        empty = load_fixture("model_catalog_empty.json")
        scenario = {
            "required_api_key": "test-key",
            "models": full["data"],
            "model_catalogs": [full["data"], changed["data"], empty["data"]],
            "responses": [],
        }
        with RunningFake(scenario) as fake:
            catalogs = []
            for _ in range(4):
                with fake.request("/v1/models") as response:
                    catalogs.append(json.load(response)["data"])

        self.assertEqual(len(catalogs[0]), 34)
        self.assertEqual(
            {model["owned_by"] for model in catalogs[0]},
            {"openai", "anthropic", "antigravity"},
        )
        self.assertNotIn(
            ("openai", "gpt-5.4-mini"),
            {(model["owned_by"], model["id"]) for model in catalogs[1]},
        )
        self.assertIn(
            ("other", "gpt-5.4-mini"),
            {(model["owned_by"], model["id"]) for model in catalogs[1]},
        )
        self.assertEqual(catalogs[2], [])
        self.assertEqual(catalogs[3], full["data"])

    def test_scripts_snapshot_bound_catalog_pages_without_collapsing_variants(self) -> None:
        scenario = {
            "required_api_key": "test-key",
            "ordered": False,
            "responses": [
                {
                    "request": {"method": "GET", "path": "/v1/models?limit=2"},
                    "response": {
                        "json": {
                            "object": "list",
                            "data": [
                                {"id": "gpt-5.4", "owned_by": "openai"},
                                {"id": "gpt-5.4-mini", "owned_by": "openai"},
                            ],
                            "next": "snapshot-7:openai/gpt-5.4-mini",
                        }
                    },
                },
                {
                    "request": {
                        "method": "GET",
                        "path": "/v1/models?limit=2&after=snapshot-7%3Aopenai%2Fgpt-5.4-mini",
                    },
                    "response": {
                        "json": {
                            "object": "list",
                            "data": [
                                {"id": "gpt-5.4-mini-latest", "owned_by": "openai"},
                                {"id": "gpt-image-2", "owned_by": "openai"},
                            ],
                        }
                    },
                },
            ],
        }
        with RunningFake(scenario) as fake:
            with fake.request("/v1/models?limit=2") as response:
                first = json.load(response)
            with fake.request(
                "/v1/models?limit=2&after=snapshot-7%3Aopenai%2Fgpt-5.4-mini"
            ) as response:
                second = json.load(response)

        self.assertEqual(first["next"], "snapshot-7:openai/gpt-5.4-mini")
        self.assertEqual(
            [model["id"] for model in first["data"] + second["data"]],
            ["gpt-5.4", "gpt-5.4-mini", "gpt-5.4-mini-latest", "gpt-image-2"],
        )

    def test_profile_fixture_covers_streams_tools_structure_identity_and_failures(self) -> None:
        scenario = load_fixture("model_adapter_profiles.json")
        requests = [
            {"model": "gpt-5.4-mini", "messages": [], "stream": True},
            {
                "model": "claude-opus-4-6",
                "messages": [],
                "stream": True,
                "tools": [{"type": "function"}],
            },
            {
                "model": "gemini-3-flash",
                "messages": [],
                "stream": True,
                "response_format": {"type": "json_object"},
            },
            {"model": "gpt-5.4", "messages": [], "stream": True},
        ]
        with RunningFake(scenario) as fake:
            streams = []
            for request in requests:
                with fake.request(
                    "/v1/chat/completions", method="POST", body=request
                ) as response:
                    streams.append(response.read().decode())

            failures = {}
            for failure in (
                "quota",
                "rate-limit",
                "unavailable",
                "refusal",
                "authentication",
                "permission",
                "invalid-request",
            ):
                with self.assertRaises(urllib.error.HTTPError) as rejected:
                    fake.request(
                        "/v1/chat/completions", method="POST", body={"case": failure}
                    )
                failures[failure] = (
                    rejected.exception.code,
                    json.load(rejected.exception)["error"]["type"],
                )
                rejected.exception.close()
            with fake.request(
                "/v1/chat/completions", method="POST", body={"case": "malformed"}
            ) as response:
                malformed = response.read()

        self.assertIn('"model":"gpt-5.4-mini-2026-07-17"', streams[0])
        self.assertIn('"tool_calls"', streams[1])
        self.assertIn('"model":"gemini-3-flash"', streams[2])
        self.assertIn('"model":"gpt-5-latest"', streams[3])
        self.assertEqual(
            failures,
            {
                "quota": (429, "insufficient_quota"),
                "rate-limit": (429, "rate_limit_error"),
                "unavailable": (503, "provider_unavailable"),
                "refusal": (400, "safety_refusal"),
                "authentication": (401, "authentication_error"),
                "permission": (403, "permission_error"),
                "invalid-request": (400, "invalid_request_error"),
            },
        )
        self.assertEqual(malformed, b"{not-json")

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

    def test_rejects_non_array_catalog_sequences(self) -> None:
        with self.assertRaises(ScenarioError):
            ScriptedCLIProxyAPIServer(
                "127.0.0.1", 0, {"model_catalogs": [{"data": []}]}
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
