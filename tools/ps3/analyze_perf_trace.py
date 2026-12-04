"""Read a frozen PS3 performance trace offline; never contact the console or write files."""
from __future__ import annotations

import argparse
from collections import Counter, defaultdict
from dataclasses import dataclass
import json
import math
from pathlib import Path
import struct
import sys
from typing import Any, Iterable


class TraceError(ValueError):
    """The trace cannot be interpreted under its declared schema."""


@dataclass(frozen=True)
class Event:
    lane: int
    ticks: int
    frame: int
    event: int
    a: int = 0
    b: int = 0
    c: int = 0


EVENT_NAMES = {
    1: "TickBegin", 2: "TickEnd", 3: "SimulationStepBegin", 4: "SimulationStepEnd",
    5: "SimulationStepSchedule", 6: "SimulationLagDiscard", 7: "SceneContext",
    8: "SceneLifecycle", 9: "SimulationClockReset", 10: "CaptureBegin", 11: "CaptureEnd",
    12: "SealBegin", 13: "SealEnd", 14: "ResourcesBegin", 15: "ResourcesEnd",
    16: "HostSubmitBegin", 17: "HostSubmitEnd", 18: "WaitPriorRenderBegin",
    19: "WaitPriorRenderEnd", 20: "WaitRetirementBegin", 21: "WaitRetirementEnd",
    22: "GameCounters", 23: "GameCountersMore", 24: "MemorySnapshot",
    25: "AudioPumpBegin", 26: "AudioPumpEnd", 27: "VoiceDiagnosticsBegin",
    28: "VoiceDiagnosticsEnd", 29: "HostDiagnosticsBegin", 30: "HostDiagnosticsEnd",
    31: "ScreenshotRequested", 32: "FlowServiceBegin", 33: "FlowServiceEnd",
    34: "ScenePosition", 35: "SceneWorkload", 36: "AudioDecodeBegin", 37: "AudioDecodeEnd",
    100: "RenderBegin", 101: "RenderConfig",
    102: "RenderConfigHigh", 103: "RenderBuilt", 104: "RenderRetired",
    105: "RenderResourceBytes", 106: "RenderGpuWaitBegin", 107: "RenderGpuWaitEnd",
    108: "RenderCopyDone", 109: "RenderEncodeEnd", 110: "RenderEnd",
    111: "RenderSupply", 112: "RenderGpuPointers", 113: "RenderGpuSample",
    114: "RenderGpuCategory", 115: "RenderParticleCoverage", 116: "RenderGeometry",
    117: "RenderEvictionBytes", 118: "FlipQueued", 119: "FlipQueueVblank",
    120: "RenderReleaseBegin", 121: "RenderReleaseEnd",
    200: "FlipShown", 300: "AudioMix", 301: "AudioUnderrun",
}
LANE_NAMES = {0: "game", 1: "render", 2: "display", 3: "audio"}
SPANS = {
    "tick_ms": (1, 2), "simulation_step_cpu_ms": (3, 4), "capture_ms": (10, 11),
    "seal_ms": (12, 13), "resource_service_ms": (14, 15), "host_submit_ms": (16, 17),
    "wait_prior_render_ms": (18, 19), "wait_retirement_ms": (20, 21),
    "audio_pump_ms": (25, 26), "audio_decode_ms": (36, 37), "voice_diagnostics_ms": (27, 28),
    "host_diagnostics_ms": (29, 30), "render_ms": (100, 110),
    "flow_service_ms": (32, 33),
    "render_begin_to_built_ms": (100, 103), "built_to_retired_ms": (103, 104),
    "retired_to_encode_end_ms": (104, 109), "encode_end_to_render_end_ms": (109, 110),
    "gpu_cpu_wait_ms": (106, 107),
    "render_release_ms": (120, 121),
}


@dataclass
class Trace:
    header: dict[str, Any]
    events: list[Event]
    lanes: dict[int, dict[str, int]]
    warnings: list[str]


