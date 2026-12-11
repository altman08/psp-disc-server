"""Black-box CLI and HTTP tests. Set SERVE_GAMES to test a compiled executable."""
import concurrent.futures
import contextlib
import http.client
import json
import locale
import os
from pathlib import Path
import select
import signal
import socket
import subprocess
import sys
import tempfile
import unittest
from urllib.parse import quote


ROOT = Path(__file__).resolve().parents[1]
COMMAND = ([os.path.abspath(os.environ["SERVE_GAMES"])] if "SERVE_GAMES" in os.environ
           else [sys.executable, str(ROOT / "serve_games.py")])
DATA = bytes(range(251)) * 6000
GAME = "最终幻想 #1+%.iso"
GAME_URL = "/" + quote(GAME)


class ServeGamesTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.first = self.root / "first library"
        self.second = self.root / "second"
        self.first.mkdir()
        self.second.mkdir()
        (self.first / GAME).write_bytes(DATA)
        (self.first / "repeat.cso").write_bytes(b"first")
        (self.second / "repeat.cso").write_bytes(b"second")
        (self.second / "empty.iso").touch()
        (self.first / ".hidden").touch()
        (self.first / "nested").mkdir()
        (self.first / "nested" / "sub.iso").touch()
        (self.first / "same").mkdir()
        (self.second / "same").write_bytes(b"regular")
        self.env = dict(os.environ, HOME=str(self.root))
        # Capture exact adb argv without an Android device or a shell on the server side.
        adb = self.root / "adb"
        adb.write_text("#!" + sys.executable + "\n"
                       "import json, os, sys\n"
                       "with open(os.environ['ADB_LOG'], 'a') as log:\n"
                       "    print(json.dumps(sys.argv[1:]), file=log)\n"
                       "sys.exit(int(sys.argv[2] == 'offline'))\n")
        adb.chmod(0o755)
        self.adb_log = self.root / "adb.log"
        self.env.update(PATH=str(self.root) + os.pathsep + self.env["PATH"],
                        ADB_LOG=str(self.adb_log))
        with socket.socket() as reserved:
            reserved.bind(("127.0.0.1", 0))
            self.port = reserved.getsockname()[1]

    def run_cli(self, *args):
        return subprocess.run(COMMAND + list(map(str, args)), cwd=str(self.root),
                              env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              timeout=5)

    @contextlib.contextmanager
    def server(self, *args):
        if not args:
            args = ("--quiet", "--port", str(self.port), self.first, self.second)
        proc = subprocess.Popen(COMMAND + list(map(str, args)), cwd=str(self.root),
                                env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            ready, _, _ = select.select([proc.stdout], [], [], 5)
            self.assertTrue(ready, "startup timed out")
            banner = proc.stdout.readline()
            if not banner:
                self.fail("server failed to start: " + proc.stderr.read().decode())
            self.assertEqual(banner, ("Serving on port %d\n" % self.port).encode())
            yield
        finally:
            if proc.poll() is None:
                proc.send_signal(signal.SIGINT)
            try:
                _, self.logs = proc.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.communicate()
                raise
        self.assertEqual(proc.returncode, 0, self.logs)

    def request(self, method, path, headers=None, conn=None, host="127.0.0.1"):
        own = conn is None
        if own:
            conn = http.client.HTTPConnection(host, self.port, timeout=5)
        try:
            conn.request(method, path, headers=headers or {})
            res = conn.getresponse()
            return res.status, res.headers, res.read()
        finally:
            if own:
                conn.close()

    def test_cli_help_and_invalid_arguments(self):
        for option in ("-h", "--help"):
            result = self.run_cli(option)
            self.assertEqual(result.returncode, 0)
            for token in (b"dirs", b"--port", b"--adb", b"--quiet"):
                self.assertIn(token, result.stdout)
        for args in ((), ("--quiet",), ("--unknown", self.first), (self.first, "--adb"),
                     (self.first, "--port"), ("--port=x", self.first),
                     ("--port", "65536", self.first), ("--port", "-1", self.first),
                     (self.first, "--quiet", self.second)):
            with self.subTest(args=args):
                res = self.run_cli(*args)
                self.assertNotEqual(res.returncode, 0)
                self.assertTrue(res.stderr)
        res = self.run_cli("--adb", "device", self.first, "missing")
        self.assertIn(b"Not a directory: missing", res.stderr)
        self.assertNotEqual(res.returncode, 0)
        self.assertFalse(self.adb_log.exists())
        self.assertNotEqual(self.run_cli(self.first / GAME).returncode, 0)

    def test_default_port_and_request_log(self):
        self.port = 8123
        with self.server(self.first):
            self.assertEqual(self.request("GET", "/repeat.cso")[2], b"first")
            if sys.platform.startswith("linux"):
                self.assertEqual(self.request("HEAD", "/repeat.cso", host="127.0.0.2")[0], 200)
        self.assertIn(b"GET /repeat.cso", self.logs)

    def test_short_options_tilde_and_end_of_options(self):
        dash_dir = self.root / "--games"
        dash_dir.mkdir()
        (dash_dir / "only.iso").write_bytes(b"dash")
        with self.server("--qui", "--po=" + str(self.port), "--", "~/first library", "--games"):
            self.assertEqual(self.request("GET", "/repeat.cso")[2], b"first")
            self.assertEqual(self.request("GET", "/only.iso")[2], b"dash")
        self.assertEqual(self.logs, b"")

    def test_adb_forwarding_and_binding(self):
        serial = "device with spaces;$"
        with self.server(self.first, self.second, "--adb", serial, "--adb=usb",
                         "--port=" + str(self.port)):
            self.assertEqual(self.request("HEAD", GAME_URL)[0], 200)
            if sys.platform.startswith("linux"):
                with self.assertRaises(OSError):
                    self.request("HEAD", GAME_URL, host="127.0.0.2")
        endpoint = "tcp:%d" % self.port
        self.assertEqual([json.loads(line) for line in self.adb_log.read_text().splitlines()],
                         [["-s", dev, "reverse", endpoint, endpoint] for dev in (serial, "usb")])

    def test_adb_failure_aborts_startup(self):
        res = self.run_cli("--adb", "offline", "--adb", "unused", self.first)
        self.assertNotEqual(res.returncode, 0)
        self.assertNotIn(b"Serving on port", res.stdout)
        self.assertEqual(json.loads(self.adb_log.read_text()),
                         ["-s", "offline", "reverse", "tcp:8123", "tcp:8123"])
        self.env["PATH"] = str(self.first)
        self.assertNotEqual(self.run_cli("--adb", "missing", self.first).returncode, 0)

    def test_occupied_port(self):
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", self.port))
            listener.listen(1)
            res = self.run_cli("--port", self.port, self.first)
        self.assertNotEqual(res.returncode, 0)
        self.assertNotIn(b"Serving on port", res.stdout)

    def test_listing_and_file_lookup(self):
        (self.second / "linked.iso").symlink_to(self.first / GAME)
        (self.second / "broken.iso").symlink_to(self.root / "missing")
        os.mkfifo(str(self.second / "pipe"))
        names = [GAME, "repeat.cso", "empty.iso", ".hidden", "same", "linked.iso"]
        listing = "".join(quote(n) + "\n" for n in sorted(names)).encode()
        with self.server():
            for method in ("GET", "HEAD"):
                code, hdr, body = self.request(method, "/?library=1")
                self.assertEqual(code, 200)
                self.assertEqual(hdr["Content-Length"], str(len(listing)))
                self.assertEqual(hdr["Content-Type"], "text/plain; charset=utf-8")
                self.assertEqual(body, listing if method == "GET" else b"")
            for path, expected in [(GAME_URL + "?q=1", DATA), ("/linked.iso", DATA),
                                   ("/same", b"regular"), ("/repeat.cso", b"first")]:
                code, hdr, body = self.request("GET", path)
                self.assertEqual((code, body), (200, expected))
                self.assertEqual(hdr["Content-Type"], "application/octet-stream")
            (self.first / "repeat.cso").unlink()
            self.assertEqual(self.request("GET", "/repeat.cso")[2], b"second")
            (self.second / "new game.zso").touch()
            self.assertIn(b"new%20game.zso\n", self.request("GET", "/")[2])

    def test_flat_paths_and_methods(self):
        with self.server():
            for path in ("/missing", "/nested", "/nested/sub.iso", "/nested%2Fsub.iso",
                         "/nested%5Csub.iso", "/.", "/%2e%2e", "/pipe", "/repeat.cso/"):
                with self.subTest(path=path):
                    self.assertEqual(self.request("GET", path)[0], 404)
                    status, _, body = self.request("HEAD", path)
                    self.assertEqual((status, body), (404, b""))
            self.assertEqual(self.request("POST", GAME_URL)[0], 501)

    def check_range(self, value, start, end, method="GET", conn=None, close=False):
        headers = {"Range": value}
        if close:
            headers["Connection"] = "close"
        code, hdr, body = self.request(method, GAME_URL, headers, conn)
        self.assertEqual(code, 206)
        self.assertEqual(hdr["Content-Range"], "bytes %d-%d/%d" % (start, end, len(DATA)))
        self.assertEqual(hdr["Content-Length"], str(end - start + 1))
        self.assertEqual(hdr["Accept-Ranges"], "bytes")
        self.assertEqual(hdr["Content-Type"], "application/octet-stream")
        self.assertEqual(body, DATA[start:end + 1] if method == "GET" else b"")

    def test_ppsspp_read_at_and_reuse(self):
        # Core/FileLoaders/HTTPFileLoader.cpp: HEAD, then inclusive ReadAt ranges.
        # UI/RemoteISOScreen.cpp: the client discovers URLs from the newline listing.
        with self.server():
            self.assertIn(GAME_URL[1:].encode(), self.request("GET", "/")[2].splitlines())
            with contextlib.closing(http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)) as conn:
                code, hdr, body = self.request("HEAD", GAME_URL, conn=conn)
                self.assertEqual((code, body, hdr["Content-Length"], hdr["Accept-Ranges"]),
                                 (200, b"", str(len(DATA)), "bytes"))
                sock = conn.sock
                self.assertIsNotNone(sock)
                for start, end in [(0, 0), (65536, 131071), (4096, 8191),
                                   (12, 1200012), (len(DATA) - 1, len(DATA) - 1)]:
                    field = "bytes=%d-%d" % (start, end)
                    self.check_range(field, start, end, close=True)
                    self.check_range(field, start, end, conn=conn)
                    self.assertIs(conn.sock, sock)

    def test_range_forms_and_errors(self):
        last = len(DATA) - 1
        with self.server():
            for value, start, end in [("bytes=20-", 20, last), ("bytes=-7", last - 6, last),
                                      ("bytes=-999999999", 0, last), ("bytes=4-999999999", 4, last),
                                      ("bytes=2-7,13-18", 2, 7)]:
                with self.subTest(range=value):
                    self.check_range(value, start, end)
                    self.check_range(value, start, end, method="HEAD")
            for path, size, value in [(GAME_URL, len(DATA), v) for v in
                                      ("bytes=12-2", "bytes=%d-" % len(DATA), "bytes=-0",
                                       "bytes=bad", "bytes=2-bad", "bytes=-")] + [
                                          ("/empty.iso", 0, "bytes=0-")]:
                for method in ("GET", "HEAD"):
                    code, hdr, body = self.request(method, path, {"Range": value})
                    self.assertEqual((code, hdr["Content-Range"], hdr["Content-Length"], body),
                                     (416, "bytes */%d" % size, "0", b""))
            self.assertEqual(self.request("GET", GAME_URL, {"Range": "items=1-2"})[2], DATA)
            with contextlib.closing(http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)) as conn:
                code, hdr, body = self.request("GET", "/empty.iso", conn=conn)
                self.assertEqual((code, hdr["Content-Length"], body), (200, "0", b""))
                sock = conn.sock
                self.check_range("bytes=0-0", 0, 0, conn=conn)
                self.assertIs(conn.sock, sock)

    def test_large_file_offsets(self):
        offset = (1 << 32) + 9
        with (self.second / "large.iso").open("wb") as f:
            f.seek(offset)
            f.write(b"tail")
        with self.server():
            self.assertEqual(self.request("HEAD", "/large.iso")[1]["Content-Length"], str(offset + 4))
            code, hdr, body = self.request("GET", "/large.iso", {"Range": "bytes=%d-" % offset})
            self.assertEqual((code, hdr["Content-Range"], body),
                             (206, "bytes %d-%d/%d" % (offset, offset + 3, offset + 4), b"tail"))

    def test_independent_concurrent_reads(self):
        def read(i):
            start = i * 32768
            self.check_range("bytes=%d-%d" % (start, start + 65535), start, start + 65535)
        with self.server(), concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            list(pool.map(read, range(12)))

    def test_empty_directory(self):
        empty = self.root / "empty"
        empty.mkdir()
        with self.server("--port", self.port, empty):
            code, hdr, body = self.request("GET", "/")
            self.assertEqual((code, hdr["Content-Length"], body), (200, "0", b""))


if __name__ == "__main__":
    # Older Python uses the startup locale for filesystem names. The fixture
    # deliberately includes a Unicode title, including on minimal CI images.
    if sys.getfilesystemencoding() == "ascii":
        for candidate in ("C.UTF-8", "en_US.UTF-8"):
            try:
                locale.setlocale(locale.LC_CTYPE, candidate)
            except locale.Error:
                continue
            os.execve(sys.executable, [sys.executable] + sys.argv,
                      dict(os.environ, LC_ALL=candidate))
        sys.exit("These tests require a UTF-8 locale.")
    unittest.main(verbosity=2)
