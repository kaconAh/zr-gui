# SPDX-License-Identifier: GPL-2.0-or-later
"""One QMP stream per child. A read batch is valid for one observation only."""
import collections
from contextlib import contextmanager
from contextvars import ContextVar
from dataclasses import dataclass
import json
from pathlib import Path
import socket
import threading
import time

# Nested AI operations cannot extend their caller's deadline or follow a restart.
_budget = ContextVar("qmp_budget", default=None)


def parse_xp(text: str, address: int, length: int) -> bytes:
    """HMP xp /Nwx prints one or more lines of little-endian 32-bit words."""
    out = bytearray()
    for line in text.splitlines():
        if not line.strip():
            continue
        label, words = line.split(":", 1)
        if int(label, 16) != address + len(out):
            raise ValueError(f"unexpected xp address: {label}")
        for word in words.split():
            out += int(word, 16).to_bytes(4, "little")
    if len(out) != length:
        raise ValueError(f"xp at {address:#x}: expected {length} bytes, got {len(out)}")
    return bytes(out)


@dataclass
class Observation:
    seq: int
    qom: dict
    memory: dict
    errors: dict
    started: float
    finished: float

    def word(self, address: int, n: int = 4) -> int:
        return int.from_bytes(self.memory[address, n], "little")


class QMPClient:
    """Serialize writes and match replies by id, including after a timeout."""

    CMD_TIMEOUT_S = 15.0
    # Keep one read batch moving even during a continuous drag.
    INPUT_BURST = 8

    def __init__(self, sock_path: Path):
        self.sock_path = sock_path
        self.sock: socket.socket | None = None
        self._gate = threading.RLock()
        self._cv = threading.Condition(self._gate)
        self._controls = threading.RLock()
        self._busy = self._closed = False
        self._negotiating = None
        self._timeout = None
        self._inputs, self._reads = collections.deque(), collections.deque()
        self._burst = 0
        self._buf = b""
        self._request_id = 0
        self._counts = dict(requests=0, commands=0, batches=0, merged=0, errors=0,
                            queue_timeouts=0, work_timeouts=0, queue_ms=0., work_ms=0.,
                            max_queue_ms=0., max_work_ms=0., inputs=0, input_queue_ms=0.,
                            priority_requests=0)
        self._samples = collections.deque(maxlen=512)

    @contextmanager
    def deadline(self, end: float | None):
        outer = self.operation_deadline()
        token = _budget.set((self, min(outer, end) if outer is not None and end is not None
                             else end if end is not None else outer))
        try:
            yield
        finally:
            _budget.reset(token)

    def operation_deadline(self):
        active = _budget.get()
        if active and active[0] is not self:
            raise RuntimeError("QMP generation changed during operation")
        return active[1] if active else None

    @contextmanager
    def controls(self):
        """Build MCU reports from the previous acknowledged contact state."""
        limit = self.operation_deadline()
        end = time.monotonic() + self.CMD_TIMEOUT_S
        if limit is not None:
            end = min(limit, end)
        if not self._controls.acquire(timeout=max(0., end-time.monotonic())):
            raise TimeoutError("MCU control queue timeout")
        try:
            if time.monotonic() >= end:
                raise TimeoutError("MCU control deadline expired")
            with self.deadline(end):
                yield
        finally:
            self._controls.release()

    def stats(self, *, distribution=False) -> dict:
        with self._cv:
            out = {k: round(v, 4) if isinstance(v, float) else v for k, v in self._counts.items()}
            out.update(queued=len(self._inputs) + len(self._reads), busy=self._busy)
            if distribution:
                samples = list(self._samples)
        if distribution:
            for index, name in enumerate(("queue", "work", "input_queue")):
                values = sorted(x[index % 2] for x in samples if index != 2 or x[2])
                if values:
                    out[name] = dict(n=len(values), **{
                        f"p{p}_ms": round(values[(p * len(values) - 1) // 100], 4)
                        for p in (50, 95, 99)})
        return out

    def connect(self, timeout_s: float = 15.0, alive=None) -> None:
        """Bound socket setup, the greeting and negotiation by one deadline."""
        end = time.monotonic() + timeout_s
        last_err = None
        while (left := end - time.monotonic()) > 0:
            if self._closed or (alive is not None and not alive()):
                raise RuntimeError(f"QEMU ended before QMP was ready: {last_err}")
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            try:
                s.settimeout(min(left, 30.0))
                s.connect(str(self.sock_path))
                with self._cv:
                    if self._closed:
                        s.close()
                        raise RuntimeError("QMP closed during connect")
                    self._negotiating = threading.current_thread()
                    self.sock = s
                self._buf = b""
                self._read_json(min(end, time.monotonic() + 30.0))
                s.settimeout(30.0)
                self.cmd("qmp_capabilities", deadline=end)
                s.settimeout(self.CMD_TIMEOUT_S)
                self._negotiating = None
                return
            except (OSError, EOFError, ValueError) as e:
                last_err = e
                self.sock = None
                self._negotiating = None
                s.close()  # A half-open connection prevents another QMP client.
                time.sleep(min(.1, max(0., end - time.monotonic())))
        raise RuntimeError(f"QMP connect timeout after {timeout_s:.0f} s ({self.sock_path}): {last_err}")

    def close(self) -> None:
        with self._cv:
            self._closed = True
            self._wake()
            if self.sock:
                try:
                    self.sock.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                self._cv.wait_for(lambda: not self._busy)
                if self.sock:
                    self.sock.close()
                    self.sock = None

    def _read_json(self, deadline: float) -> dict:
        sock = self.sock
        if not sock:
            raise EOFError("QMP closed")
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError("QMP response timeout")
            nl = self._buf.find(b"\n")
            if nl != -1:
                line, self._buf = self._buf[:nl], self._buf[nl + 1:]
                if line.strip():
                    return json.loads(line.decode("utf-8", "replace"))
                continue
            sock.settimeout(left)
            chunk = sock.recv(1 << 16)
            if not chunk:
                raise EOFError("QMP closed")
            self._buf += chunk

    def _next(self):
        if self._inputs and (not self._reads or self._burst < self.INPUT_BURST):
            return self._inputs[0]
        return self._reads[0] if self._reads else None

    def _first(self, ticket) -> bool:
        return not self._busy and self._next() is ticket

    def _wake(self):
        # All tickets share the gate, but only the caller that can proceed
        # needs a wakeup. A broadcast lets unrelated reads delay a key press.
        if self._closed:
            for ticket in (*self._inputs, *self._reads):
                ticket.notify()
            self._cv.notify_all()
        elif not self._busy and (ticket := self._next()) is not None:
            ticket.notify()

    def _account(self, queued, start, end, input_action, failure):
        q = (start - queued) * 1000
        w = (end - start) * 1000
        c = self._counts
        c["queue_ms"] += q
        c["work_ms"] += w
        c["max_queue_ms"] = max(q, c["max_queue_ms"])
        c["max_work_ms"] = max(w, c["max_work_ms"])
        if input_action:
            c["inputs"] += 1
            c["input_queue_ms"] += q
        if failure:
            c["errors"] += 1
            if failure in ("queue", "work"):
                c[f"{failure}_timeouts"] += 1
        self._samples.append((q, w, input_action))

    def _exchange(self, commands, *, urgent=False, deadline=None, merged=0):
        """One queue ticket, one send, one deadline. No retries on uncertain delivery."""
        queued = time.monotonic()
        outer = self.operation_deadline()
        # A timer or touch report can be needed to release a key promptly.
        # Count only actual controls in the user input latency distribution.
        input_action = (len(commands) == 1 and commands[0][0] == "qom-set"
                        and (commands[0][1] or {}).get("property") in (
                            "zr-mcu-key-input", "zr-mcu-rx", "zr-touch", "zr-lens-focus",
                            "zr-lens-focus-ring", "zr-lens-mf-switch", "zr-pdaf-target"))
        with self._cv:
            if not self.sock or self._closed:
                raise RuntimeError("QMP not connected")
            if self._negotiating is not None and self._negotiating is not threading.current_thread():
                raise RuntimeError("QMP is negotiating capabilities")
            # _read_json lowers the socket timeout between reads. Never inherit
            # that transient value from an unrelated command.
            timeout = self._timeout if self._busy else self.sock.gettimeout()
            end = queued + (timeout if timeout is not None else self.CMD_TIMEOUT_S)
            if deadline is not None:
                end = min(end, deadline)
            if outer is not None:
                end = min(end, outer)
            line = self._inputs if urgent else self._reads
            # The uncontended case is immediately dequeued under the gate.
            ticket = (threading.Condition(self._gate)
                      if self._busy or self._inputs or self._reads else self._cv)
            line.append(ticket)
            self._counts["requests"] += 1
            self._counts["priority_requests"] += int(urgent)
            try:
                while True:
                    if self._closed:
                        raise RuntimeError("QMP closed while queued")
                    now = time.monotonic()
                    if now >= end:
                        self._account(queued, now, now, input_action, "queue")
                        raise TimeoutError("QMP queue timeout before send")
                    if self._first(ticket):
                        break
                    ticket.wait(end - now)
            except BaseException:
                line.remove(ticket)
                self._wake()
                raise
            line.popleft()
            self._busy, self._timeout = True, timeout
            self._burst = self._burst + 1 if urgent and self._reads else 0
            self._counts["merged"] += merged
            self._counts["batches"] += int(len(commands) > 1)
            sock = self.sock
            self._counts["commands"] += len(commands)

        start = now
        failure = "error"
        submitted = False
        try:
            first = self._request_id + 1
            payload = []
            for name, args in commands:
                self._request_id += 1
                req = {"execute": name, "id": self._request_id}
                if args is not None:
                    req["arguments"] = args
                payload.append(json.dumps(req) + "\r\n")
            left = end - time.monotonic()
            if left <= 0:
                raise TimeoutError("QMP timeout before send")
            sock.settimeout(left)
            try:
                sock.sendall("".join(payload).encode())
                submitted = True
            except OSError:
                # A partially written JSON line cannot be followed safely by
                # another command. The rest of the session is unusable.
                with self._cv:
                    self._closed = True
                raise
            replies = {}
            while len(replies) < len(commands):
                msg = self._read_json(end)
                rid = msg.get("id")
                if "event" in msg or type(rid) is not int or rid < first or rid > self._request_id:
                    continue
                if "error" in msg:
                    err = msg["error"]
                    replies[rid] = RuntimeError(f"{err.get('class', 'Error')}: {err.get('desc', '')}")
                elif "return" in msg:
                    replies[rid] = msg["return"]
                else:
                    replies[rid] = RuntimeError("QMP reply without return or error")
            ordered = [replies[i] for i in range(first, self._request_id + 1)]
            failed = any(isinstance(v, Exception) for v in ordered)
            # The last JSON line can itself consume the remaining budget.
            if time.monotonic() >= end:
                raise TimeoutError("QMP response decode timeout")
            if not failed:
                failure = None
            return self._request_id, ordered, start, end
        except TimeoutError as exc:
            failure = "work"
            exc.submitted = submitted
            raise
        finally:
            with self._cv:
                try:
                    sock.settimeout(timeout)
                finally:
                    self._account(queued, start, time.monotonic(), input_action, failure)
                    self._busy = False
                    self._wake()

    def cmd(self, execute: str, arguments: dict | None = None, *, deadline=None):
        urgent = execute in ("qom-set", "stop", "cont", "quit") or (
            execute == "qom-get" and (arguments or {}).get("property") in ("zr-touch-state", "zr-timer-state"))
        _, replies, _, _ = self._exchange([(execute, arguments)], urgent=urgent, deadline=deadline)
        if isinstance(replies[0], Exception):
            raise replies[0]
        return replies[0]

    def read(self, props=(), ranges=(), *, deadline=None) -> Observation:
        """Pipeline read-only requests. Coalesce only validated work RAM, never MMIO."""
        unique = list(dict.fromkeys(props))
        spans = []
        for address, count in sorted(set(ranges)):
            if count <= 0 or address < 0xA00000000 or address + count > 0xA40000000:
                raise ValueError("outside guest work RAM")
            lo, hi = address & ~3, (address + count + 3) & ~3
            if spans and lo <= spans[-1][1] + 12 and hi - spans[-1][0] <= 4096:
                spans[-1][1] = max(spans[-1][1], hi)
            else:
                spans.append([lo, hi])
        commands = [("qom-get", {"path": "/machine", "property": p}) for p in unique]
        commands.extend(("human-monitor-command", {"command-line": f"xp /{(hi-lo)//4}wx {lo:#x}"})
                        for lo, hi in spans)
        if not commands or len(commands) > 64 or sum(hi-lo for lo, hi in spans) > 8192:
            raise ValueError("invalid QMP read batch size")
        seq, replies, start, end = self._exchange(
            commands, deadline=deadline, merged=len(props) + len(ranges) - len(commands))
        out = Observation(seq, {}, {}, {}, start, start)
        for prop, value in zip(unique, replies):
            if isinstance(value, Exception):
                out.errors[prop] = str(value)
                continue
            if isinstance(value, str) and value.lstrip().startswith(("{", "[")):
                try:
                    value = json.loads(value)
                except ValueError as exc:
                    out.errors[prop] = str(exc)
                    continue
            out.qom[prop] = value
        for (lo, hi), value in zip(spans, replies[len(unique):]):
            try:
                if isinstance(value, Exception):
                    raise value
                if not isinstance(value, str):
                    raise ValueError("missing xp output")
                data = parse_xp(value, lo, hi-lo)
            except (ValueError, RuntimeError, OverflowError) as exc:
                out.errors[f"xp {lo:#x}"] = str(exc)
                continue
            for addr, count in ranges:
                if lo <= addr and addr + count <= hi:
                    out.memory[addr, count] = data[addr-lo:addr-lo+count]
        # Decode nested QOM and HMP outside the stream gate. The transport
        # has already accounted for any QMP error in this same request.
        finished = time.monotonic()
        if finished >= end:
            with self._cv:
                self._counts["work_timeouts"] += 1
                if not any(isinstance(v, Exception) for v in replies):
                    self._counts["errors"] += 1
            exc = TimeoutError("QMP observation decode timeout")
            exc.submitted = True
            raise exc
        out.finished = finished
        return out
