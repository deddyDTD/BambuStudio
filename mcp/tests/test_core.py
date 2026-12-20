#!/usr/bin/env python3
"""Tests of the MCP transport and protocol code against core_test_server.

Usage: test_core.py <path to core_test_server>
Needs only the Python standard library.
"""

import http.client
import json
import socket
import subprocess
import sys
import unittest

TOKEN = "test-token-0123456789abcdef"
SERVER_BINARY = None


class CoreTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.process = subprocess.Popen(
            [SERVER_BINARY, TOKEN],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        line = cls.process.stdout.readline().strip()
        assert line.startswith("PORT "), line
        cls.port = int(line.split()[1])

    @classmethod
    def tearDownClass(cls):
        cls.process.stdin.close()
        cls.process.wait(timeout=10)
        cls.log = cls.process.stderr.read()
        cls.process.stdout.close()
        cls.process.stderr.close()

    def request(self, method="POST", path="/mcp", body=None, headers=None, token=TOKEN, raw_body=None):
        all_headers = {"Content-Type": "application/json", "Accept": "application/json, text/event-stream"}
        if token is not None:
            all_headers["Authorization"] = "Bearer " + token
        if headers:
            all_headers.update(headers)
        all_headers = {name: value for name, value in all_headers.items() if value is not None}
        data = raw_body if raw_body is not None else (json.dumps(body) if body is not None else None)
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        try:
            connection.request(method, path, body=data, headers=all_headers)
            response = connection.getresponse()
            text = response.read().decode("utf-8")
            return response, text
        finally:
            connection.close()

    def rpc(self, method, params=None, request_id=1):
        message = {"jsonrpc": "2.0", "id": request_id, "method": method}
        if params is not None:
            message["params"] = params
        response, text = self.request(body=message)
        self.assertEqual(response.status, 200, text)
        self.assertEqual(response.getheader("Content-Type"), "application/json")
        return json.loads(text)

    # --- access rules ---------------------------------------------------

    def test_listens_on_loopback_only(self):
        for address in self.non_loopback_addresses():
            with self.subTest(address=address):
                with self.assertRaises(OSError):
                    socket.create_connection((address, self.port), timeout=2).close()

    @staticmethod
    def non_loopback_addresses():
        addresses = set()
        try:
            for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
                addresses.add(info[4][0])
        except OSError:
            pass
        return sorted(a for a in addresses if not a.startswith("127."))

    def test_missing_token_is_refused(self):
        response, _ = self.request(body={"jsonrpc": "2.0", "id": 1, "method": "ping"}, token=None)
        self.assertEqual(response.status, 401)
        self.assertEqual(response.getheader("WWW-Authenticate"), "Bearer")

    def test_wrong_token_is_refused(self):
        for token in ("wrong", TOKEN + "x", TOKEN[:-1], ""):
            with self.subTest(token=token):
                response, _ = self.request(body={"jsonrpc": "2.0", "id": 1, "method": "ping"}, token=token)
                self.assertEqual(response.status, 401)

    def test_token_in_url_is_not_accepted(self):
        response, _ = self.request(path="/mcp?token=" + TOKEN, body={"jsonrpc": "2.0", "id": 1, "method": "ping"}, token=None)
        self.assertEqual(response.status, 401)

    def test_foreign_origin_is_refused(self):
        for origin in ("https://example.com", "http://localhost.example.com", "null", "http://127.0.0.1.example.com:80"):
            with self.subTest(origin=origin):
                response, _ = self.request(body={"jsonrpc": "2.0", "id": 1, "method": "ping"}, headers={"Origin": origin})
                self.assertEqual(response.status, 403)

    def test_loopback_origin_is_accepted(self):
        for origin in ("http://localhost:6274", "http://127.0.0.1"):
            with self.subTest(origin=origin):
                response, _ = self.request(body={"jsonrpc": "2.0", "id": 1, "method": "ping"}, headers={"Origin": origin})
                self.assertEqual(response.status, 200)

    def test_foreign_host_header_is_refused(self):
        response, _ = self.request(body={"jsonrpc": "2.0", "id": 1, "method": "ping"}, headers={"Host": "attacker.example:%d" % self.port})
        self.assertEqual(response.status, 403)

    def test_other_paths_do_not_exist(self):
        for path in ("/", "/mcp/", "/mcpx", "/login"):
            with self.subTest(path=path):
                response, _ = self.request(path=path, body={"jsonrpc": "2.0", "id": 1, "method": "ping"})
                self.assertEqual(response.status, 404)

    def test_only_post_is_allowed(self):
        for method in ("GET", "DELETE", "OPTIONS", "PUT"):
            with self.subTest(method=method):
                response, _ = self.request(method=method)
                self.assertEqual(response.status, 405)
                self.assertEqual(response.getheader("Allow"), "POST")
                self.assertIsNone(response.getheader("Access-Control-Allow-Origin"))

    def test_content_type_must_be_json(self):
        response, _ = self.request(raw_body="{}", headers={"Content-Type": "text/plain"})
        self.assertEqual(response.status, 415)

    def test_unsupported_protocol_version_header(self):
        response, _ = self.request(body={"jsonrpc": "2.0", "id": 1, "method": "ping"}, headers={"MCP-Protocol-Version": "1999-01-01"})
        self.assertEqual(response.status, 400)

    def test_oversized_body_is_refused(self):
        try:
            response, _ = self.request(raw_body="x" * (5 * 1024 * 1024))
        except OSError:
            return  # the server may close the connection before the upload ends
        self.assertEqual(response.status, 413)

    # --- protocol ---------------------------------------------------------

    def test_invalid_json(self):
        response, text = self.request(raw_body="{not json")
        self.assertEqual(response.status, 400)
        self.assertEqual(json.loads(text)["error"]["code"], -32700)

    def test_batches_are_refused(self):
        response, text = self.request(body=[{"jsonrpc": "2.0", "id": 1, "method": "ping"}])
        self.assertEqual(response.status, 400)
        self.assertEqual(json.loads(text)["error"]["code"], -32600)

    def test_initialize(self):
        reply = self.rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "t", "version": "0"}})
        result = reply["result"]
        self.assertEqual(result["protocolVersion"], "2025-06-18")
        self.assertEqual(result["serverInfo"], {"name": "core-test", "version": "0.0.0"})
        self.assertIn("tools", result["capabilities"])
        self.assertEqual(result["instructions"], "Test server.")

    def test_initialize_with_unknown_version_offers_latest(self):
        reply = self.rpc("initialize", {"protocolVersion": "1999-01-01", "capabilities": {}, "clientInfo": {"name": "t", "version": "0"}})
        self.assertEqual(reply["result"]["protocolVersion"], "2025-11-25")

    def test_notification_gets_202_and_no_body(self):
        response, text = self.request(body={"jsonrpc": "2.0", "method": "notifications/initialized"})
        self.assertEqual(response.status, 202)
        self.assertEqual(text, "")

    def test_ping(self):
        self.assertEqual(self.rpc("ping", request_id="abc"), {"jsonrpc": "2.0", "id": "abc", "result": {}})

    def test_unknown_method(self):
        self.assertEqual(self.rpc("resources/list")["error"]["code"], -32601)

    def test_tools_list(self):
        tools = self.rpc("tools/list")["result"]["tools"]
        self.assertEqual([tool["name"] for tool in tools], ["app_status", "always_fails", "picture", "echo"])
        for tool in tools:
            self.assertTrue(tool["description"])
            self.assertEqual(tool["inputSchema"]["type"], "object")

    def test_tools_call(self):
        result = self.rpc("tools/call", {"name": "app_status", "arguments": {}})["result"]
        self.assertFalse(result["isError"])
        self.assertEqual(result["structuredContent"], {"application": {"name": "stub"}})
        self.assertEqual(json.loads(result["content"][0]["text"]), result["structuredContent"])

    def test_tools_call_without_arguments(self):
        result = self.rpc("tools/call", {"name": "echo"})["result"]
        self.assertEqual(result["structuredContent"], {"arguments": {}})

    def test_tools_call_passes_arguments(self):
        result = self.rpc("tools/call", {"name": "echo", "arguments": {"plate": 2, "text": "caf\u00e9"}})["result"]
        self.assertEqual(result["structuredContent"], {"arguments": {"plate": 2, "text": "caf\u00e9"}})

    def test_tool_image_becomes_a_content_block(self):
        result = self.rpc("tools/call", {"name": "picture"})["result"]
        self.assertFalse(result["isError"])
        self.assertEqual(result["structuredContent"], {"width": 1})
        self.assertEqual(json.loads(result["content"][0]["text"]), {"width": 1})
        self.assertEqual(result["content"][1], {"type": "image", "data": "aGVsbG8=", "mimeType": "image/png"})

    def test_tool_error_is_a_result(self):
        result = self.rpc("tools/call", {"name": "always_fails"})["result"]
        self.assertTrue(result["isError"])
        self.assertEqual(result["content"][0]["text"], "No project is open.")
        self.assertNotIn("structuredContent", result)

    def test_unknown_tool(self):
        error = self.rpc("tools/call", {"name": "format_disk"})["error"]
        self.assertEqual(error["code"], -32602)

    def test_bad_tool_arguments(self):
        self.assertEqual(self.rpc("tools/call", {"name": "echo", "arguments": [1]})["error"]["code"], -32602)
        self.assertEqual(self.rpc("tools/call", {})["error"]["code"], -32602)

    def test_keep_alive_serves_several_requests(self):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        try:
            for request_id in range(3):
                connection.request(
                    "POST",
                    "/mcp",
                    body=json.dumps({"jsonrpc": "2.0", "id": request_id, "method": "ping"}),
                    headers={"Content-Type": "application/json", "Authorization": "Bearer " + TOKEN},
                )
                response = connection.getresponse()
                self.assertEqual(json.loads(response.read())["id"], request_id)
        finally:
            connection.close()


class LogTest(unittest.TestCase):
    def test_token_is_never_logged(self):
        self.assertTrue(CoreTest.log, "expected log output from the server")
        self.assertNotIn(TOKEN, CoreTest.log)
        self.assertIn("tool=app_status outcome=ok", CoreTest.log)
        self.assertIn("tool=always_fails outcome=error", CoreTest.log)


def load_tests(loader, tests, pattern):
    suite = unittest.TestSuite()
    suite.addTests(loader.loadTestsFromTestCase(CoreTest))
    suite.addTests(loader.loadTestsFromTestCase(LogTest))
    return suite


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit("usage: test_core.py <path to core_test_server>")
    SERVER_BINARY = sys.argv.pop(1)
    unittest.main()
