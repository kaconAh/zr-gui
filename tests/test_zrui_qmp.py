# SPDX-License-Identifier: GPL-2.0-or-later
"""Persistent QMP reply correlation, using only a local socket pair."""
import json
from pathlib import Path
import socket
import sys
import unittest

if sys.version_info < (3, 10):
    raise unittest.SkipTest("zrui requires Python 3.10 or later")

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "zrui"))
import server  # noqa: E402


class QMPReplyTest(unittest.TestCase):
    def setUp(self):
        self.client = server.QMPClient(Path("unused"))
        self.client.sock, self.peer = socket.socketpair()
        self.client.sock.settimeout(0.05)
        self.peer.settimeout(1)
        self.requests = self.peer.makefile("rb")
        self.addCleanup(self.client.close)
        self.addCleanup(self.peer.close)
        self.addCleanup(self.requests.close)

    def send(self, *messages):
        self.peer.sendall(b"".join(json.dumps(m).encode() + b"\r\n" for m in messages))

    def test_delayed_reply_after_timeout(self):
        # Release the stale response only after the timeout, without a sleep.
        with self.assertRaises(socket.timeout):
            self.client.cmd("qom-get", {"property": "first"})
        stale = json.loads(self.requests.readline())
        self.send({"return": "old data", "id": stale.get("id")},
                  {"event": "STOP"},
                  {"return": "uncorrelated"},
                  {"return": "new data", "id": 2})
        self.assertEqual(self.client.cmd("qom-get", {"property": "second"}), "new data")
        self.assertEqual(stale["id"], 1)
        self.assertEqual(json.loads(self.requests.readline()),
                         {"execute": "qom-get", "arguments": {"property": "second"}, "id": 2})
        self.assertEqual(self.client.sock.gettimeout(), 0.05)

    def test_fragmented_late_error_then_matching_error(self):
        self.peer.sendall(b'{"id":1,"error":')
        with self.assertRaises(socket.timeout):
            self.client.cmd("first")
        self.peer.sendall(b'{"desc":"stale"}}\r\n')
        self.send({"id": 2, "error": {"class": "GenericError", "desc": "actual"}})
        with self.assertRaisesRegex(RuntimeError, "GenericError: actual"):
            self.client.cmd("second")
        self.send({"id": 3, "return": {}})
        self.assertEqual(self.client.cmd("third"), {})
        self.assertEqual([json.loads(self.requests.readline())["id"] for _ in range(3)],
                         [1, 2, 3])

    def test_unmatched_only_still_times_out(self):
        self.send({"id": 99, "return": "wrong"}, {"event": "RESUME"})
        with self.assertRaises(socket.timeout):
            self.client.cmd("query-status")


if __name__ == "__main__":
    unittest.main()
