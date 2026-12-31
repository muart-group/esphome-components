"""Record Mitsubishi thermostat traffic and fan transitions via the read-only ESPHome API."""

import argparse
import asyncio
import json
import logging
import math
import os
import re
import signal
import time
from base64 import b64decode
from collections import Counter, deque
from dataclasses import dataclass, field
from datetime import UTC, datetime
from pathlib import Path
from typing import TextIO

import aioesphomeapi as api
import yaml

LOGGER = logging.getLogger(__name__)

BEFORE = 10 * 60
AFTER = 5 * 60
RETRY_BEFORE = 30
RETRY_AFTER = 10
INTERVAL = 5 * 60
Observation = bytes | api.ClimateState | str


@dataclass(frozen=True)
class Node:
    name: str
    key: str = field(repr=False)
    host: str | None = None
    port: int = 6053
    trace_retries: bool = False
    trace_sets: bool = False


def load_nodes(path: Path) -> list[Node]:
    try:
        entries = yaml.safe_load(path.read_text(encoding="utf-8"))
    except (yaml.YAMLError, UnicodeError):
        # YAML errors may include lines containing encryption keys.
        raise ValueError("Cannot parse node YAML") from None
    if not isinstance(entries, list) or not entries:
        raise ValueError("Expected a nonempty list of nodes")
    nodes = []
    names = set()
    for index, entry in enumerate(entries, 1):
        try:
            node = Node(**entry)
        except TypeError:
            raise ValueError(f"Node {index}: expected name, key and optional host, port, trace_retries, trace_sets") from None
        if not isinstance(node.name, str) or not re.fullmatch(r"[a-z0-9][a-z0-9_-]*", node.name):
            raise ValueError(f"Node {index}: invalid ESPHome name")
        if node.name in names:
            raise ValueError(f"Node {index}: repeated name")
        names.add(node.name)
        if node.host is not None and (not isinstance(node.host, str) or not node.host.strip()):
            raise ValueError(f"Node {index}: expected host name or address")
        if type(node.port) is not int or not 1 <= node.port <= 65535:
            raise ValueError(f"Node {index}: invalid port")
        if type(node.trace_retries) is not bool or type(node.trace_sets) is not bool:
            raise ValueError(f"Node {index}: trace options must be booleans")
        try:
            if not isinstance(node.key, str) or len(b64decode(node.key, validate=True)) != 32:
                raise ValueError
        except ValueError:
            raise ValueError(f"Node {index}: expected a base64-encoded 32-byte API key") from None
        nodes.append(node)
    return nodes


FANS = {"00": "AUTO", "01": "QUIET", "02": "LOW", "03": "MEDIUM", "05": "HIGH", "06": "VERY HIGH"}
SETTINGS = re.compile(
    r"\[mitsubishi_itp\.(?:(?:heatpump|system):\d+\]: Received|thermostat:\d+\]: Sending to thermostat)"
    r" Settings Response:"
)
FRAME = re.compile(r"\[(FC(?:\.[0-9A-F]{2}){4})\]([0-9A-F]{2}(?:\.[0-9A-F]{2})*) ([0-9A-F]{2})\b")
TIMING = re.compile(
    r"ahead=(\d+) wall_rx=(\d+) enqueue=(\d+) head_tx=(\d+) resume=\d+ wall_tx=(\d+) done=\d+ reply=([01])\b"
    r"(?: sent=([01])\b)?"
)
WALL_CACHE = re.compile(r"42/([0-9A-F]{2}) wall_rx=(\d+) wall_tx=(\d+)\b")
POLL_ERRORS = {
    "Settings Packet not received!": "02",
    "Current Temperature Packet not received!": "03",
    "Error Info Packet not received!": "04",
    "Status Packet not received!": "06",
    "Runstate Packet not received!": "09",
    "Zone info packet not received (may not be supported).": "15",
}


def frame(line: str) -> bytes | None:
    if match := FRAME.search(line):
        packet = bytes.fromhex(" ".join(match.groups()).replace(".", " "))
        if len(packet) == 6 + packet[4] and sum(packet) % 256 == 0xFC:
            return packet
    return None


