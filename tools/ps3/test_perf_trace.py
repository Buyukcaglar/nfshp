"""Synthetic offline trace tests. Run with: python -B tools/ps3/test_perf_trace.py"""
from dataclasses import asdict
import io
import json
from pathlib import Path
import re
import struct
import unittest
from unittest.mock import patch

from analyze_perf_trace import (EVENT_NAMES, Event, TraceError, analyze, counter_delta, distribution,
                                intervals, main, read_trace, text_report, uint)


def bits(value):
    return struct.unpack(">I", struct.pack(">f", value))[0]


def fixture(events, *, dropped=None, contention=None, end=1000, start=0):
    dropped = dropped or {}
    contention = contention or {}
    rows = [{"type": "header", "format": "hp2.ps3.perf_trace", "version": 1,
             "ticks_per_second": 1000, "start_ticks": start, "end_ticks": end,
             "source_revision": "synthetic-test"}]
    for lane in range(4):
        rows.extend({"type": "event", **asdict(event)} for event in events if event.lane == lane)
    rows.append({"type": "end", "frozen": True, "lanes": [
        {"lane": lane, "count": sum(event.lane == lane for event in events), "capacity": 100,
         "dropped": dropped.get(lane, 0), "contention_dropped": contention.get(lane, 0)} for lane in range(4)]})
    return rows


def parse(rows):
    return read_trace(json.dumps(row) for row in rows)


class PrimitiveTests(unittest.TestCase):
    def test_percentiles_are_from_raw_intervals(self):
        result = distribution(range(1, 101))
        self.assertEqual(result["samples"], 100)
        self.assertEqual((result["p50"], result["p95"], result["p99"]), (50, 95, 99))
        self.assertEqual(result["mean"], 50.5)
        self.assertIsNone(distribution([]))

    def test_overlapping_lanes_remain_separate(self):
        events = [Event(0, 10, 7, 1), Event(1, 12, 7, 1),
                  Event(0, 20, 7, 2), Event(1, 25, 7, 2)]
        warnings = []
        result = intervals(events, 1, 2, 1000, warnings, "stage")
        self.assertEqual(result[7], [10, 13])
        self.assertFalse(warnings)

    def test_partial_spans_are_excluded_and_reported(self):
        events = [Event(0, 10, 1, 2), Event(0, 20, 2, 1),
                  Event(0, 30, 3, 1), Event(0, 40, 3, 2)]
        warnings = []
        self.assertEqual(intervals(events, 1, 2, 1000, warnings, "stage"), {3: [10]})
        self.assertIn("1 unmatched begins, 1 unmatched ends", warnings[0])

    def test_same_frame_sequential_spans_are_retained(self):
        events = [Event(0, 0, 2, 1), Event(0, 4, 2, 2),
                  Event(0, 6, 2, 1), Event(0, 9, 2, 2)]
        self.assertEqual(intervals(events, 1, 2, 1000, [], "step"), {2: [4, 3]})

    def test_counter_wrap(self):
        self.assertEqual(counter_delta(0xfffffffe, 1), 3)

    def test_integer_validation_rejects_bool_float_negative_and_overflow(self):
        for value in (True, 1.0, -1, 1 << 32):
            with self.subTest(value=value), self.assertRaises(TraceError):
                uint(value, "field", 32)

    def test_reversed_span_is_invalid(self):
        with self.assertRaises(TraceError):
            intervals([Event(0, 20, 1, 1), Event(0, 10, 1, 2)], 1, 2, 1000, [], "stage")


