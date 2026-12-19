#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise native metadata through the production model-cache refresh."""

import http.server
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import unittest


BINARY = Path(sys.argv.pop(1)).resolve()


class CatalogTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="snag-lmstudio-")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.state = self.root / "state"
        self.config = self.root / "config.ini"
        self.cache = self.state / "models.json"
        self.paths = []
        self.status = 200
        self.compatible = {"data": [
            {"id": "model", "max_output_tokens": 2048}, {"id": "large"},
            {"id": "unloaded"}, {"id": "compat-only"},
        ]}
        self.native = {"models": [
            {"type": "llm", "key": "model", "max_context_length": 1048576,
             "loaded_instances": [
                 {"id": "model", "config": {"context_length": 8192}},
                 {"id": "large", "config": {"context_length": 32768}},
             ], "capabilities": {"reasoning": {
                 "allowed_options": ["off", "low", "high", "xhigh", "on"], "default": "on"}}},
            {"type": "llm", "key": "unloaded", "max_context_length": 131072,
             "loaded_instances": []},
            {"type": "llm", "key": "native-only", "max_context_length": 131072,
             "loaded_instances": []},
        ]}
        case = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *_args):
                pass

            def do_GET(self):
                case.paths.append((self.path, self.headers.get("Authorization")))
                if self.path == "/relay/v1/models":
                    status, payload = 200, case.compatible
                elif self.path == "/relay/api/v1/models":
                    status, payload = case.status, case.native
                else:
                    status, payload = 404, {}
                data = json.dumps(payload).encode()
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        thread = threading.Thread(target=self.server.serve_forever, kwargs={"poll_interval": .02})
        thread.start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(thread.join, 2)
        self.addCleanup(self.server.shutdown)

    def refresh(self, name="lmstudio", success=True):
        self.config.write_text(f"[provider {name}]\nauth = api_key\n"
                               f"base_url = http://127.0.0.1:{self.server.server_port}/relay/v1/\n"
                               'api_key = "fixture-local"\n')
        self.config.chmod(0o600)
        result = subprocess.run([BINARY, "--config", self.config, "--dotdir", self.state,
                                 "--update-model-cache", "-l", "0", "--no-color"],
                                cwd=self.root, capture_output=True, text=True, timeout=15)
        if not success:
            self.assertNotEqual(result.returncode, 0, result.stdout)
            return result.stderr
        self.assertEqual(result.returncode, 0, result.stderr)
        return {row["id"]: row for row in json.loads(self.cache.read_text())["providers"][0]["models"]}

    def test_loaded_context_and_response_efforts(self):
        rows = self.refresh()
        self.assertEqual(list(rows), ["model", "large", "unloaded", "compat-only"])
        self.assertEqual(rows["model"]["limits"]["context_window_tokens"], 8192)
        self.assertEqual(rows["model"]["limits"]["max_context_window_tokens"], 1048576)
        self.assertEqual(rows["model"]["limits"]["max_output_tokens"], 2048)
        self.assertEqual(rows["model"]["efforts"], ["none", "low", "high", "xhigh"])
        self.assertEqual(rows["model"]["default_effort"], "high")
        self.assertEqual(rows["large"]["limits"]["context_window_tokens"], 32768)
        self.assertIsNone(rows["unloaded"]["limits"]["context_window_tokens"])
        self.assertEqual(rows["unloaded"]["limits"]["max_context_window_tokens"], 131072)
        self.assertIsNone(rows["compat-only"]["limits"]["max_context_window_tokens"])
        self.assertEqual(self.paths, [("/relay/v1/models", "Bearer fixture-local"),
                                      ("/relay/api/v1/models", "Bearer fixture-local")])

        self.native["models"][0]["loaded_instances"][0]["config"]["context_length"] = 65536
        self.assertEqual(self.refresh()["model"]["limits"]["context_window_tokens"], 32768)

    def test_other_provider_never_probes_native_route(self):
        self.status = 403
        rows = self.refresh("other")
        self.assertEqual(self.paths, [("/relay/v1/models", "Bearer fixture-local")])
        self.assertIsNone(rows["model"]["limits"]["context_window_tokens"])
        self.assertEqual(rows["model"]["limits"]["max_output_tokens"], 2048)

    def test_missing_route_keeps_compatible_catalog(self):
        self.status = 404
        self.assertIsNone(self.refresh()["model"]["limits"]["context_window_tokens"])

    def test_invalid_metadata_or_auth_failure_preserves_cache(self):
        self.refresh()
        before = self.cache.read_bytes()
        self.native["models"][0]["loaded_instances"][0]["config"]["context_length"] = 0
        self.assertIn("invalid LM Studio model metadata", self.refresh(success=False))
        self.assertEqual(self.cache.read_bytes(), before)
        self.status = 403
        self.assertIn("HTTP 403", self.refresh(success=False))
        self.assertEqual(self.cache.read_bytes(), before)


if __name__ == "__main__":
    unittest.main()
