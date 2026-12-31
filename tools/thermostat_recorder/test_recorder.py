import asyncio
import json
import tempfile
import unittest
from pathlib import Path

from aioesphomeapi import ClimateFanMode, ClimateState

from recorder import Recorder, load_nodes

# A verbose Mitsubishi response, including console coloring and a continuation line.
MEDIUM = (
    b"[V][mitsubishi_itp.heatpump:021]: Received Settings Response: (126)[FC.\x1b[36m62\x1b[0m.01.30.10]"
    b"02.00.00.01.01.0B.03.01.00.00.00.A8.00.00.00.00 A2\n Fan:03 Mode:01 Power:On"
)
AUTO = MEDIUM.replace(b"0B.03", b"0B.00").replace(b"A2\n Fan:03", b"A5\n Fan:00")
GET = b"[D][mitsubishi_itp.thermostat:018]: Receiving from thermostat Get Request: (31)[FC.42.01.30.01]02 8A"
SET = (
    b"[D][mitsubishi_itp.thermostat:018]: Receiving from thermostat Settings Set Request: (184)"
    b"[FC.41.01.30.10]01.08.00.00.00.00.00.00.00.00.00.00.00.00.00.00 75"
)
TIMING = (
    b"[D][mitp.timing:018]: seq=31 42/02 bytes=22>7 ahead=1 wall_rx=4294967200 "
    b"enqueue=4294967290 head_tx=10 resume=120 wall_tx=124 done=126 reply=1"
)
HIGH_STATE = ClimateState(fan_mode=ClimateFanMode.HIGH)
AUTO_STATE = ClimateState(fan_mode=ClimateFanMode.AUTO)


class ConfigurationTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.path = Path(tmp.name) / "nodes.yaml"
        self.entry = "- name: unit-a\n  key: " + "A" * 43 + "=\n"

    def test_per_node_settings_and_private_key(self):
        self.path.write_text(self.entry + self.entry.replace("unit-a", "unit-b") +
                             "  host: 192.0.2.10\n  port: 6054\n  trace_sets: true\n  trace_retries: true\n")
        first, second = load_nodes(self.path)
        self.assertFalse(first.trace_retries or first.trace_sets)
        self.assertTrue(second.trace_retries and second.trace_sets)
        self.assertEqual((second.host, second.port), ("192.0.2.10", 6054))
        self.assertNotIn(first.key, repr(first))

    def test_reject_ambiguous_or_invalid_nodes_without_disclosing_keys(self):
        for config in ["[]", self.entry * 2, self.entry.replace("unit-a", "../file"),
                       self.entry.replace("AA=", "="), self.entry + "  port: true",
                       self.entry + "  trace_sets: 'false'", self.entry + "  trace_set: true",
                       self.entry.replace("key: ", "key: [")]:
            with self.subTest(config=config), self.assertRaises(ValueError) as error:
                self.path.write_text(config)
                load_nodes(self.path)
            self.assertNotIn("A" * 20, str(error.exception))


class FanRecorderTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.output = Path(tmp.name)
        self.room = Recorder("unit-a", self.output, trace_retries=True)
        self.addCleanup(self.room.close)

    def logs(self):
        return [path.read_text() for path in sorted(self.output.glob("*.log"))]

    def test_selected_fan_not_operating_speed_cache_or_command(self):
        self.room.record(MEDIUM, 0)
        self.room.record(b"[V][mitsubishi_itp.heatpump:021]: ActualFan:Auto (0) AutoMode:00", 1)
        self.room.record(AUTO.replace(b"Received", b"Cache hit"), 2)
        self.room.record(AUTO.replace(b"heatpump", b"thermostat"), 3)
        self.room.record(b"Receiving from thermostat Settings Set Request: Flags: 08 => Fan: 0", 4)
        self.room.record(AUTO_STATE, 5)  # First API sample isn't a transition.
        self.assertEqual(self.logs(), [])
        self.room.record(AUTO, 6)
        self.room.record(AUTO, 7)
        log, = self.logs()
        self.assertIn("TRIGGER heatpump: MEDIUM -> AUTO", log)
        self.assertIn("Flags: 08 => Fan: 0", log)
        self.assertIn("Fan:00 Mode:01 Power:On", log)
        self.assertNotIn("\x1b", log)
        self.assertEqual(log.count("TRIGGER"), 1)

    def test_short_change_seen_only_between_adapter_polls(self):
        def forwarded(packet):
            return packet.replace(b"heatpump:021]: Received", b"thermostat:018]: Sending to thermostat")

        self.room.record(forwarded(MEDIUM), 0)
        self.room.record(forwarded(AUTO), 1)
        self.room.record(forwarded(MEDIUM), 2)
        self.room.record(AUTO.replace(b"heatpump", b"system"), 3)
        log, = self.logs()
        self.assertEqual(log.count("TRIGGER heatpump: MEDIUM -> AUTO"), 2)
        self.assertIn("heatpump: AUTO -> MEDIUM", log)
        self.room.record(forwarded(AUTO), 4)
        confirmed, = self.logs()
        self.assertEqual(confirmed.count("TRIGGER"), 2)

    def test_same_key_on_two_subdevices_tracks_separate_fans(self):
        self.room.record(ClimateState(device_id=1, key=42, fan_mode=ClimateFanMode.HIGH), 1)
        self.room.record(ClimateState(device_id=2, key=42, fan_mode=ClimateFanMode.AUTO), 2)
        self.assertEqual(self.logs(), [])
        self.room.record(ClimateState(device_id=1, key=42, fan_mode=ClimateFanMode.AUTO), 3)
        self.assertIn("TRIGGER climate[1:42]: HIGH -> AUTO", self.logs()[0])

    def test_climate_only_change_across_gap_and_room_isolation(self):
        other = Recorder("unit-b", self.output)
        self.addCleanup(other.close)
        self.room.record(HIGH_STATE, 0)
        other.record(AUTO_STATE, 1)
        self.room.record(ClimateState(key=42, fan_mode=ClimateFanMode.AUTO), 2)
        self.room.record(ClimateState(fan_mode=ClimateFanMode.AUTO, missing_state=True), 3)
        self.assertEqual(self.logs(), [])
        self.room.record("disconnected; retrying", 4)
        self.room.record("connected", 60)
        self.room.record(AUTO_STATE, 61)
        other.record(b"other room", 62)
        log, = self.logs()
        self.assertIn("TRIGGER climate[0:0]: HIGH -> AUTO", log)
        self.assertIn("disconnected; retrying", log)
        self.assertNotIn("other room", log)

    def test_window_coalesces_rearms_and_does_not_extend_on_steady_auto(self):
        self.room.record(b"expired", 0)
        self.room.record(b"oldest context", 1)
        self.room.record(ClimateState(custom_fan_mode="Very High"), 2)
        self.room.record(MEDIUM, 600)
        self.room.record(AUTO_STATE, 601)
        self.room.record(AUTO, 605)
        self.room.record(AUTO_STATE, 900)
        self.room.record(b"still recording", 904)
        self.room.record(b"outside window", 905)
        log, = self.logs()
        self.assertNotIn("expired", log)
        self.assertIn("oldest context", log)
        self.assertIn("VERY HIGH -> AUTO", log)
        self.assertEqual(log.count("TRIGGER"), 2)
        self.assertEqual(log.count("still recording"), 1)
        self.assertNotIn("outside window", log)
        self.room.record(HIGH_STATE, 1300)
        self.room.record(AUTO_STATE, 1301)
        first, second = self.logs()
        self.assertEqual(first, log)
        self.assertIn("outside window", second)
        self.assertIn("HIGH -> AUTO", second)
        self.assertNotIn("oldest context", second)

    def rows(self):
        return [json.loads(line) for path in sorted(self.output.glob("stats-*.jsonl"))
                for line in path.read_text().splitlines()]

    def test_repeat_across_boundary_but_not_across_disconnect_or_one_second(self):
        room = Recorder("unit-b", self.output, start=297)
        room.record("connected", 297, at=297)
        for seq, at in enumerate([298.5, 299, 299.5, 300, 301, 301.5]):
            room.record(GET.replace(b"(31)", f"({seq})".encode()), at, at=at)
        room.record("disconnected; retrying", 301.6, at=301.6)
        room.record("connected", 301.7, at=301.7)
        room.record(GET, 301.9, at=301.9)
        room.record("disconnected; retrying", 302, at=302)
        room.tick(900, 900)
        first, next_row, offline = self.rows()
        self.assertEqual((first["requests"], first["repeats"], first["repeated_groups"]), (3, 2, 1))
        self.assertEqual(first["connected_s"], 3)
        self.assertEqual((next_row["requests"], next_row["repeats"], next_row["repeated_groups"]), (4, 2, 1))
        self.assertEqual(next_row["fourth_attempts"], 1)
        self.assertEqual(next_row["gets"], {"requests": 4, "repeats": 2, "repeated_groups": 1, "fourth_attempts": 1})
        self.assertEqual(next_row["disconnects"], 2)
        self.assertEqual(next_row["connected_s"], 1.9)
        self.assertIsNone(next_row["timing"])
        self.assertEqual(offline["connected_s"], 0)
        self.assertEqual(offline["requests"], 0)

    def retries(self):
        return [path.read_text() for path in sorted((self.output / "retries").glob("*.log"))]

    def test_set_trace_includes_timeout_and_following_reads_without_skewing_get_timing(self):
        room = Recorder("unit-a", self.output, trace_sets=True, start=0)
        self.addCleanup(room.close)
        write = TIMING.replace(b"mitp.timing", b"mitp.set").replace(b"42/02", b"41/01")
        for at, event in [(1, SET), (2, write.replace(b"reply=1", b"reply=0 sent=1")),
                          (4, GET), (4.2, TIMING), (15, SET), (16, write), (25, MEDIUM), (31, b"later")]:
            room.record(event, at, at=at)
        room.tick(300, 300)
        trace, = (self.output / "sets").glob("*.log")
        text = trace.read_text()
        self.assertIn("Settings Set Request", text)
        self.assertIn("reply=0 sent=1", text)
        self.assertIn("Get Request", text)
        self.assertIn("Received Settings Response", text)
        self.assertNotIn("later", text)
        row, = self.rows()
        self.assertEqual(row["timing"]["response_ms"]["n"], 1)
        self.assertEqual(row["timeouts"], 0)
        self.assertFalse(self.retries() or self.logs())

    def test_get_retries_keep_timing_across_buckets_and_overlap_auto_independently(self):
        room = Recorder("unit-a", self.output, trace_retries=True, start=260)
        self.addCleanup(room.close)
        for at, event in [
            (260, HIGH_STATE), (269, b"older fan context"), (270, b"last refresh"),
            (299.5, GET), (299.6, SET), (299.8, TIMING),
            (300, GET.replace(b"(31)", b"(32)")), (300.5, GET), (301, AUTO_STATE),
            (310.25, b"after third attempt"), (310.5, b"fan only"),
            (599.5, GET), (600, GET), (601, b"second retry only"),
        ]:
            room.record(event, at, at=at)
        pending = asyncio.Queue()
        pending.put_nowait((b"[D][mitp.cache:018]: seq=31 42/02 wall_rx=10 wall_tx=14", 602, 602))
        room.finish(pending, 603, 603)

        first, second = self.retries()
        self.assertNotIn("older fan context", first)
        self.assertIn("last refresh", first)
        self.assertEqual(first.count("Receiving from thermostat Get Request"), 3)
        self.assertIn("Settings Set Request", first)
        self.assertIn("ahead=1 wall_rx=", first)
        self.assertEqual(first.count("GET RETRY 42/02 attempt=2"), 1)
        self.assertIn("GET RETRY 42/02 attempt=3", first)
        self.assertIn("after third attempt", first)
        self.assertNotIn("fan only", first)
        self.assertEqual(second.count("GET RETRY"), 1)
        self.assertIn("second retry only", second)
        self.assertIn("wall_tx=14", second)
        fan, = self.logs()
        self.assertIn("older fan context", fan)
        self.assertIn("TRIGGER climate[0:0]: HIGH -> AUTO", fan)
        self.assertIn("fan only", fan)
        self.assertNotIn("second retry only", fan)
        self.assertNotIn("GET RETRY", fan)
        self.assertEqual([r["gets"]["repeats"] for r in self.rows()], [0, 2, 1])

    def test_retry_traces_exclude_other_rooms_gaps_corruption_and_different_requests(self):
        for node in ("unit-b", "unit-c"):
            other = Recorder(node, self.output, start=0)
            self.addCleanup(other.close)
            other.record(GET, 0, at=0)
            other.record(GET, 0.5, at=0.5)
            self.assertEqual(other.stats.gets.counts["repeats"], 1)
        for at, event in [
            (0, GET), (1, GET), (1.1, "disconnected; retrying"), (1.2, "connected"), (1.3, GET),
            (1.4, GET.replace(b"02 8A", b"02 8B")), (1.5, GET),
            (1.6, GET.replace(b"01]02 8A", b"02]02.00 89")), (1.7, GET),
        ]:
            self.room.record(event, at)
        self.assertEqual(self.room.stats.gets.counts["requests"], 6)
        self.assertEqual(self.retries(), [])
        self.assertEqual(self.logs(), [])

    def test_polls_exclude_cache_and_wall_while_fan_changes_preserve_event(self):
        room = Recorder("unit-b", self.output, start=0)
        self.addCleanup(room.close)
        for i, event in enumerate([
            MEDIUM, MEDIUM.replace(b"Received", b"Cache hit"), MEDIUM.replace(b"heatpump", b"system"),
            SET.replace(b"01.08.", b"01.01.").replace(b" 75", b" 7C"),
            SET, SET.replace(b"thermostat:", b"system:"), SET.replace(b" 75", b" 74"),
            GET.replace(b"]02 8A", b"]0 8A"), HIGH_STATE,
            AUTO.replace(b"heatpump:021]: Received", b"thermostat:018]: Sending to thermostat"),
            AUTO_STATE, AUTO_STATE, b"[W][mitsubishi_itp.heatpump:012]: Current Temperature Packet not received!",
            b"[W][mitsubishi_itp.thermostat:012]: No response to thermostat packet",
        ]):
            room.record(event, i, at=i)
        room.tick(300, 300)
        row, = self.rows()
        self.assertEqual(row["requests"], 2)
        self.assertEqual(row["gets"]["requests"], 0)
        self.assertEqual(row["timeouts"], 1)
        self.assertEqual(row["polls"], {"02": 1})
        self.assertEqual(row["cache_hits"], 1)
        self.assertEqual(row["failed_polls"], {"03": 1})
        self.assertEqual(row["fan_writes"], {"00": 1})
        self.assertEqual([(change["source"], change["from"], change["to"]) for change in row["fan_changes"]],
                         [("heatpump", "MEDIUM", "AUTO"), ("climate[0:0]", "HIGH", "AUTO")])
        self.assertEqual(row["fans"], {"heatpump": "AUTO", "climate[0:0]": "AUTO"})
        room.record(b"still capturing", 309, at=309)
        self.assertIn("still capturing", self.logs()[0])

    def test_wall_cache_hit_is_not_a_poll_a_queued_request_or_a_fresh_fan_sample(self):
        room = Recorder("unit-a", self.output, start=0)
        self.addCleanup(room.close)
        for i, event in enumerate([
            MEDIUM, GET, TIMING, GET,
            AUTO.replace(b"heatpump:021]: Received", b"thermostat:033]: Sending cached to thermostat"),
            b"[D][mitp.cache:032]: seq=32 42/02 wall_rx=4294967295 wall_tx=2",
            b"[I][mitsubishi_itp.heatpump:272]: Zone info packet not received (may not be supported).",
            b"[W][mitsubishi_itp.heatpump:155]: RunState Packet not received! (Attempt 4 of 5)",
            b"[I][mitsubishi_itp.heatpump:157]: RunState Packet not received in (5) attempts; probably not supported by heat pump.",
        ]):
            room.record(event, i * 0.1, at=i * 0.1)
        room.tick(300, 300)
        row, = self.rows()
        self.assertEqual(row["gets"]["repeats"], 1)
        self.assertEqual(row["polls"], {"02": 1})
        self.assertEqual(row["failed_polls"], {"09": 2, "15": 1})
        self.assertEqual(row["cache_hits"], 0)
        self.assertEqual(row["fans"]["heatpump"], "MEDIUM")
        self.assertEqual(self.logs(), [])
        timing = row["timing"]
        self.assertEqual(timing["wall_cache_hits"], {"02": 1})
        self.assertEqual(timing["cached_ms"]["median"], 3)
        self.assertEqual(timing["forwarded_ms"]["median"], 220)
        self.assertEqual(timing["response_ms"]["median"], 111.5)
        self.assertEqual(timing["queue_ms"]["n"], 1)
        room.tick(600, 600)
        self.assertIsNone(self.rows()[1]["timing"])

    def test_skipped_replies_do_not_count_as_timeouts_or_latency_samples(self):
        room = Recorder("unit-a", self.output, start=0)
        skip = b"[D][mitsubishi_itp.thermostat:170]: Skipping thermostat reply 62/02: incoming data"
        room.record(skip, 299, at=299)
        room.record(TIMING.replace(b"wall_tx=124", b"wall_tx=0") + b" sent=0", 300, at=300)
        room.record(skip.replace(b"62/02", b"61/00"), 301, at=301)
        room.record(TIMING + b" sent=1", 302, at=302)
        room.tick(600, 600)
        first, second = self.rows()
        self.assertEqual([row["timing"]["skipped_replies"] for row in (first, second)], [1, 1])
        self.assertEqual((first["timeouts"], second["timeouts"]), (0, 0))
        self.assertIsNone(first["timing"]["response_ms"])
        self.assertEqual(second["timing"]["queue_ms"]["n"], 2)
        self.assertEqual(second["timing"]["response_ms"], {"n": 1, "median": 220, "p95": 220, "max": 220})

    def test_device_millis_wrap_percentiles_and_timeout_deduplication(self):
        room = Recorder("unit-a", self.output, start=0)
        for i in range(20):
            room.record(TIMING.replace(b"wall_tx=124", f"wall_tx={124 + i}".encode()), i, at=i)
        room.record(b"[W][mitsubishi_itp.heatpump:012]: Status Packet not received!", 22, at=22)
        room.record(b"[W][mitsubishi_itp.thermostat:012]: No response to thermostat packet", 299, at=299)
        failed = TIMING.replace(b"wall_tx=124", b"wall_tx=0").replace(b"reply=1", b"reply=0")
        room.record(failed, 300, at=300)
        room.record(failed, 301, at=301)
        room.tick(600, 600)
        first, second = self.rows()
        timing = first["timing"]
        self.assertEqual(timing["response_ms"], {"n": 20, "median": 229.5, "p95": 238, "max": 239})
        self.assertEqual(timing["queue_ms"]["median"], 16)
        self.assertEqual(timing["ahead"], 20)
        self.assertEqual(first["failed_polls"], {"06": 1})
        self.assertEqual((first["timeouts"], second["timeouts"]), (1, 1))
        self.assertIsNone(second["timing"]["response_ms"])
        self.assertEqual(second["timing"]["queue_ms"], {"n": 2, "median": 16, "p95": 16, "max": 16})
        self.assertEqual(second["timing"]["ahead"], 2)

    def test_clock_steps_do_not_add_or_subtract_connected_time(self):
        room = Recorder("unit-a", self.output, start=100)
        room.record("connected", 0, at=200)
        room.record("disconnected; retrying", 5, at=190)
        room.record("connected", 6, at=191)
        room.record("disconnected; retrying", 8, at=490)
        room.tick(118, 600)
        first, second = self.rows()
        self.assertEqual((first["connected_s"], second["connected_s"]), (5, 2))

    def test_clock_rollback_reopens_previous_interval_without_losing_either_request(self):
        room = Recorder("unit-a", self.output, start=300)
        room.record("connected", 0, at=300)
        room.record(GET, 1, at=301)
        room.record(SET, 2, at=295)
        room.finish(asyncio.Queue(), 3, 296)
        original, corrected = self.rows()
        self.assertEqual(original["end"], "1970-01-01T00:05:02.000+00:00")
        self.assertEqual(corrected["start"], "1970-01-01T00:04:55.000+00:00")
        self.assertEqual((original["requests"], corrected["requests"]), (1, 1))
        self.assertEqual((original["fan_writes"], corrected["fan_writes"]), ({}, {"00": 1}))
        self.assertEqual((original["connected_s"], corrected["connected_s"]), (2, 1))

    def test_shutdown_during_clock_rollback_saves_pending_boundary_sample(self):
        room = Recorder("unit-b", self.output, start=298)
        pending = asyncio.Queue()
        pending.put_nowait((GET, 2, 300))
        room.finish(pending, 2, 295)
        previous, boundary = self.rows()
        self.assertEqual((previous["requests"], boundary["requests"]), (0, 1))
        self.assertEqual(boundary["start"], "1970-01-01T00:05:00.000+00:00")

    def test_shutdown_saves_queued_observations_in_their_receipt_windows(self):
        room = Recorder("unit-a", self.output, start=298)
        room.record("connected", 0, at=298)
        room.record(HIGH_STATE, 0.1, at=298.1)
        pending = asyncio.Queue()
        pending.put_nowait((SET, 1, 299))
        pending.put_nowait((AUTO_STATE, 2, 300))
        room.finish(pending, 3, 301)
        first, second = self.rows()
        self.assertEqual(first["fan_writes"], {"00": 1})
        self.assertEqual(second["fan_changes"][0]["to"], "AUTO")
        self.assertEqual((first["connected_s"], second["connected_s"]), (2, 1))
        self.assertIn("TRIGGER climate[0:0]: HIGH -> AUTO", self.logs()[0])

    def test_utc_midnight_rotation_and_partial_shutdown(self):
        room = Recorder("unit-b", self.output, start=86399)
        room.record("connected", 0, at=86399)
        room.record(GET, 1, at=86400)
        room.finish(asyncio.Queue(), 3, 86402)
        first, second = self.rows()
        self.assertEqual(first["end"], "1970-01-02T00:00:00.000+00:00")
        self.assertEqual((first["requests"], second["requests"]), (0, 1))
        self.assertEqual(second["connected_s"], 2)
        self.assertTrue((self.output / "stats-1970-01-02.jsonl").is_file())
