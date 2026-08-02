#!/usr/bin/env python3
"""Deterministic, script-driven CLIProxyAPI test double.

The fake deliberately implements only the OpenAI-compatible seams Centurion
owns. Tests provide an ordered response script, while model discovery and the
request ledger remain available throughout the server lifetime.
"""

from __future__ import annotations

import argparse
import collections
import copy
import ipaddress
import json
import os
import pathlib
import socket
import threading
import time
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any


JsonObject = dict[str, Any]
MAX_REQUEST_BYTES = 1024 * 1024
MAX_LEDGER_ENTRIES = 1024


class ScenarioError(ValueError):
    """Raised when a fake-server scenario is structurally invalid."""


def _validate_scenario(scenario: JsonObject) -> None:
    allowed = {"model_catalogs", "models", "ordered", "required_api_key", "responses"}
    unknown = set(scenario) - allowed
    if unknown:
        raise ScenarioError(f"unknown scenario fields: {sorted(unknown)}")
    if not isinstance(scenario.get("models", []), list):
        raise ScenarioError("models must be an array")
    if not isinstance(scenario.get("model_catalogs", []), list):
        raise ScenarioError("model_catalogs must be an array")
    for index, catalog in enumerate(scenario.get("model_catalogs", [])):
        if not isinstance(catalog, list):
            raise ScenarioError(f"model_catalogs[{index}] must be an array")
    if not isinstance(scenario.get("responses", []), list):
        raise ScenarioError("responses must be an array")
    for index, response in enumerate(scenario.get("responses", [])):
        if not isinstance(response, dict) or "response" not in response:
            raise ScenarioError(f"responses[{index}] must contain response")
        variants = {"json", "body", "stream", "fragments", "repeat"}.intersection(
            response["response"]
        )
        if len(variants) != 1:
            raise ScenarioError(
                f"responses[{index}].response must select exactly one of json, body, stream, fragments, or repeat"
            )
        repeated = response["response"].get("repeat")
        if repeated is not None and (
            not isinstance(repeated, dict)
            or not isinstance(repeated.get("fragment"), str)
            or not isinstance(repeated.get("count"), int)
            or repeated["count"] < 0
            or repeated["count"] > 65536
        ):
            raise ScenarioError(
                f"responses[{index}].response.repeat requires a fragment string and count from 0 through 65536"
            )
        delay = response["response"].get("delay_before_fragments_ms", 0)
        if not isinstance(delay, int) or delay < 0 or delay > 5000:
            raise ScenarioError(
                f"responses[{index}].response.delay_before_fragments_ms must be from 0 through 5000"
            )


class ScriptedCLIProxyAPIServer(ThreadingHTTPServer):
    """Loopback HTTP server backed by an ordered response scenario."""

    daemon_threads = True

    def __init__(
        self, host: str, port: int, scenario: JsonObject, *, allow_non_loopback: bool = False
    ):
        _validate_scenario(scenario)
        if (
            not allow_non_loopback
            and host != "localhost"
            and not ipaddress.ip_address(host).is_loopback
        ):
            raise ScenarioError("the fake CLIProxyAPI may bind only to loopback")
        super().__init__((host, port), _CLIProxyAPIHandler)
        self.models = scenario.get("models", [])
        self.model_catalogs = collections.deque(scenario.get("model_catalogs", []))
        self.required_api_key = scenario.get("required_api_key")
        self.ordered = scenario.get("ordered", True)
        self.responses = collections.deque(scenario.get("responses", []))
        self.requests: list[JsonObject] = []
        self.state_lock = threading.Lock()

    @property
    def base_url(self) -> str:
        """Return the bound OpenAI-compatible base URL."""

        host, port = self.server_address
        return f"http://{host}:{port}/v1"

    def record(self, request: JsonObject) -> None:
        """Append one provider-facing request to the deterministic ledger."""

        recorded = copy.deepcopy(request)
        if "authorization" in recorded["headers"]:
            recorded["headers"]["authorization"] = "<redacted>"
        with self.state_lock:
            if len(self.requests) >= MAX_LEDGER_ENTRIES:
                self.requests.pop(0)
            self.requests.append(recorded)

    def request_snapshot(self) -> list[JsonObject]:
        """Return an isolated copy of the request ledger."""

        with self.state_lock:
            return list(self.requests)

    def take_model_catalog(self) -> list[JsonObject] | None:
        """Consume the next scripted discovery catalog, if one remains."""

        with self.state_lock:
            if not self.model_catalogs:
                return None
            return copy.deepcopy(self.model_catalogs.popleft())

    def take_response(self, request: JsonObject) -> tuple[JsonObject | None, str | None]:
        """Consume the next response only when its request expectation matches."""

        with self.state_lock:
            if not self.responses:
                return None, "script exhausted"
            if self.ordered:
                scripted = self.responses[0]
                mismatch = _request_mismatch(scripted.get("request", {}), request)
                if mismatch:
                    return None, mismatch
                self.responses.popleft()
            else:
                scripted = next(
                    (
                        candidate
                        for candidate in self.responses
                        if _request_mismatch(candidate.get("request", {}), request) is None
                    ),
                    None,
                )
                if scripted is None:
                    return None, "no unordered script entry matched the request"
                self.responses.remove(scripted)
            return scripted["response"], None

    def next_matches(self, request: JsonObject) -> bool:
        """Report whether the next or any unordered entry matches a request."""

        with self.state_lock:
            candidates = list(self.responses) if not self.ordered else list(self.responses)[:1]
            return any(
                _request_mismatch(candidate.get("request", {}), request) is None
                for candidate in candidates
            )