def distribution(values: list[int]):
    if not values:
        return None
    values.sort()
    n = len(values)
    return {"n": n, "median": (values[(n - 1) // 2] + values[n // 2]) / 2,
            "p95": values[math.ceil(0.95 * n) - 1], "max": values[-1]}


class _Requests:
    def __init__(self):
        self.previous: bytes | None = None
        self.previous_at = 0.0
        self.streak = 0

    def reset_counts(self):
        # Streaks span UTC buckets; charge a repeat to the bucket it arrived in.
        self.counts = {"requests": 0, "repeats": 0, "repeated_groups": 0, "fourth_attempts": 0}

    def record(self, packet: bytes, now: float):
        self.counts["requests"] += 1
        if packet == self.previous and now - self.previous_at < 1:
            self.streak += 1
            self.counts["repeats"] += 1
            self.counts["repeated_groups"] += self.streak == 2
            self.counts["fourth_attempts"] += self.streak == 4
        else:
            self.streak = 1
        self.previous, self.previous_at = packet, now


class Stats:
    def __init__(self, node: str, output: Path, start: float):
        self.node = node
        self.output = output
        self.connected_since: float | None = None
        self.utc_offset: float | None = None
        self.fans: dict[str, str] = {}
        self.wall = _Requests()
        self.gets = _Requests()
        self.warned = False
        self._reset(start)

    def _reset(self, start: float):
        self.start = start
        self.end = (int(start) // INTERVAL + 1) * INTERVAL
        self.latest = start
        self.has_events = False
        self.online = 0.0
        self.disconnects = 0
        self.wall.reset_counts()
        self.gets.reset_counts()
        self.timeouts = self.cache_hits = 0
        self.polls: Counter[str] = Counter()
        self.failed_polls: Counter[str] = Counter()
        self.fan_writes: Counter[str] = Counter()
        self.changes: list[dict[str, str]] = []
        self.instrumented = False
        self.ahead = self.skipped_replies = 0
        self.wall_cache_hits: Counter[str] = Counter()
        self.cached_ms: list[int] = []
        self.forwarded_ms: list[int] = []
        self.queue: list[int] = []

    def connection(self, connected: bool, now: float):
        self.connected_since = now if connected else None
        self.disconnects += not connected
        self.break_streaks()
        self.warned = False

    def break_streaks(self):
        self.wall.previous = self.gets.previous = None

    def request(self, packet: bytes, now: float) -> int | None:
        """Count a wall request and return the command if this GET is a repeat."""
        self.wall.record(packet, now)
        # MITP can intercept temperature SETs. Compare consecutive GETs
        # independently of those intervening messages on both firmware paths.
        if packet[1] == 0x42:
            self.gets.record(packet, now)
            if self.gets.streak > 1:
                return packet[5]
        elif packet[1] == 0x41 and packet[5] == 1 and packet[4] >= 7 and packet[6] & 8:
            self.fan_writes[f"{packet[11]:02X}"] += 1
        return None

    def observe(self, line: str, now: float) -> int | None:
        if "[mitsubishi_itp.thermostat:" in line:
            if "]: No response to thermostat packet" in line:
                self.timeouts += 1
                self.warned = True
            elif "]: Skipping thermostat reply " in line:
                self.instrumented = True
                self.skipped_replies += 1
            elif "]: Receiving from thermostat " in line:
                self.warned = False
                packet = frame(line)
                if not packet:
                    self.break_streaks()
                    return None
                return self.request(packet, now)
        elif "[mitsubishi_itp.heatpump:" in line:
            message = line.partition("]: ")[2]
            if message.startswith("Received ") and "[FC.62." in message:
                if packet := frame(message):
                    self.polls[f"{packet[5]:02X}"] += 1
            elif message.startswith("Cache hit "):
                self.cache_hits += 1
            elif message in POLL_ERRORS:
                self.failed_polls[POLL_ERRORS[message]] += 1
            elif message.startswith("RunState Packet not received"):
                self.failed_polls["09"] += 1
        elif "[mitp.cache:" in line and (match := WALL_CACHE.search(line)):
            self.instrumented = True
            self.wall_cache_hits[match[1]] += 1
            self.cached_ms.append((int(match[3]) - int(match[2])) % 2**32)
        elif "[mitp.timing:" in line and (match := TIMING.search(line)):
            self.instrumented = True
            # Earlier firmware only reported whether the head replied.
            ahead, rx, enqueue, tx, wall_tx, reply, sent = map(int, match.groups("1"))
            # A missing reply doesn't invalidate the preceding indoor UART write.
            self.ahead += ahead > 0
            self.queue.append((tx - enqueue) % 2**32)
            if reply and sent:
                self.forwarded_ms.append((wall_tx - rx) % 2**32)
            elif not reply and not self.warned:  # Same failure as the preceding thermostat warning.
                self.timeouts += 1
            self.warned = False
        return None

    def _accrue(self, now: float):
        if self.connected_since is not None and now > self.connected_since:
            self.online += now - self.connected_since
            self.connected_since = now

    def advance(self, now: float, at: float):
        # A clock correction can put us back in an earlier UTC bucket. Close
        # the old one on its original clock before recording the new sample.
        if at < self.start:
            if self.utc_offset is not None:
                self._accrue(now)
                self.flush(min(self.end, now + self.utc_offset))
            self._reset(at)
        self.utc_offset = at - now
        while at >= self.end:
            self._accrue(now - (at - self.end))
            self.flush(self.end)
            self._reset(self.end)
        self._accrue(now)
        self.latest = max(self.latest, at)

    def flush(self, end: float):
        end = max(end, self.latest)
        if end == self.start and not self.has_events:
            return
        start = datetime.fromtimestamp(self.start, UTC)
        row = {
            "node": self.node, "start": start.isoformat(timespec="milliseconds"),
            "end": datetime.fromtimestamp(end, UTC).isoformat(timespec="milliseconds"),
            "connected_s": round(self.online, 3), "disconnects": self.disconnects,
            **self.wall.counts, "gets": self.gets.counts, "timeouts": self.timeouts,
            "polls": self.polls, "failed_polls": self.failed_polls, "cache_hits": self.cache_hits,
            "timing": {
                "response_ms": distribution(self.forwarded_ms + self.cached_ms),
                "wall_cache_hits": self.wall_cache_hits, "cached_ms": distribution(self.cached_ms),
                "forwarded_ms": distribution(self.forwarded_ms), "queue_ms": distribution(self.queue),
                "ahead": self.ahead, "skipped_replies": self.skipped_replies,
            } if self.instrumented else None,
            "fan_writes": self.fan_writes, "fans": self.fans, "fan_changes": self.changes,
        }
        with (self.output / f"stats-{start:%Y-%m-%d}.jsonl").open("a", encoding="utf-8") as stream:
            stream.write(json.dumps(row, separators=(",", ":")) + "\n")


class Recorder:
    def __init__(self, node: str, output: Path, *, trace_retries: bool = False, trace_sets: bool = False, start: float | None = None):
        self.node = node
        self.output = output
        self.stats = Stats(node, output, time.time() if start is None else start)
        self.history: deque[tuple[float, str]] = deque()
        self.last: dict[str, tuple[str, str]] = {}
        self.trace_retries = trace_retries
        self.trace_sets = trace_sets
        # Each trace type shares history but has its own deadline.
        self._captures: dict[Path, tuple[TextIO, float]] = {}
        self.until: float | None = None

    def _update_deadline(self):
        self.until = min((end for _, end in self._captures.values()), default=None)

    def _capture(self, directory: Path, now: float, when: datetime, *, before: int, after: int) -> TextIO:
        if directory in self._captures:
            stream, _ = self._captures[directory]
        else:
            directory.mkdir(exist_ok=True)
            path = directory / f"{self.node}-{when:%Y%m%dT%H%M%S.%f%z}.log"
            stream = path.open("x", encoding="utf-8", buffering=1)
            stream.writelines(line for t, line in self.history if t >= now - before)
            LOGGER.info("%s: capturing to %s", self.node, path)
        self._captures[directory] = stream, now + after
        self._update_deadline()
        return stream

    def close(self, now: float = math.inf):
        for directory, (stream, end) in tuple(self._captures.items()):
            if now >= end:
                stream.close()
                LOGGER.info("%s: closed %s", self.node, stream.name)
                del self._captures[directory]
        self._update_deadline()

    def _line(self, now: float, stamp: str, text: str):
        line = f"{stamp} {text}\n"
        self.history.append((now, line))
        for stream, _ in self._captures.values():
            stream.write(line)

    def tick(self, now: float, at: float):
        if self.until is not None and now >= self.until:
            self.close(now)
        while self.history and self.history[0][0] < now - BEFORE:
            self.history.popleft()
        self.stats.advance(now, at)

    def finish(self, pending: asyncio.Queue[tuple[Observation, float, float]], now: float, at: float):
        # Cancellation can interrupt Queue.get after a callback has already queued a packet.
        while not pending.empty():
            self.record(*pending.get_nowait())
        self.tick(now, at)
        self.close()
        self.stats.flush(at)

    def record(self, event: Observation, now: float, at: float | None = None):
        """Monotonic seconds for elapsed times, host wall time for aligned buckets."""
        if at is None:
            at = time.time()
        self.tick(now, at)
        self.stats.has_events = True
        when = datetime.fromtimestamp(at).astimezone()
        stamp = when.isoformat(timespec="milliseconds")
        if isinstance(event, str):
            self.stats.connection(event == "connected", now)
            self._line(now, stamp, f"# {event}")
            LOGGER.info("%s: %s", self.node, event)
            return
        if isinstance(event, bytes):
            text = event.decode("utf-8", "backslashreplace")
            for line in api.parse_log_message(text, "", strip_ansi_escapes=True):
                self._line(now, stamp, line)
                command = self.stats.observe(line, now)
                if self.trace_retries and command is not None:
                    stream = self._capture(self.output / "retries", now, when, before=RETRY_BEFORE, after=RETRY_AFTER)
                    stream.write(f"{stamp} # GET RETRY 42/{command:02X} attempt={self.stats.gets.streak}\n")
                if self.trace_sets and "[mitp.set:" in line:
                    self._capture(self.output / "sets", now, when, before=10, after=15)
                # Only fresh GET 02 responses reflect the selected fan (payload byte 6).
                # Ignore cache hits, commands and the actual speed reported in RunState.
                if SETTINGS.search(line):
                    packet = frame(line)
                    if packet and packet.startswith(b"\xfc\x62\x01\x30\x10\x02"):
                        self._fan("heatpump", FANS.get(f"{packet[11]:02X}"), now, when, stamp)
        elif not event.missing_state:
            fan = event.custom_fan_mode.upper() or (event.fan_mode.name if event.fan_mode is not None else None)
            self._fan(f"climate[{event.device_id}:{event.key}]", fan, now, when, stamp)

    def _fan(self, source: str, fan: str | None, now: float, when: datetime, stamp: str):
        # A UI-only change and a protocol change are independent evidence.
        # Keep each last observation across gaps, never infer a transition on first sight.
        if fan not in FANS.values():
            return
        previous = self.last.get(source)
        self.last[source] = fan, stamp
        if previous and previous[0] == fan:
            return
        self.stats.fans[source] = fan
        if previous:
            self.stats.changes.append({"at": stamp, "source": source, "from": previous[0], "to": fan})
        trigger = previous is not None and fan == "AUTO"
        change = f"{previous[0]} -> {fan} (previous sample {previous[1]})" if previous else fan
        note = f"{'TRIGGER ' if trigger else ''}{source}: {change}"
        self._line(now, stamp, f"# {note}")
        LOGGER.info("%s: %s", self.node, note)
        if trigger:
            self._capture(self.output, now, when, before=BEFORE, after=AFTER)


async def monitor(node: Node, output: Path):
    client = api.APIClient(node.host or f"{node.name}.local", node.port, expected_name=node.name,
                           noise_psk=node.key, client_info="Mitsubishi thermostat recorder", provide_time=False)
    recorder = Recorder(node.name, output, trace_retries=node.trace_retries, trace_sets=node.trace_sets)
    events: asyncio.Queue[tuple[Observation, float, float]] = asyncio.Queue()
    loop = asyncio.get_running_loop()
    accepting = True

    def receive(event: Observation):
        if accepting:
            events.put_nowait((event, loop.time(), time.time()))

    def on_state(state):
        if isinstance(state, api.ClimateState):
            receive(state)

    async def connected():
        try:
            client.subscribe_logs(lambda msg: receive(msg.message),
                                  log_level=api.LogLevel.LOG_LEVEL_VERBOSE, dump_config=False)
            client.subscribe_states(on_state)
            receive("connected")
        except api.APIConnectionError:
            await client.disconnect()

    async def disconnected(expected):
        receive("disconnected; retrying")

    reconnect = api.ReconnectLogic(client=client, on_connect=connected, on_disconnect=disconnected)
    await reconnect.start()
    try:
        while True:
            # An offline room still gets a coverage record and a capture deadline.
            deadline = loop.time() + (recorder.stats.end - time.time())
            if recorder.until is not None:
                deadline = min(deadline, recorder.until)
            try:
                async with asyncio.timeout_at(deadline):
                    event = await events.get()
            except TimeoutError:
                if events.empty():
                    recorder.tick(loop.time(), time.time())
            else:
                recorder.record(*event)
    finally:
        accepting = False
        recorder.finish(events, loop.time(), time.time())
        await reconnect.stop()
        await client.disconnect()


async def run(nodes: list[Node], output: Path):
    # asyncio.run cancels the main task on Ctrl-C. Also flush on service shutdown.
    async with asyncio.TaskGroup() as group:
        tasks = [group.create_task(monitor(node, output)) for node in nodes]
        if os.name != "nt":
            stop = asyncio.Event()
            asyncio.get_running_loop().add_signal_handler(signal.SIGTERM, stop.set)
            await stop.wait()
            for task in tasks:
                task.cancel()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("config", type=Path, help="private YAML list of ESPHome nodes (see README)")
    parser.add_argument("--output", type=Path, required=True, help="private directory for statistics and traces")
    args = parser.parse_args()
    try:
        nodes = load_nodes(args.config)
        os.umask(0o077)
        args.output.mkdir(parents=True, exist_ok=True)
    except (OSError, ValueError) as error:
        parser.error(str(error))

    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(message)s")
    try:
        asyncio.run(run(nodes, args.output))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
