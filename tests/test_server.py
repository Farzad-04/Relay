import http.client
import os
import shutil
import socket
import subprocess
import tempfile
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


class HttpServerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        subprocess.run(["make"], cwd=ROOT, check=True, stdout=subprocess.DEVNULL)
        cls.temp_dir = tempfile.TemporaryDirectory()
        cls.document_root = Path(cls.temp_dir.name)
        for asset in (ROOT / "public").iterdir():
            if asset.is_file():
                shutil.copy2(asset, cls.document_root / asset.name)
        (cls.document_root / "sample.txt").write_text("text body", encoding="utf-8")
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            cls.port = sock.getsockname()[1]
        cls.process = subprocess.Popen(
            [
                str(ROOT / "out" / "http_server"),
                "--port", str(cls.port), "--root", str(cls.document_root), "--threads", "4"
            ],
            cwd=ROOT,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if cls.process.poll() is not None:
                raise RuntimeError("HTTP server exited during startup")
            try:
                with socket.create_connection(("127.0.0.1", cls.port), timeout=0.1):
                    break
            except OSError:
                time.sleep(0.05)
        else:
            cls.process.terminate()
            raise RuntimeError("HTTP server did not start")

    @classmethod
    def tearDownClass(cls):
        cls.process.terminate()
        try:
            cls.process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            cls.process.kill()
            cls.process.wait()
        cls.temp_dir.cleanup()

    def request(self, method, path):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=3)
        connection.request(method, path)
        response = connection.getresponse()
        result = response.status, response.getheaders(), response.read()
        connection.close()
        return result

    def test_serves_index_and_mime_type(self):
        status, headers, body = self.request("GET", "/")
        self.assertEqual(status, 200)
        self.assertIn(b"REQUEST WORKBENCH", body)
        self.assertIn(("Content-Type", "text/html; charset=utf-8"), headers)

    def test_serves_interactive_ui_assets(self):
        for path, content_type in (
            ("/styles.css", "text/css; charset=utf-8"),
            ("/app.js", "text/javascript; charset=utf-8"),
        ):
            with self.subTest(path=path):
                status, headers, body = self.request("GET", path)
                self.assertEqual(status, 200)
                self.assertTrue(body)
                self.assertIn(("Content-Type", content_type), headers)

    def test_head_returns_headers_without_body(self):
        status, headers, body = self.request("HEAD", "/sample.txt")
        self.assertEqual(status, 200)
        self.assertEqual(body, b"")
        self.assertIn(("Content-Length", "9"), headers)

    def test_missing_file_returns_404(self):
        status, _, _ = self.request("GET", "/missing.txt")
        self.assertEqual(status, 404)

    def test_unsupported_method_returns_405(self):
        status, headers, _ = self.request("POST", "/")
        self.assertEqual(status, 405)
        self.assertIn(("Connection", "close"), headers)

    def test_rejects_path_traversal(self):
        outside = self.document_root.parent / "outside.txt"
        outside.write_text("not public", encoding="utf-8")
        try:
            status, _, _ = self.request("GET", "/%2e%2e/outside.txt")
            self.assertEqual(status, 403)
        finally:
            os.unlink(outside)

    def test_rejects_symlink_outside_document_root(self):
        outside = self.document_root.parent / "secret.txt"
        outside.write_text("not public", encoding="utf-8")
        link = self.document_root / "secret.txt"
        try:
            link.symlink_to(outside)
            status, _, _ = self.request("GET", "/secret.txt")
            self.assertEqual(status, 403)
        finally:
            link.unlink(missing_ok=True)
            outside.unlink(missing_ok=True)

    def test_rejects_request_body(self):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=3)
        connection.request("GET", "/", body="unexpected")
        response = connection.getresponse()
        self.assertEqual(response.status, 400)
        response.read()
        connection.close()

    def test_handles_concurrent_connections(self):
        with ThreadPoolExecutor(max_workers=12) as executor:
            results = list(executor.map(lambda _: self.request("GET", "/sample.txt")[0], range(48)))
        self.assertEqual(results, [200] * 48)

    def test_reuses_http11_connection(self):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=3)
        try:
            for _ in range(3):
                connection.request("GET", "/sample.txt")
                response = connection.getresponse()
                self.assertEqual(response.status, 200)
                self.assertEqual(response.read(), b"text body")
                self.assertEqual(response.getheader("Connection"), "keep-alive")
        finally:
            connection.close()


if __name__ == "__main__":
    unittest.main()