def read_trace(lines: Iterable[str]) -> Trace:
    """Strict v1 parsing. Rows are grouped by lane in the dump, not globally sorted."""
    header = None
    footer = None
    events: list[Event] = []
    counts: Counter[int] = Counter()
    last_ticks: dict[int, int] = {}
    for line_number, text in enumerate(lines, 1):
        if not text.strip():
            continue
        try:
            row = json.loads(text, parse_constant=lambda value: (_ for _ in ()).throw(
                ValueError(f"non-JSON constant {value}")))
        except (json.JSONDecodeError, ValueError) as error:
            raise TraceError(f"line {line_number}: invalid JSON: {error}") from error
        if not isinstance(row, dict):
            raise TraceError(f"line {line_number}: expected a JSON object")
        kind = row.get("type")
        if header is None:
            if kind != "header" or row.get("format") != "hp2.ps3.perf_trace" or row.get("version") != 1:
                raise TraceError("expected hp2.ps3.perf_trace header with version 1")
            if isinstance(row.get("version"), bool):
                raise TraceError("version must be integer 1")
            for key in ("ticks_per_second", "start_ticks", "end_ticks"):
                uint(row.get(key), f"header.{key}")
            if not row["ticks_per_second"] or row["end_ticks"] < row["start_ticks"]:
                raise TraceError("invalid trace clock frequency or recording interval")
            header = row
        elif footer is not None:
            raise TraceError(f"line {line_number}: content after end record")
        elif kind == "event":
            values = {key: uint(row.get(key), f"line {line_number}.{key}",
                               64 if key in ("ticks", "frame") else 32)
                      for key in ("lane", "ticks", "frame", "event", "a", "b", "c")}
            event = Event(**values)
            expected_lane = 0 if event.event < 100 else 1 if event.event < 200 else 2 if event.event < 300 else 3
            if event.event not in EVENT_NAMES or event.lane not in LANE_NAMES or event.lane != expected_lane:
                raise TraceError(f"line {line_number}: unknown event or wrong producer lane")
            if not header["start_ticks"] <= event.ticks <= header["end_ticks"]:
                raise TraceError(f"line {line_number}: event outside recording interval")
            if event.ticks < last_ticks.get(event.lane, event.ticks):
                raise TraceError(f"line {line_number}: decreasing ticks within lane {event.lane}")
            last_ticks[event.lane] = event.ticks
            counts[event.lane] += 1
            events.append(event)
        elif kind == "end":
            footer = row
        else:
            raise TraceError(f"line {line_number}: unexpected record type {kind!r}")
    if header is None or footer is None or footer.get("frozen") is not True:
        raise TraceError("missing header or frozen end record; dump may be incomplete")
    lanes: dict[int, dict[str, int]] = {}
    if not isinstance(footer.get("lanes"), list):
        raise TraceError("end.lanes must be an array")
    warnings = []
    for lane in footer["lanes"]:
        if not isinstance(lane, dict):
            raise TraceError("end.lanes entries must be objects")
        values = {key: uint(lane.get(key), f"end.lanes.{key}")
                  for key in ("lane", "count", "dropped", "capacity", "contention_dropped")}
        index = values["lane"]
        if index not in LANE_NAMES or index in lanes:
            raise TraceError("duplicate or unknown lane in end record")
        if values["count"] != counts[index] or values["count"] > values["capacity"] or not values["capacity"]:
            raise TraceError(f"{LANE_NAMES[index]} retained count/capacity does not match event rows")
        lanes[index] = values
        if values["dropped"] or values["contention_dropped"]:
            warnings.append(f"{LANE_NAMES[index]}: {values['dropped']} overwritten records, "
                            f"{values['contention_dropped']} contention drops; coverage is partial")
    if set(lanes) != set(LANE_NAMES):
        raise TraceError("end record must describe all four lanes")
    if not header.get("source_revision"):
        warnings.append("source revision unavailable; binary provenance is incomplete")
    if not events:
        warnings.append("empty trace; no runtime conclusions are available")
    return Trace(header, sorted(events, key=lambda event: (event.ticks, event.lane)), lanes, warnings)


