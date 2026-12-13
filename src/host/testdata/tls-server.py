#!/usr/bin/env python3
"""A TLS server on 127.0.0.1 for the HTTPS module's tests (ADR-0116 section 6, check C2).

Usage: tls-server.py CERT KEY COUNT. It listens on a free port, prints the port on one line, answers COUNT POSTs with
200 and a one-event stream, and exits; a handshake the client refuses is not counted. It exits after 30 seconds with
no connection.
"""

import http.server
import ssl
import sys

served = 0


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_POST(self):  # noqa: N802 (the name http.server calls)
        global served
        length = int(self.headers.get("content-length", "0"))
        self.rfile.read(length)
        body = b"event: ping\ndata: {}\n\n"
        self.send_response(200)
        self.send_header("content-type", "text/event-stream")
        self.send_header("content-length", str(len(body)))
        self.send_header("connection", "close")
        self.end_headers()
        self.wfile.write(body)
        served += 1

    def log_message(self, *_):
        pass


class Server(http.server.HTTPServer):
    timeout = 30

    def handle_timeout(self):
        sys.exit(1)

    def handle_error(self, request, client_address):
        pass


def main():
    cert, key, count = sys.argv[1], sys.argv[2], int(sys.argv[3])
    server = Server(("127.0.0.1", 0), Handler)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(cert, key)
    server.socket = context.wrap_socket(server.socket, server_side=True)
    print(server.server_address[1], flush=True)
    while served < count:
        server.handle_request()


if __name__ == "__main__":
    main()
