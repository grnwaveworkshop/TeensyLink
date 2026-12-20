"""link.py com against a stand-in module on localhost: bytes both ways, a lost link taken up again,
and never from another program.

    py -m unittest tools/test_com.py      (from this repository's folder)

Linux and macOS: through a real pseudo-terminal. Windows: through pyserial's loop:// port, which
hands back what it is given, so no driver is needed here; a real virtual COM pair is not covered.
"""

import http.server
import json
import os
import socket
import sys
import threading
import time
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import link as tl  # noqa: E402

EVERY_BYTE = bytes(range(256))


class FakeModule:
    """Port 2323's behaviour (one client, a new one replaces the old) and /api/status's bridge part."""

    def __init__(self):
        self.client, self.got, self.accepted = None, b"", 0
        self.holder = None  # what /api/status says instead of the truth
        self.srv = socket.create_server(("127.0.0.1", 0))
        self.port = self.srv.getsockname()[1]
        mod = self

        class Status(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                holder = mod.holder if mod.holder is not None else ("127.0.0.1" if mod.client else "")
                body = json.dumps({"bridge": {"client": holder}}).encode()
                self.send_response(200)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *a):
                pass

        self.http = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Status)
        threading.Thread(target=self.http.serve_forever, daemon=True).start()
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while True:
            try:
                s, _ = self.srv.accept()
            except OSError:
                return
            self.drop()
            self.client = s
            self.accepted += 1
            threading.Thread(target=self._read, args=(s,), daemon=True).start()

    def _read(self, s):
        while True:
            try:
                data = s.recv(4096)
            except OSError:
                return
            if not data:
                if self.client is s:
                    self.client = None
                s.close()
                return
            self.got += data

    def drop(self):
        s, self.client = self.client, None
        if s:
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            s.close()

    def close(self):
        self.http.shutdown()
        self.http.server_close()
        self.srv.close()
        self.drop()


def until(cond, seconds=5.0):
    end = time.time() + seconds
    while time.time() < end:
        if cond():
            return True
        time.sleep(0.01)
    return False


class ComTests(unittest.TestCase):
    def setUp(self):
        self.mod = FakeModule()
        self.link = tl.Link("127.0.0.1")
        self.link.base = f"http://127.0.0.1:{self.mod.http.server_address[1]}"
        self.port = tl.PairPort("loop://") if os.name == "nt" else tl.PtyPort()
        self.said, self.stop = [], threading.Event()
        self.thread = threading.Thread(target=tl.serve_port, args=(self.link, self.port, self.stop), daemon=True,
                                       kwargs={"say": self.said.append, "retry_s": 0.1, "port_number": self.mod.port})
        self.thread.start()
        self.assertTrue(until(lambda: self.mod.client))

    def tearDown(self):
        self.stop.set()
        self.thread.join(3)
        self.assertFalse(self.thread.is_alive())
        self.port.close()
        self.mod.close()

    def test_every_byte_value_both_ways(self):
        if os.name == "nt":  # out of the module, into the port, looped back to the module
            self.mod.client.sendall(EVERY_BYTE)
        else:
            app = os.open(self.port.name, os.O_RDWR | os.O_NOCTTY)
            os.write(app, EVERY_BYTE)
            self.mod.client.sendall(EVERY_BYTE)
            back = b""
            while len(back) < 256:
                back += os.read(app, 256)
            os.close(app)
            self.assertEqual(back, EVERY_BYTE)
        self.assertTrue(until(lambda: len(self.mod.got) >= 256))
        self.assertEqual(self.mod.got, EVERY_BYTE)

    def test_a_lost_link_comes_back(self):
        self.mod.drop()
        self.assertTrue(until(lambda: self.mod.accepted == 2 and self.mod.client))
        self.assertTrue(any("link lost" in m for m in self.said))

    def test_it_does_not_take_the_link_from_another_program(self):
        self.mod.holder = "192.0.2.7"
        self.mod.drop()
        self.assertTrue(until(lambda: any("192.0.2.7" in m for m in self.said)))
        time.sleep(0.5)
        self.assertEqual(self.mod.accepted, 1)
        self.assertEqual(sum("192.0.2.7" in m for m in self.said), 1)  # said once, not every try
        self.mod.holder = None  # it left
        self.assertTrue(until(lambda: self.mod.accepted == 2))

    @unittest.skipIf(os.name == "nt", "loop:// always has a reader")
    def test_output_nobody_reads_does_not_stop_the_link(self):
        self.mod.client.sendall(b"x" * 300000)
        app = os.open(self.port.name, os.O_RDWR | os.O_NOCTTY)
        os.write(app, b"<KP>")
        self.assertTrue(until(lambda: self.mod.got == b"<KP>"))
        os.close(app)


if __name__ == "__main__":
    unittest.main()