def uint(value: Any, label: str, bits: int = 64) -> int:
    if isinstance(value, bool) or not isinstance(value, int) or not 0 <= value < 1 << bits:
        raise TraceError(f"{label} must be an unsigned {bits}-bit integer")
    return value


def distribution(values: Iterable[float]) -> dict[str, Any] | None:
    """Raw-sample descriptive statistics, with an explicit nearest-rank convention."""
    ordered = sorted(values)
    if not ordered:
        return None
    n = len(ordered)
    return {
        "samples": n,
        "mean": math.fsum(ordered) / n,
        "min": ordered[0],
        "p50": ordered[math.ceil(n * 0.50) - 1],
        "p95": ordered[math.ceil(n * 0.95) - 1],
        "p99": ordered[math.ceil(n * 0.99) - 1],
        "max": ordered[-1],
        "quantile_method": "nearest rank (descriptive samples, not confidence intervals)",
    }


def intervals(events: Iterable[Event], begin: int, end: int, frequency: int,
              warnings: list[str], label: str) -> dict[int, list[float]]:
    """Match same-lane, same-frame spans; do not invent ends at recording boundaries."""
    pending: dict[tuple[int, int], Event] = {}
    result: dict[int, list[float]] = defaultdict(list)
    unmatched_end = 0
    duplicate_begin = 0
    for event in events:
        key = event.lane, event.frame
        if event.event == begin:
            if key in pending:
                duplicate_begin += 1
            pending[key] = event
        elif event.event == end:
            started = pending.pop(key, None)
            if started is None:
                unmatched_end += 1
                continue
            if event.ticks < started.ticks:
                raise TraceError(f"{label} ends before it starts for frame {event.frame}")
            result[event.frame].append((event.ticks - started.ticks) * 1000 / frequency)
    if pending or unmatched_end or duplicate_begin:
        warnings.append(f"{label}: {len(pending)} unmatched begins, {unmatched_end} unmatched ends, "
                        f"{duplicate_begin} duplicate begins; incomplete spans excluded")
    return dict(result)


def counter_delta(previous: int, current: int, bits: int = 32) -> int:
    """Modulo delta; caller must exclude gaps large enough to permit multiple wraps."""
    return (current - previous) % (1 << bits)


def float_bits(value: int) -> float:
    return struct.unpack(">f", struct.pack(">I", value))[0]


def flags_from_words(low: Event, high: Event | None) -> str:
    mask = low.a | (low.b << 32)
    if high is not None:
        mask |= (high.a | (high.b << 32)) << 64
    return "".join(chr(bit) for bit in range(32, 127) if mask & (1 << bit))