class TraceTests(unittest.TestCase):
    def test_cpp_event_ids_and_offline_decoder_agree(self):
        source = (Path(__file__).resolve().parents[2] / "indep/inc/NativePerfTrace.hpp").read_text(encoding="utf-8")
        body = source.split("enum class Event", 1)[1].split("};", 1)[0]
        events = {int(number): name for name, number in re.findall(r"(\w+)\s*=\s*(\d+)", body)}
        self.assertEqual(events, EVENT_NAMES)

    def test_cli_reads_input_and_emits_json_without_output_file(self):
        content = "\n".join(json.dumps(row) for row in fixture([Event(2, 10, 0, 200, 1)]))
        output = io.StringIO()
        with patch.object(Path, "open", return_value=io.StringIO(content)) as opened, patch("sys.stdout", output):
            self.assertEqual(main(["already_downloaded.jsonl", "--json"]), 0)
        opened.assert_called_once_with("r", encoding="utf-8-sig")
        self.assertEqual(json.loads(output.getvalue())["cadence"]["callback_samples"], 1)

    def test_lane_grouped_dump_is_sorted_without_losing_large_integer_ticks(self):
        base = (1 << 53) + 100
        events = [Event(0, base + 3, 1, 1), Event(1, base + 1, 1, 100),
                  Event(0, base + 7, 1, 2, c=6)]
        trace = parse(fixture(events, start=base, end=base + 10))
        self.assertEqual([event.ticks - base for event in trace.events], [1, 3, 7])
        self.assertEqual(analyze(trace)["stage_ms"]["tick_ms"]["mean"], 4)

    def test_schema_counts_and_frozen_footer_are_required(self):
        rows = fixture([Event(0, 1, 1, 1)])
        variants = []
        wrong_version = json.loads(json.dumps(rows))
        wrong_version[0]["version"] = 2
        variants.append(wrong_version)
        wrong_count = json.loads(json.dumps(rows))
        wrong_count[-1]["lanes"][0]["count"] = 2
        variants.append(wrong_count)
        not_frozen = json.loads(json.dumps(rows))
        not_frozen[-1]["frozen"] = False
        variants.extend([not_frozen, rows[:-1], rows + [{"type": "event"}]])
        for data in variants:
            with self.subTest(data=data), self.assertRaises(TraceError):
                parse(data)

    def test_wrong_lane_unknown_event_and_decreasing_ticks_rejected(self):
        for events in ([Event(1, 1, 1, 1)], [Event(0, 1, 1, 99)],
                       [Event(0, 10, 1, 1), Event(0, 9, 1, 2)]):
            with self.subTest(events=events), self.assertRaises(TraceError):
                parse(fixture(events))

    def test_drop_warning_and_partial_intervals_do_not_invent_frame_time(self):
        report = analyze(parse(fixture([Event(1, 50, 8, 103), Event(1, 70, 8, 104),
                                        Event(1, 90, 8, 110)], dropped={1: 20})))
        self.assertNotIn("render_ms", report["stage_ms"])
        self.assertTrue(report["slow_candidates"][0]["partial"])
        self.assertTrue(any("20 overwritten" in warning for warning in report["warnings"]))

    def test_inclusive_overlapping_stages_are_not_added_to_frame_time(self):
        events = [Event(0, 0, 1, 1), Event(0, 50, 1, 2, c=6),
                  Event(1, 10, 1, 100, 30, 1280, 720), Event(1, 20, 1, 103),
                  Event(1, 30, 1, 104), Event(1, 60, 1, 109), Event(1, 70, 1, 110)]
        report = analyze(parse(fixture(events)))
        self.assertEqual(report["stage_ms"]["tick_ms"]["mean"], 50)
        self.assertEqual(report["stage_ms"]["render_ms"]["mean"], 60)
        self.assertEqual(report["slow_candidates"][0]["candidate_score_ms"], 60)
        self.assertNotIn("frame_total_ms", report)

    def test_callback_rate_and_vblank_ratio_use_explicit_intervals(self):
        events = [Event(1, 10, 1, 119, 100), Event(1, 110, 2, 119, 106),
                  Event(2, 20, 0, 200, 8), Event(2, 60, 0, 200, 9), Event(2, 100, 0, 200, 10)]
        report = analyze(parse(fixture(events)))
        cadence = report["cadence"]
        self.assertAlmostEqual(cadence["callback_rate_hz"], 25)
        self.assertAlmostEqual(cadence["callback_elapsed_seconds"], 0.08)
        common = cadence["callbacks_in_vblank_snapshot_interval"]
        self.assertEqual((common["callback_count"], common["vblanks"]), (3, 6))
        self.assertAlmostEqual(common["callback_rate_hz"], 30)
        self.assertFalse(any(row["frame"] == 0 for row in report["slow_candidates"]))

    def test_callback_gap_is_not_treated_as_one_slow_frame(self):
        report = analyze(parse(fixture([Event(2, 10, 0, 200, 1), Event(2, 90, 0, 200, 4)])))
        self.assertIsNone(report["cadence"]["callback_rate_hz"])
        self.assertIsNone(report["cadence"]["callback_interval_ms"])

    def test_vblanks_without_callbacks_do_not_imply_zero_display_rate(self):
        report = analyze(parse(fixture([Event(1, 10, 1, 119, 100), Event(1, 100, 2, 119, 106)])))
        self.assertIsNone(report["cadence"]["callback_rate_hz"])
        self.assertIsNone(report["cadence"]["callbacks_in_vblank_snapshot_interval"])

    def test_interior_loss_cannot_create_a_false_complete_step(self):
        # End of step A and beginning of B were lost; the remaining events alone
        # would look like one unusually long complete step on the same ticket.
        events = [Event(0, 1, 1, 1), Event(0, 2, 1, 3),
                  Event(0, 70, 1, 5, 60, bits(1 / 60), bits(1 / 60)),
                  Event(0, 80, 1, 4), Event(0, 90, 1, 2, c=6)]
        report = analyze(parse(fixture(events, contention={0: 2})))
        self.assertNotIn("simulation_step_cpu_ms", report["stage_ms"])
        self.assertIsNone(report["simulation"]["window"])
        self.assertEqual(report["simulation"]["complete_recorded_steps"], 0)

    def test_missing_render_start_does_not_create_one_slow_frame(self):
        report = analyze(parse(fixture([Event(1, 10, 1, 100), Event(1, 90, 3, 100)])))
        self.assertIsNone(report["render_start_gap_ms"])

    def test_simulation_uses_schedule_not_deferred_raw_clocks_and_reports_debt(self):
        events = [Event(0, 0, 1, 1), Event(0, 1, 1, 3, 2, 99999, 88888),
                  Event(0, 2, 1, 5, 60, bits(1 / 60), bits(1 / 60)),
                  Event(0, 3, 1, 4, 2, 99999, 88888), Event(0, 4, 1, 6, 10000000, 0, 66667),
                  Event(0, 100, 1, 2, 1, 0, 6)]
        report = analyze(parse(fixture(events)))
        simulation = report["simulation"]["window"]
        self.assertEqual(simulation["complete_steps"], 1)
        self.assertAlmostEqual(simulation["world_elapsed_seconds"], 1 / 60, places=7)
        self.assertAlmostEqual(simulation["world_time_per_wall_time"], 1 / 6, places=6)
        self.assertAlmostEqual(simulation["discarded_debt_seconds"], 0.01)

    def test_gpu_report_is_attached_to_origin_and_invalid_or_truncated_are_excluded(self):
        events = [Event(1, 10, 1, 100), Event(1, 20, 1, 103), Event(1, 30, 1, 104),
                  Event(1, 40, 1, 110), Event(1, 50, 2, 100),
                  Event(1, 60, 1, 113, bits(12.5), 10, 0),
                  Event(1, 61, 1, 114, 32, bits(8), 30),
                  Event(1, 70, 2, 113, bits(50), 2000, 1),
                  Event(1, 80, 3, 113, bits(1e15), 20, 2)]
        report = analyze(parse(fixture(events)))
        self.assertEqual(report["gpu"]["sampled_interval_ms"]["samples"], 1)
        row = next(row for row in report["slow_candidates"] if row["frame"] == 1)
        self.assertEqual(row["gpu_sample"]["report_read_ticks"], 60)
        self.assertEqual(row["gpu_sample"]["categories"][0]["ms"], 8)

    def test_counter_wrap_and_audio_saturation_are_not_misread(self):
        events = [Event(0, 1, 1, 22, 0xfffffffe), Event(0, 5, 2, 22, 2),
                  Event(3, 3, 0, 300, 0xffffffff, 4, 256)]
        report = analyze(parse(fixture(events)))
        row = next(row for row in report["slow_candidates"] if row["frame"] == 2)
        self.assertEqual(row["work_counter_deltas_since_previous_snapshots"]["particles_advanced"], 4)
        self.assertIsNone(report["audio"]["mix_ms"])
        self.assertEqual(report["audio"]["saturated_mix_samples"], 1)
        self.assertIn("retained samples only", text_report(report))

    def test_reference_flags_and_startup_s_are_reported(self):
        mask = (1 << (ord("S") - 64)) | (1 << (ord("s") - 64))
        events = [Event(1, 1, 1, 101, 0, 0, 0),
                  Event(1, 2, 1, 102, mask & 0xffffffff, mask >> 32, 1)]
        report = analyze(parse(fixture(events)))
        self.assertTrue(any("reference-check" in warning for warning in report["warnings"]))
        self.assertTrue(any("threading disabled" in warning for warning in report["warnings"]))
        self.assertTrue(any("screenshot state" in warning for warning in report["warnings"]))

    def test_failed_memory_query_is_not_four_terabytes_of_headroom(self):
        report = analyze(parse(fixture([Event(0, 1, 1, 24, 0xffffffff, 3000, 2000),
                                        Event(0, 2, 2, 24, 10000, 4000, 2500)])))
        self.assertEqual(report["memory"]["minimum_observed_free_user_kib"], 10000)
        self.assertEqual(report["memory"]["failed_free_memory_queries"], 1)

    def test_scene_cue_decodes_coordinates_without_claiming_player_identity(self):
        events = [Event(0, 10, 1, 34, bits(1.25), bits(-2.5), bits(100)),
                  Event(0, 11, 1, 35, 16, 20261203, 1)]
        row = analyze(parse(fixture(events)))["slow_candidates"][0]
        self.assertEqual(row["observed_car_table0_position"], [1.25, -2.5, 100])
        self.assertEqual(row["scene_workload"], {"total_cars": 16, "requested_race_seed": 20261203,
                                                "requested_autopilot": True})
        self.assertNotIn("player_position", row)


if __name__ == "__main__":
    unittest.main()