def _request_mismatch(expected: JsonObject, actual: JsonObject) -> str | None:
    for field in ("method", "path", "json"):
        if field in expected and expected[field] != actual.get(field):
            return f"expected {field}={expected[field]!r}, got {actual.get(field)!r}"
    expected_headers = {
        name.lower(): value for name, value in expected.get("headers", {}).items()
    }
    for name, value in expected_headers.items():
        if actual["headers"].get(name) != value:
            return f"expected header {name}={value!r}"
    return None


class _CLIProxyAPIHandler(BaseHTTPRequestHandler):
    server: ScriptedCLIProxyAPIServer
    protocol_version = "HTTP/1.1"

    def log_message(self, _format: str, *_args: object) -> None:
        # Tests own diagnostics through the request ledger.
        return

    def do_GET(self) -> None:  # noqa: N802 - BaseHTTPRequestHandler API
        if self.path == "/__fake/health":
            self._send_json(HTTPStatus.OK, {"status": "ready"})
            return
        if self.path == "/__fake/requests":
            self._send_json(HTTPStatus.OK, {"requests": self.server.request_snapshot()})
            return
        request = self._capture_request(b"")
        self.server.record(request)
        if not self._authorized():
            return
        if self.path == "/v1/models":
            if self.server.next_matches(request):
                self._dispatch_script(request)
                return
            catalog = self.server.take_model_catalog()
            if catalog is not None:
                self._send_json(HTTPStatus.OK, {"object": "list", "data": catalog})
                return
            self._send_json(
                HTTPStatus.OK,
                {"object": "list", "data": self.server.models},
            )
            return
        self._dispatch_script(request)

    def do_POST(self) -> None:  # noqa: N802 - BaseHTTPRequestHandler API
        length = int(self.headers.get("Content-Length", "0"))
        if length < 0 or length > MAX_REQUEST_BYTES:
            self._send_json(
                HTTPStatus.REQUEST_ENTITY_TOO_LARGE,
                {"error": {"type": "request_too_large", "message": "request exceeds fake limit"}},
            )
            return
        body = self.rfile.read(length)
        request = self._capture_request(body)
        self.server.record(request)
        if not self._authorized():
            return
        self._dispatch_script(request)

    def _authorized(self) -> bool:
        required = self.server.required_api_key
        if required is None:
            return True
        if self.headers.get("Authorization") == f"Bearer {required}":
            return True
        self._send_json(
            HTTPStatus.UNAUTHORIZED,
            {"error": {"type": "authentication_error", "message": "invalid API key"}},
        )
        return False

    def _capture_request(self, body: bytes) -> JsonObject:
        parsed: Any = None
        if body:
            try:
                parsed = json.loads(body)
            except json.JSONDecodeError:
                parsed = None
        return {
            "method": self.command,
            "path": self.path,
            "headers": {name.lower(): value for name, value in self.headers.items()},
            "body": body.decode("utf-8", errors="replace"),
            "json": parsed,
        }

    def _dispatch_script(self, request: JsonObject) -> None:
        response, mismatch = self.server.take_response(request)
        if mismatch:
            self._send_json(
                HTTPStatus.CONFLICT,
                {"error": {"type": "fake_scenario_mismatch", "message": mismatch}},
            )
            return
        assert response is not None
        status = int(response.get("status", HTTPStatus.OK))
        headers = response.get("headers", {})
        if "json" in response:
            self._send_json(status, response["json"], headers)
        elif "stream" in response:
            fragments = []
            for event in response["stream"]:
                payload = event if isinstance(event, str) else json.dumps(event, separators=(",", ":"))
                fragments.append(f"data: {payload}\n\n".encode())
            self._send_fragments(
                status,
                fragments,
                {"Content-Type": "text/event-stream", **headers},
                response,
            )
        elif "fragments" in response:
            self._send_fragments(
                status,
                [fragment.encode() for fragment in response["fragments"]],
                headers,
                response,
            )
        elif "repeat" in response:
            fragment = response["repeat"]["fragment"].encode()
            self._send_fragments(
                status,
                [fragment] * int(response["repeat"]["count"]),
                headers,
                response,
            )
        else:
            body = response["body"].encode()
            disconnect_after = response.get("disconnect_after_bytes")
            if disconnect_after is not None:
                body = body[: int(disconnect_after)]
                self._send_partial(status, body, len(response["body"].encode()), headers)
            else:
                self._send_bytes(status, body, headers)

    def _send_fragments(
        self,
        status: int,
        fragments: list[bytes],
        headers: JsonObject,
        response: JsonObject,
    ) -> None:
        disconnect_after = response.get("disconnect_after_fragments")
        expected_length = sum(len(fragment) for fragment in fragments)
        self.send_response(status)
        for name, value in headers.items():
            self.send_header(name, str(value))
        self.send_header("Content-Length", str(expected_length))
        self.send_header("Connection", "close")
        self.end_headers()
        delay = int(response.get("delay_before_fragments_ms", 0))
        if delay:
            time.sleep(delay / 1000)
        for index, fragment in enumerate(fragments):
            if disconnect_after is not None and index >= int(disconnect_after):
                self._abort_connection()
                return
            try:
                self.wfile.write(fragment)
                self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError):
                # Deadline fixtures intentionally let the client abandon a
                # stalled stream before any terminal event is sent.
                return

    def _send_partial(self, status: int, body: bytes, expected_length: int, headers: JsonObject) -> None:
        self.send_response(status)
        for name, value in headers.items():
            self.send_header(name, str(value))
        self.send_header("Content-Length", str(expected_length))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)
        self.wfile.flush()
        self._abort_connection()

    def _abort_connection(self) -> None:
        self.connection.shutdown(socket.SHUT_RDWR)
        self.connection.close()

    def _send_json(
        self,
        status: int,
        value: Any,
        headers: JsonObject | None = None,
    ) -> None:
        body = json.dumps(value, separators=(",", ":")).encode()
        self._send_bytes(
            status,
            body,
            {"Content-Type": "application/json", **(headers or {})},
        )

    def _send_bytes(self, status: int, body: bytes, headers: JsonObject) -> None:
        self.send_response(status)
        for name, value in headers.items():
            self.send_header(name, str(value))
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)