def analyze(trace: Trace, limit: int = 12) -> dict[str, Any]:
    """Describe observed samples and candidate slow intervals, without assigning a cause."""
    frequency = trace.header["ticks_per_second"]
    events = trace.events
    warnings = list(trace.warnings)
    by_id: dict[int, list[Event]] = defaultdict(list)
    by_frame: dict[int, list[Event]] = defaultdict(list)
    for event in events:
        by_id[event.event].append(event)
        if event.lane in (0, 1):
            by_frame[event.frame].append(event)
    # An interior loss can erase end A + begin B and create a false begin A/end B
    # pair on one ticket. Prefix overwrite alone does not have that ambiguity.
    lossy_lanes = {lane for lane, state in trace.lanes.items() if state["contention_dropped"]}
    span_events = [event for event in events if event.lane not in lossy_lanes]
    for lane in sorted(lossy_lanes & {0, 1}):
        warnings.append(f"{LANE_NAMES[lane]} lane has interior losses: paired-stage timings suppressed to avoid false cross-gap spans")
    spans = {label: intervals(span_events, begin, end, frequency, warnings, label)
             for label, (begin, end) in SPANS.items()}
    for value, label in ((0, "frame_completion_ms"), (1, "deferred_release_ms")):
        spans[label] = intervals((event for event in span_events if event.a == value), 120, 121,
                                 frequency, warnings, label)
    for value, label in ((0, "gpu_cpu_wait_before_retirement_ms"), (1, "gpu_cpu_wait_after_retirement_ms")):
        spans[label] = intervals((event for event in span_events if event.a == value), 106, 107,
                                 frequency, warnings, label)
    stages = {label: distribution(value for values in frames.values() for value in values)
              for label, frames in spans.items()}
    stages = {label: value for label, value in stages.items() if value is not None}
    coverage = {}
    for lane, name in LANE_NAMES.items():
        selected = [event for event in events if event.lane == lane]
        coverage[name] = {
            **trace.lanes[lane],
            "first_retained_ticks": selected[0].ticks if selected else None,
            "last_retained_ticks": selected[-1].ticks if selected else None,
            "observed_span_ms": (selected[-1].ticks - selected[0].ticks) * 1000 / frequency if selected else None,
        }

    callbacks = by_id[200]
    callback_intervals = []
    missing_callbacks = 0
    for previous, current in zip(callbacks, callbacks[1:]):
        delta = counter_delta(previous.a, current.a)
        if delta != 1:
            missing_callbacks += max(1, delta - 1)
            continue
        callback_intervals.append((current.ticks - previous.ticks) * 1000 / frequency)
    callback_elapsed = (callbacks[-1].ticks - callbacks[0].ticks) / frequency if len(callbacks) > 1 else 0
    displayed_rate = (len(callbacks) - 1) / callback_elapsed if callback_elapsed > 0 and not missing_callbacks else None
    if missing_callbacks:
        warnings.append("display callback ordinal gaps/reset: callback intervals across gaps excluded; no displayed rate claimed")
    if not callbacks:
        warnings.append("no display callbacks; render/queue rate cannot establish displayed cadence")
    vblanks = by_id[119]
    vblank_delta = None
    vblank_elapsed = None
    if len(vblanks) > 1:
        first_blank = vblanks[0].a | (vblanks[0].b << 32)
        last_blank = vblanks[-1].a | (vblanks[-1].b << 32)
        if last_blank >= first_blank:
            vblank_delta = last_blank - first_blank
            vblank_elapsed = (vblanks[-1].ticks - vblanks[0].ticks) / frequency
        else:
            warnings.append("vblank snapshots decrease; no vblank rate computed")
    aligned_display = None
    if callbacks and vblank_delta is not None and vblank_elapsed and not missing_callbacks and not trace.lanes[2]["dropped"] and not trace.lanes[2]["contention_dropped"]:
        shown = sum(vblanks[0].ticks < event.ticks <= vblanks[-1].ticks for event in callbacks)
        aligned_display = {
            "start_ticks": vblanks[0].ticks, "end_ticks": vblanks[-1].ticks,
            "elapsed_seconds": vblank_elapsed, "callback_count": shown, "vblanks": vblank_delta,
            "callback_rate_hz": shown / vblank_elapsed,
            "callbacks_per_vblank": shown / vblank_delta if vblank_delta else None,
        }
    cadence = {
        "callback_samples": len(callbacks), "callback_interval_ms": distribution(callback_intervals),
        "callback_elapsed_seconds": callback_elapsed or None,
        "callback_rate_hz": displayed_rate,
        "callback_gaps": missing_callbacks,
        "queue_samples": len(by_id[118]),
        "queue_vblank_delta": vblank_delta, "queue_vblank_elapsed_seconds": vblank_elapsed,
        "queue_vblank_rate_hz": vblank_delta / vblank_elapsed if vblank_delta is not None and vblank_elapsed else None,
        "callbacks_in_vblank_snapshot_interval": aligned_display,
        "semantics": "Callback delivery cadence, not measured scanout timestamps. Vblanks have their own queue-snapshot interval; queue requests are not matched to displayed frame IDs.",
    }

    render_gaps: dict[int, float] = {}
    starts = by_id[100]
    for previous, current in zip(starts, starts[1:]):
        if current.frame == previous.frame + 1:
            render_gaps[previous.frame] = (current.ticks - previous.ticks) * 1000 / frequency
        else:
            warnings.append("nonconsecutive render tickets: interval across missing/repeated starts excluded from render-start gap statistics")
    render_gap_stats = distribution(render_gaps.values())

    # A scheduled step is counted only when both ends of that same step survive.
    pending_step: tuple[Event, Event | None] | None = None
    completed_steps: list[tuple[Event, Event, Event]] = []
    pending_tick: Event | None = None
    complete_ticks: list[tuple[Event, Event]] = []
    for event in span_events:
        if event.event == 1:
            pending_tick = event
        elif event.event == 2:
            if pending_tick and pending_tick.frame == event.frame and event.c != 0:
                complete_ticks.append((pending_tick, event))
            pending_tick = None
        elif event.event == 3:
            pending_step = event, None
        elif event.event == 5 and pending_step and pending_step[0].frame == event.frame:
            pending_step = pending_step[0], event
        elif event.event == 4:
            if pending_step and pending_step[0].frame == event.frame and pending_step[1]:
                completed_steps.append((pending_step[0], event, pending_step[1]))
            pending_step = None
    step_data = []
    for begin, end, schedule in completed_steps:
        real = float_bits(schedule.b)
        world = float_bits(schedule.c)
        if not math.isfinite(real) or not math.isfinite(world) or real < 0 or world < 0:
            warnings.append(f"invalid simulation schedule for frame {begin.frame}; excluded")
            continue
        step_data.append((begin, end, schedule.a / 3600, real, world))
    simulation_window = None
    if complete_ticks:
        first_tick, last_tick = complete_ticks[0][0], complete_ticks[-1][1]
        wall = (last_tick.ticks - first_tick.ticks) / frequency
        inside = [step for step in step_data if first_tick.ticks <= step[0].ticks and step[1].ticks <= last_tick.ticks]
        discarded = sum(event.a | (event.b << 32) for event in by_id[6]
                        if first_tick.ticks <= event.ticks <= last_tick.ticks) / 1e9
        simulation_window = {
            "start_ticks": first_tick.ticks, "end_ticks": last_tick.ticks, "wall_seconds": wall,
            "complete_steps": len(inside), "steps_per_second": len(inside) / wall if wall else None,
            "scheduled_seconds": math.fsum(step[2] for step in inside),
            "real_elapsed_seconds": math.fsum(step[3] for step in inside),
            "world_elapsed_seconds": math.fsum(step[4] for step in inside),
            "discarded_debt_seconds": discarded,
            "clock_resets": sum(first_tick.ticks <= event.ticks <= last_tick.ticks for event in by_id[9]),
            "captures": sum(first_tick.ticks <= event.ticks <= last_tick.ticks for event in by_id[11]),
            "game_lane_contention_drops": trace.lanes[0]["contention_dropped"],
        }
        simulation_window["world_time_per_wall_time"] = (
            simulation_window["world_elapsed_seconds"] / wall
            if wall and not trace.lanes[0]["contention_dropped"] else None)
        if simulation_window["clock_resets"]:
            warnings.append("simulation interval includes clock resets/lifecycle changes; compare matching scene/pause segments before judging speed")
    simulation = {
        "complete_recorded_steps": len(step_data), "window": simulation_window,
        "lag_discards": len(by_id[6]), "scene_lifecycle_markers": len(by_id[8]),
        "semantics": "Elapsed fields are the scheduled duration of completed logical updates, not deferred raw clock counter deltas; pauses/replays and lifecycle changes require separate comparisons.",
    }

    gpu_samples: dict[int, dict[str, Any]] = {}
    for event in by_id[113]:
        value = float_bits(event.a)
        valid = not event.c & 2 and math.isfinite(value) and value >= 0
        gpu_samples[event.frame] = {
            "report_read_ticks": event.ticks, "total_ms": value if valid else None,
            "stamps": event.b, "truncated": bool(event.c & 1), "invalid": not valid,
            "categories": [],
        }
    for event in by_id[114]:
        sample = gpu_samples.get(event.frame)
        value = float_bits(event.b)
        if sample is not None and math.isfinite(value) and value >= 0:
            sample["categories"].append({"category": event.a, "pass": event.a // 128,
                                         "sub": event.a % 128, "ms": value, "draws_or_stamps": event.c})
    invalid_gpu = sum(sample["invalid"] for sample in gpu_samples.values())
    truncated_gpu = sum(sample["truncated"] for sample in gpu_samples.values())
    if invalid_gpu or truncated_gpu:
        warnings.append(f"GPU samples: {invalid_gpu} invalid, {truncated_gpu} truncated; only valid complete totals enter GPU statistics")
    gpu = {
        "sampled_frames": len(gpu_samples), "invalid_samples": invalid_gpu, "truncated_samples": truncated_gpu,
        "sampled_interval_ms": distribution(sample["total_ms"] for sample in gpu_samples.values()
                                             if not sample["invalid"] and not sample["truncated"]),
        "semantics": "Existing sampled RSX stamp interval (includes command-supply gaps); not pure execution or all-frame GPU percentiles. Report read time belongs to a later render invocation.",
    }

    audio_mix = by_id[300]
    audio = {
        "mix_samples": len(audio_mix),
        "mix_ms": distribution(event.a * 1000 / frequency for event in audio_mix if event.a != 0xffffffff),
        "saturated_mix_samples": sum(event.a == 0xffffffff for event in audio_mix),
        "ring_distance_blocks": distribution(event.b for event in audio_mix),
        "mixed_frames_recorded": sum(event.c for event in audio_mix),
        "underrun_events_retained": len(by_id[301]),
        "last_underrun_counter": by_id[301][-1].a if by_id[301] else None,
        "semantics": "No retained underrun event is not proof of uninterrupted output outside the retained audio lane or across drops.",
    }
    memory_events = by_id[24]
    free_memory = [event.a for event in memory_events if event.a != 0xffffffff]
    memory = {
        "snapshots": len(memory_events), "failed_free_memory_queries": len(memory_events) - len(free_memory),
        "minimum_observed_free_user_kib": min(free_memory) if free_memory else None,
        "maximum_observed_mapped_heap_kib": max((event.b for event in memory_events), default=None),
        "maximum_observed_large_alloc_kib": max((event.c for event in memory_events), default=None),
        "semantics": "Sparse existing diagnostic snapshots, not high-water marks, allocation lifetime accounting or RSX/SPU free-space measurements.",
    }

    counter_fields = {22: ("particles_advanced", "particles_drawn", "models"),
                      23: ("strips", "profile_steps", "profile_captures")}
    counter_deltas: dict[int, dict[str, int]] = defaultdict(dict)
    for event_id, names in counter_fields.items():
        for previous, current in zip(by_id[event_id], by_id[event_id][1:]):
            for field, name in zip(("a", "b", "c"), names):
                delta = counter_delta(getattr(previous, field), getattr(current, field))
                if delta >= 1 << 31:
                    warnings.append(f"{name} counter discontinuity at ticket {current.frame}; delta omitted")
                    continue
                counter_deltas[current.frame][name] = counter_deltas[current.frame].get(name, 0) + delta

    rows = []
    for frame, frame_events in by_frame.items():
        ids: dict[int, list[Event]] = defaultdict(list)
        for event in frame_events:
            ids[event.event].append(event)
        row: dict[str, Any] = {"frame": frame, "first_event_ticks": frame_events[0].ticks,
                              "render_start_gap_to_next_ms": render_gaps.get(frame)}
        for label, matched in spans.items():
            if frame in matched:
                row[label] = math.fsum(matched[frame])
        row["complete_steps"] = sum(step[0].frame == frame for step in step_data)
        row["captures"] = len(ids[11])
        row["superseded_captures"] = sum(bool(event.c & 2) for event in ids[11])
        row["lag_discard_ms"] = sum(event.a | (event.b << 32) for event in ids[6]) / 1e6
        row["tick_outcomes"] = dict(Counter(event.c for event in ids[2]))
        if frame in counter_deltas:
            row["work_counter_deltas_since_previous_snapshots"] = counter_deltas[frame]
        if ids[100]:
            event = ids[100][-1]
            row.update(commands=event.a, resolution=[event.b, event.c])
        if ids[103]:
            event = ids[103][-1]
            row.update(batches=event.a, vertices=event.b, indices=event.c)
        if ids[104]:
            event = ids[104][-1]
            row.update(texture_uploads=event.a, resident_uploads=event.b, resident_resets=event.c)
        if ids[105]:
            event = ids[105][-1]
            row.update(texture_upload_bytes=event.a, texture_evictions=event.b, texture_live_bytes=event.c)
        if ids[117]:
            event = ids[117][-1]
            row.update(texture_evicted_bytes=event.a, resident_upload_bytes=event.b)
        if ids[111]:
            event = ids[111][-1]
            row.update(flush_gap_ms=None if event.a == 0xffffffff else event.a * 1000 / frequency,
                       flush_gap_saturated=event.a == 0xffffffff, flushes=event.b,
                       empty_command_queue_observations=event.c)
        if ids[109]:
            row["command_wraps"] = ids[109][-1].c
        if ids[115]:
            event = ids[115][-1]
            pixels = float_bits(event.b)
            row.update(particle_quads_sampled=event.a,
                       particle_kpixels_proxy=pixels if math.isfinite(pixels) else None,
                       particle_offcentre_quads=event.c)
        if ids[24]:
            event = ids[24][-1]
            row.update(user_free_kib=None if event.a == 0xffffffff else event.a,
                       mapped_heap_kib=event.b, large_alloc_kib=event.c)
        if ids[7]:
            event = ids[7][-1]
            row["scene_context"] = {"scenario": event.a, "session_state_raw": event.b, "flags": event.c}
        if ids[34]:
            event = ids[34][-1]
            coordinates = [float_bits(value) for value in (event.a, event.b, event.c)]
            row["observed_car_table0_position"] = [value if math.isfinite(value) else None for value in coordinates]
            row["observed_car_table0_position_bits"] = [event.a, event.b, event.c]
        if ids[35]:
            event = ids[35][-1]
            row["scene_workload"] = {"total_cars": event.a, "requested_race_seed": event.b,
                                     "requested_autopilot": bool(event.c)}
        if ids[101]:
            row["debug_flag_states"] = []
            high = None
            for event in frame_events:
                if event.event == 102:
                    high = event
                    low = next((item for item in reversed(ids[101]) if item.ticks <= event.ticks), None)
                    if low:
                        row["debug_flag_states"].append({"ticks": low.ticks, "flags": flags_from_words(low, high),
                                                         "render_threaded": bool(low.c), "screenshot_stage": event.c})
            if not row["debug_flag_states"]:
                row["debug_flag_states"].append({"ticks": ids[101][-1].ticks,
                                                 "flags": flags_from_words(ids[101][-1], None),
                                                 "render_threaded": bool(ids[101][-1].c), "partial_mask": True})
        if frame in gpu_samples:
            row["gpu_sample"] = gpu_samples[frame]
        row["partial"] = bool(lossy_lanes & {0, 1}) or not (ids[100] and ids[104] and ids[110])
        row["render_exception"] = bool(ids[110] and ids[110][-1].a)
        row["candidate_score_ms"] = max(row.get("render_start_gap_to_next_ms") or 0,
                                         row.get("render_ms", 0), row.get("tick_ms", 0))
        rows.append(row)
    rows.sort(key=lambda row: (-row["candidate_score_ms"], row["frame"]))
    configurations = {(state["flags"], state["render_threaded"])
                      for row in rows for state in row.get("debug_flag_states", [])}
    if any(any(flag in flags for flag in "FlsA") for flags, _ in configurations):
        warnings.append("reference-check flags F/l/s/A observed: timings are diagnostic, not production performance")
    if any("s" in flags for flags, _ in configurations):
        warnings.append("lowercase s also activates a legacy sampled-image batch skip; inspect rendered-path correctness separately")
    if any("S" in flags and not threaded for flags, threaded in configurations):
        warnings.append("S present with renderer threading disabled: particle-step and render-thread effects are confounded")
    if by_id[31]:
        warnings.append("screenshot requests retained: exclude affected capture/readback intervals from baseline comparisons")
    if any(state.get("screenshot_stage", 0) for row in rows for state in row.get("debug_flag_states", [])):
        warnings.append("screenshot state active in renderer; affected frames are diagnostic")
    if len(configurations) > 1:
        warnings.append("multiple renderer configurations retained; aggregate statistics mix workloads/settings")
    if any(state.get("partial_mask") for row in rows for state in row.get("debug_flag_states", [])):
        warnings.append("incomplete renderer debug-mask pairs; affected configuration is only partially known")
    return {
        "format": "hp2.ps3.perf_trace.analysis", "version": 1, "provenance": trace.header,
        "warnings": list(dict.fromkeys(warnings)), "coverage": coverage,
        "semantics": "Stage spans are inclusive wall intervals. Nested or concurrent spans must not be summed as frame time. All quantiles describe retained raw samples only; no confidence or target-achievement claim.",
        "event_counts": {EVENT_NAMES[key]: len(value) for key, value in sorted(by_id.items()) if value},
        "stage_ms": stages, "render_start_gap_ms": render_gap_stats, "cadence": cadence,
        "simulation": simulation, "gpu": gpu, "audio": audio, "memory": memory,
        "slow_candidates": rows[:limit],
        "candidate_semantics": "Rank=max(render-start gap to next frame, inclusive render duration, summed Tick durations for ticket). Same-ticket facts aid investigation, not causal attribution; queue callbacks are not mapped to these tickets.",
    }


