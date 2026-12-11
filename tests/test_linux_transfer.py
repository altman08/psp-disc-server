"""Trace Linux file transfers, including fallback partway through a Range."""
import contextlib
import http.client
import os
from pathlib import Path
import select
import signal
import socket
import subprocess
import tempfile
import unittest


SERVER = Path(__file__).resolve().parents[1] / "src" / "serve_games"


class LinuxTransferTest(unittest.TestCase):
    def check_transfer(self, injections, expected_syscall):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            data = os.urandom(3 << 20)
            (root / "game.iso").write_bytes(data)
            trace = root / "syscalls"
            with socket.socket() as sock:
                sock.bind(("127.0.0.1", 0))
                port = sock.getsockname()[1]
            cmd = ["strace", "-o", str(trace), "-e", "trace=sendfile,splice,pread64"]
            for injection in injections:
                cmd.extend(["-e", "inject=" + injection])
            cmd.extend([str(SERVER), "--port", str(port), "--quiet", tmp])
            proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, start_new_session=True)
            try:
                ready, _, _ = select.select([proc.stdout], [], [], 5)
                self.assertTrue(ready)
                self.assertEqual(proc.stdout.readline(), ("Serving on port %d\n" % port).encode())
                with contextlib.closing(http.client.HTTPConnection("127.0.0.1", port, timeout=5)) as conn:
                    for start in (17, 12345):
                        conn.request("GET", "/game.iso", headers={"Range": "bytes=%d-" % start})
                        response = conn.getresponse()
                        self.assertEqual(response.status, 206)
                        self.assertEqual(response.read(), data[start:])
            finally:
                if proc.poll() is None:
                    os.killpg(proc.pid, signal.SIGTERM)
                proc.communicate(timeout=5)
            log = trace.read_text()
            self.assertRegex(log, r"(?m)^" + expected_syscall + r"\(.*\)\s+= [1-9]\d*$")
            for injection in injections:
                syscall = injection.split(":")[0]
                self.assertRegex(log, r"(?m)^" + syscall + r"\(.*INJECTED")

    def test_direct_sendfile(self):
        self.check_transfer([], "sendfile")

    def test_splice_after_partial_sendfile(self):
        # Fail after the server has already delivered part of the first Range.
        self.check_transfer(["sendfile:error=EINVAL:when=2"], "splice")

    def test_buffer_after_staging_in_pipe(self):
        # The second splice would drain the pipe. Resume from the socket offset.
        self.check_transfer(["sendfile:error=EINVAL", "splice:error=EINVAL:when=2"], "pread64")

    def test_pipe_survives_socket_backpressure(self):
        self.check_transfer(["sendfile:error=EINVAL", "splice:error=EAGAIN:when=2"], "splice")


if __name__ == "__main__":
    unittest.main(verbosity=2)