def _main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scenario", required=True, type=pathlib.Path)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", default=0, type=int)
    parser.add_argument("--ready-file", type=pathlib.Path)
    parser.add_argument(
        "--watchdog-fd",
        action="append",
        default=[],
        type=int,
        help="exit when any inherited launcher watchdog pipe reaches EOF",
    )
    parser.add_argument(
        "--exit-notify-fd",
        type=int,
        help="an inherited descriptor retained until this fake exits",
    )
    parser.add_argument(
        "--allow-non-loopback",
        action="store_true",
        help="permit a container-network bind; use only in an isolated test namespace",
    )
    arguments = parser.parse_args()
    scenario = json.loads(arguments.scenario.read_text(encoding="utf-8"))
    server = ScriptedCLIProxyAPIServer(
        arguments.host,
        arguments.port,
        scenario,
        allow_non_loopback=arguments.allow_non_loopback,
    )
    if arguments.ready_file:
        temporary = arguments.ready_file.with_name(
            f".{arguments.ready_file.name}.{os.getpid()}.tmp"
        )
        temporary.write_text(
            json.dumps({"base_url": server.base_url}), encoding="utf-8"
        )
        temporary.replace(arguments.ready_file)

    # Test launchers commonly inherit CTest's captured stdout/stderr. If one
    # crashes, its C++ RAII cleanup cannot reap this fake, which would keep
    # those descriptors open and make CTest wait forever for EOF. A launcher
    # owns each pipe's write end exclusively, so EOF identifies that original
    # launcher without relying on a numeric PID that the OS could recycle.
    def exit_when_watchdog_closes(watchdog_fd: int) -> None:
        while os.read(watchdog_fd, 1):
            pass
        os._exit(0)

    for watchdog_fd in arguments.watchdog_fd:
        threading.Thread(
            target=exit_when_watchdog_closes, args=(watchdog_fd,), daemon=True
        ).start()
    try:
        server.serve_forever()
    finally:
        server.server_close()


if __name__ == "__main__":
    _main()