def text_report(report: dict[str, Any]) -> str:
    lines = ["PS3 performance trace — retained samples only",
             f"Source: {report['provenance'].get('source_revision', 'unknown')}", report["semantics"]]
    for warning in report["warnings"]:
        lines.append(f"WARNING: {warning}")
    lines.append("\nLane coverage (first/last retained ticks):")
    for name, lane in report["coverage"].items():
        lines.append(f"  {name}: n={lane['count']}, {lane['first_retained_ticks']}..{lane['last_retained_ticks']}, "
                     f"overwritten={lane['dropped']}, contention_dropped={lane['contention_dropped']}")
    lines.append("\nInclusive stage intervals: count / mean / p95 / max (ms; nearest-rank quantiles)")
    for name, stats in report["stage_ms"].items():
        lines.append(f"  {name}: {stats['samples']} / {stats['mean']:.3f} / {stats['p95']:.3f} / {stats['max']:.3f}")
    for name in ("cadence", "simulation", "gpu", "audio", "memory"):
        lines.append(f"\n{name}: " + json.dumps(report[name], ensure_ascii=False, allow_nan=False))
    lines.append("\nCandidate slow tickets: frame / render gap to next / render / simulation CPU / GPU CPU wait / lag discard (ms)")
    def number(row: dict[str, Any], key: str) -> str:
        value = row.get(key)
        return "n/a" if value is None else f"{value:.3f}"
    for row in report["slow_candidates"]:
        fields = [str(row["frame"])] + [number(row, key) for key in (
            "render_start_gap_to_next_ms", "render_ms", "simulation_step_cpu_ms", "gpu_cpu_wait_ms", "lag_discard_ms")]
        lines.append("  " + " / ".join(fields) + (" [partial]" if row["partial"] else ""))
    lines.append(report["candidate_semantics"])
    lines.append("Use --json for synchronized per-ticket uploads, counters, categories, configuration and raw coverage metadata.")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path, help="already downloaded frozen NDJSON trace")
    parser.add_argument("--json", action="store_true", help="emit analysis JSON to stdout")
    parser.add_argument("--limit", type=int, default=12, help="maximum candidate slow tickets (default: 12)")
    args = parser.parse_args(argv)
    if args.limit < 1:
        parser.error("--limit must be positive")
    try:
        with args.trace.open("r", encoding="utf-8-sig") as source:
            report = analyze(read_trace(source), args.limit)
        print(json.dumps(report, indent=2, ensure_ascii=False, allow_nan=False) if args.json else text_report(report))
    except (OSError, UnicodeError, TraceError) as error:
        print(f"trace error: {error}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
