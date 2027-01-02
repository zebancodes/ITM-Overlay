#!/usr/bin/env python3
"""Independent verifier for WGC_HDR_ITM (stdlib only)."""

from __future__ import annotations

import hashlib
import json
import math
import os
import re
import struct
import subprocess
import stat
import sys
import tempfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent
EXE = ROOT / "WGC_HDR_ITM.exe"

M1 = 0.1593017578125
M2 = 78.84375
C1 = 0.8359375
C2 = 18.8515625
C3 = 18.6875

# Versioned row manifest: every listed check must be present exactly once, pass, report the trusted
# limit below, carry an "actual" in the required domain, and satisfy independent compound predicates.
MANIFEST_VERSION = 15


def _rows(rule: tuple[str, float, float], names: str) -> dict[str, tuple[str, float, float]]:
    return {name: rule for name in names.split()}


def _flag() -> tuple[str, float, float]:
    return ("u32_eq", 1, 1)  # boolean row: exact int 1, limit 1


ZERO = ("u32_eq", 0, 0)  # violation count: exact int 0, limit 0

SELFTEST_RULES: dict[str, tuple[str, float, float]] = {
    **_rows(_flag(), """
        shader_bytecode_cache_hit typed_uav_store_rgba16f reset_state_preserves_bypass
        odd_size_1x2 odd_size_65x33 odd_size_1919x1079 native_safety_at_thresh_latches
        native_safety_persists_on_dark_frame resize_preserves_bypass_latch nonfinite_sanitized_to_black_p1_4
        unknown_source_mode_bypassed rcas_125_128_control_sharpens state_machine_full_safety_matrix
        n7_topmost_boundary_placement attach_ack_preserves_telemetry_device device_loss_recovery_live_loop
        pres_create_retry_fault_cap slow_rebuild_stage_still_becomes_visible visible_heartbeat_stall_hides
        present_failure_transient_recovers_static present_failure_persistent_faults
        recovery_device_create_retries recovery_device_create_exhausted_faults stale_item_close_ignored
        verify_transport_refused_while_attached conflict_rising_edge_and_unknown_reack
        tearing_fallback_latches_sync idle_safety_latch_reported screenshot_live_capture_pair_and_hud
        directwrite_dpi_96_144_192_fit preset_validation_and_atomic_save screenshot_discord_png_roundtrip
        lilium_analysis_metrics_and_scopes panic_cancels_queued_countdown rapid_studio_edits_preserved
        shm_zero_display_id_not_wildcard preset_v2_roundtrip_and_v1_legacy safety_unknown_blocks_visibility
        screenshot_request_cancelled_on_detach telemetry_ambiguous_revokes_ack
        analysis_session_max_drains_all_slots analysis_split_measures_clean_hdr
        analysis_resources_transactional screenshot_output_containment screenshot_pair_stem_and_partial
        screenshot_budget_threads_and_drain safety_resize_failure_survives_teardown
        safety_flush_then_poll_sequence safety_mixed_flush_tags recovery_stability_interval
        recovery_backoff_no_premature_reset screenshot_cancel_before_copy_commit
        restore_gate_vetoes overlay_placement_failure_invalidates_ready
        analysis_metrics_alloc_failure_safe studio_early_shutdown_no_deadlock
        studio_wait_failure_triggers_shutdown teardown_alloc_failure_noexcept_safe
        helper_refuses_out_of_work_area helper_rejects_unsupervised_launch
        c2_quartic_pq_continuity_and_monotonic margin_dimmer_cinfinity_rolloff
        emissive_yf_lift_hue_preserving gamut_p3_hyperbolic_headroom_and_guard
        hans_local_highlights_and_margin_order specular_blowout_and_dither_black_exact
        display_starters_oled_miniled_and_presets_v3
        ui_mask_decode_and_containment ui_mask_gpu_rolloff ui_mask_preview_and_shots ui_mask_preset_v4
        ui_mask_live_repaint renofx_itm_curve_and_gamut
        hud_learner_algorithm_and_gates hud_learner_io_and_live_pipeline"""),
    **_rows(ZERO, """
        recover8_all_levels_trunc_and_rne alpha0_not_fatal_p0_2 native_safety_one_pixel_no_latch
        native_safety_thresh_minus_1_no_latch rcas_243_protection_all_axes deband_flat_exact_and_grain_gate_zero
        concurrent_mailbox_tick_stress"""),
    **_rows(("u32_eq", 4096, 4096), """
        coverage_4096_debug_0 coverage_4096_debug_1 coverage_4096_debug_2 coverage_4096_debug_3
        coverage_4096_debug_4 coverage_4096_debug_5"""),
    "shader_compile_and_abi_reflection": ("u32_eq", 224, 224),
    "same_hwnd_device_recovery_2x": ("u32_eq", 2, 2),
    "stored_white_15_0859375_exact": ("eq", 15.0859375, 15.0859375),
    "dxbc_disassembly_twosum": ("u32_ge", 50, 50),
    # Measured errors and timings are never exactly zero: zero means the measurement is missing.
    "twosum_4k_oracle": ("pos_lt", 2e-6, 2e-6),
    "twosum_equal_magnitude_comp_merge": ("pos_lt", 1.0, 1.0),
    "tone_11_checkpoints_cpu": ("pos_lt", 1e-4, 1e-4),
    "gpu_tone_both_curves_within_tol": ("pos_le", 1.0, 1.0),
    "gpu_gamut_17cubed_hue_drift": ("pos_le", 0.5, 0.5),
    **_rows(("pos_le", 3.0, 3.0), """
        bench_4k_itm_only bench_4k_rcas_only bench_4k_deband_1pass bench_4k_default_all bench_4k_adapt_all
        bench_4k_split bench_4k_analysis_on bench_4k_analysis_clip bench_4k_tier2_hans_all"""),
    "bench_4k_shot_render_thread": ("pos_lt", 120.0, 120.0),
}

SMOKE_RULES: dict[str, tuple[str, float, float]] = {
    **_rows(_flag(), """
        smoke_disjoint_from_display1 smoke_helper_window_ready smoke_helper_footprint smoke_prod_host_init
        smoke_foreground_policy_input smoke_split_preview smoke_cross_process_hit smoke_normal_z_band
        smoke_suspend_resets_ready smoke_helper_resized_footprint smoke_panic_hide_mailbox
        smoke_foreground_preserved"""),
    "smoke_overlay_wda_none": ZERO,
    "smoke_runtime_errors": ZERO,
    "smoke_wgc_frames": ("u32_range", 10, 400, 10),
    "smoke_presents": ("u32_range", 10, 400, 10),
    "smoke_dda_oracle_matches": ("u32_range", 5, 250, 5),
    "smoke_titled_resize_no_freeze": ("u32_range", 1, 400, 0),
}

SUMMARY_KEYS = frozenset({"summary", "run", "failed", "skipped", "errorCount"})
TEST_KEYS = frozenset({"test", "status", "actual", "limit", "detail", "metrics"})
BENCH_NAMES = frozenset(n for n in SELFTEST_RULES if n.startswith("bench_4k_") and n != "bench_4k_shot_render_thread")
COMPOUND_METRIC_TESTS = (
    BENCH_NAMES
    | {
        "gpu_gamut_17cubed_hue_drift",
        "n7_topmost_boundary_placement",
        "analysis_split_measures_clean_hdr",
        "deband_flat_exact_and_grain_gate_zero",
        "c2_quartic_pq_continuity_and_monotonic",
        "margin_dimmer_cinfinity_rolloff",
        "emissive_yf_lift_hue_preserving",
        "gamut_p3_hyperbolic_headroom_and_guard",
        "hans_local_highlights_and_margin_order",
        "specular_blowout_and_dither_black_exact",
        "display_starters_oled_miniled_and_presets_v3",
        "ui_mask_decode_and_containment",
        "ui_mask_gpu_rolloff",
        "ui_mask_preview_and_shots",
        "ui_mask_preset_v4",
        "ui_mask_live_repaint",
        "renofx_itm_curve_and_gamut",
        "hud_learner_algorithm_and_gates",
        "hud_learner_io_and_live_pipeline",
        "smoke_helper_footprint",
        "smoke_helper_resized_footprint",
        "smoke_split_preview",
        "smoke_cross_process_hit",
        "smoke_suspend_resets_ready",
        "smoke_foreground_policy_input",
        "smoke_dda_oracle_matches",
    }
)
SELFTEST_ALLOWED_INFO = frozenset(
    {"oracle_twosum_4k_mean"}
    | {f"oracle_smooth_pq_code_{i}" for i in range(11)}
    | {f"oracle_rational_code_{i}" for i in range(11)}
)
SMOKE_ALLOWED_INFO = frozenset()

ICC_SHA256 = "997c850563e879797ea23fa8efc89a11d8395533df9b3f5e5e8ff3ece7e5b919"
# User files and output directly below the root, not part of the shipped package. Never entered.
UNSHIPPED_DIRS = {"screenshots", "masks", ".git", "__pycache__"}
SHIPPED_PRESET = "Default.json"
# The shipped preset stays at version 3 (no UI mask); line endings are normalized before hashing.
SHIPPED_PRESET_SHA256 = "fa3ebc0fd61690a14da43d0075329d81ec4edbb531a9e992e1ead639fe6251d3"


def pq_enc(nits: float) -> float:
    if nits <= 0.0:
        return 0.0
    x = (nits * 0.0001) ** M1
    return ((C1 + C2 * x) / (1.0 + C3 * x)) ** M2


def pq_dec(q: float) -> float:
    if q <= 0.0:
        return 0.0
    e = q ** (1.0 / M2)
    return 10000.0 * (max(e - C1, 0.0) / max(C2 - C3 * e, 1e-15)) ** (1.0 / M1)


def tone_ref(code: float, curve: str, W: float = 203.0, P: float = 1207.0,
             g: float = 2.2, h: float = 0.70, d: float = 2.0) -> float:
    if code <= 0.0:
        return 0.0
    y = (code / 255.0) ** g
    if y >= 1.0:
        return P
    sdr = W * y
    if curve == "rational":
        z = 0.5 ** g
        zd = z ** d
        B = (1.0 / W - zd / P) / (1.0 - zd)
        A = 1.0 / P - B
        return max(0.0, min(P, y / (A * (y ** d) + B)))
    knee = W * (h ** g)
    if sdr <= knee:
        return sdr
    x0 = pq_enc(knee)
    span = pq_enc(W) - x0
    rise = pq_enc(P) - x0
    t = max(0.0, min(1.0, (pq_enc(sdr) - x0) / span))
    q = t * t * t * (2.0 - t)
    return max(0.0, min(P, pq_dec(x0 + span * t + (rise - span) * q)))


def cinf_rolloff_ref(x: float, M: float = 203.0) -> float:
    a = 0.75 * M
    if x <= a:
        return x
    R = M - a
    u = R / (1.5 * (x - a))
    w = (2.0 ** (-u)) if u < 80.0 else 0.0
    return a + R / (1.5 * u + w)


# RenoFX ITM (linear Rec.709 in, relative to Normal White), from the published formulas.
ITM_FROM_709 = ((0.661046094, 0.268235362, 0.070718544), (0.072510637, 0.917026049, 0.010463314),
                (0.021325392, 0.089591028, 0.889083580))
ITM_TO_709 = ((1.565554472, -0.446280922, -0.119273550), (-0.123504301, 1.126943255, -0.003438953),
              (-0.025105835, -0.102855222, 1.127961057))
TARGET_FROM_709 = {
    "rec709": ((1.0, 0.0, 0.0), (0.0, 1.0, 0.0), (0.0, 0.0, 1.0)),
    "displayP3": ((0.8224619687, 0.1775380313, 0.0), (0.0331941989, 0.9668058011, 0.0),
                  (0.0170826307, 0.0723974407, 0.9105199286)),
    "bt2020": ((0.6274038959, 0.3292830384, 0.0433130657), (0.0690972894, 0.9195403951, 0.0113623156),
               (0.0163914389, 0.0880133079, 0.8955952532)),
}
LUMA_YF = (0.220118, 0.692514, 0.087368)
LUMA_709 = (0.2126390059, 0.7151686788, 0.0721923154)


def _dot(a, b) -> float:
    return sum(x * y for x, y in zip(a, b))


def renofx_curve_ref(x: float, mult: float, start: float = 0.15, ramp: float = 1.0) -> float:
    if x <= start or mult <= 1.0:
        return x
    if x >= 1.0:
        return x * mult
    r, span = 1.0 - start, mult - start
    u = (x - start) / r
    t = min(4.0 * u, 1.0)
    onset = 1.0 if t >= 1.0 else 1.0 / (1.0 + 2.0 ** max(-500.0, min(500.0, (1.0 - 2.0 * t) / (t * (1.0 - t)))))
    return start + r * u / max(1.0 - (1.0 - r / span) * u ** (1.0 / ramp) * onset, r / span)


def renofx_nits_ref(lin: tuple, target: str, boost: float = 0.75, W: float = 203.0, P: float = 1207.0) -> float:
    """Rec.709 luminance in nits of one color at the factory start and ramp."""
    mult = P / W
    lifted = [renofx_curve_ref(_dot(row, lin), mult) for row in ITM_FROM_709]
    boosted = [_dot(row, lifted) for row in ITM_TO_709]
    y = _dot(LUMA_YF, lin)
    ref = [c * renofx_curve_ref(y, mult) / y for c in lin]
    origin = [_dot(row, ref) for row in TARGET_FROM_709[target]]
    delta = [_dot(row, [b - c for b, c in zip(boosted, ref)]) for row in TARGET_FROM_709[target]]
    eps = max(*origin, 1e-6) * 1e-5
    demand = max(-d / (max(o, 0.0) + eps) for o, d in zip(origin, delta))
    if demand > 0.0:
        zero = 1.0 - math.log2(1.0 + 2.0 ** 16.0) / 16.0
        limit = (1.0 - math.log2(1.0 + 2.0 ** max(-500.0, 16.0 * (1.0 - demand))) / 16.0 - zero) / (1.0 - zero)
        boosted = [c + (b - c) * limit / demand for b, c in zip(boosted, ref)]
    ratio = _dot(LUMA_YF, boosted) / y
    weight = boost / (1.0 + 0.35 * math.log2(max(ratio, 1.0)) ** 2)
    return W * _dot(LUMA_709, [c * ratio + (b - c * ratio) * weight for b, c in zip(boosted, lin)])


# Measured brightness of the two primaries that show what Color Range and the color boost do.
RENOFX_NITS: dict[str, float] = {
    "redNits": renofx_nits_ref((1.0, 0.0, 0.0), "displayP3"),
    "redStandardNits": renofx_nits_ref((1.0, 0.0, 0.0), "rec709"),
    "redNoBoostNits": renofx_nits_ref((1.0, 0.0, 0.0), "displayP3", boost=0.0),
    "blueP3Nits": renofx_nits_ref((0.0, 0.0, 1.0), "displayP3"),
    "blue2020Nits": renofx_nits_ref((0.0, 0.0, 1.0), "bt2020"),
}
RENOFX_EXACT: dict[str, int] = {
    "samples": 8 * 3 * (17 ** 3 - 17),  # 8 settings, 3 color ranges, every colored point of the cube
    "oogCount": 0, "hansLocalOk": 1, "maskOk": 1, "presetOk": 1}
RENOFX_KEYS = {"neutralMaxErr", "belowStartDelta", "colorMaxErr"} | set(RENOFX_NITS) | set(RENOFX_EXACT)


def half_trunc(val: float) -> float:
    packed = struct.pack("<e", val)
    bits = struct.unpack("<H", packed)[0]
    unpacked = struct.unpack("<e", struct.pack("<H", bits))[0]
    if unpacked > val and bits > 0:
        bits -= 1
        unpacked = struct.unpack("<e", struct.pack("<H", bits))[0]
    return unpacked


def mask_ref(s: float) -> float:
    """Displayed nits of 1207-nit white under UI mask coverage s, limited to 203 nits, as stored in FP16."""
    return 80.0 * half_trunc(((1.0 - s) * 1207.0 + s * cinf_rolloff_ref(1207.0, 203.0)) / 80.0)


def run_cmd(args: list[str], timeout_s: int = 180) -> tuple[int, str, str]:
    proc = subprocess.run(
        args,
        cwd=str(ROOT),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout_s,
    )
    return proc.returncode, proc.stdout, proc.stderr


def _reject_duplicate_keys(pairs: list) -> dict:
    keys = [k for k, _ in pairs]
    if len(keys) != len(set(keys)):
        raise ValueError("duplicate_json_key")
    return dict(pairs)


def _reject_constant(token: str):
    raise ValueError("non_finite_number:" + token)


def strict_loads(line: str):
    """One JSON value; duplicate object members and NaN / Infinity are errors."""
    return json.loads(line, object_pairs_hook=_reject_duplicate_keys, parse_constant=_reject_constant)


def is_finite_number(value) -> bool:
    if type(value) not in (int, float):
        return False
    try:
        return math.isfinite(value)
    except (OverflowError, ValueError):
        return False


def is_u32(value) -> bool:
    return type(value) is int and 0 <= value <= 0xFFFFFFFF


def is_bit(value) -> bool:
    return type(value) is int and value in (0, 1)


def parse_jsonl(stdout: str) -> tuple[list[dict], dict | None]:
    """Rows and summary for the cross-checks. A log with any malformed line yields nothing."""
    rows: list[dict] = []
    summary = None
    for line in stdout.splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            obj = strict_loads(line)
        except (ValueError, RecursionError, OverflowError):
            return [], None
        if not isinstance(obj, dict):
            return [], None
        if "summary" in obj:
            if set(obj.keys()) != SUMMARY_KEYS or obj.get("summary") is not True:
                return [], None
            summary = obj
        elif (
            set(obj.keys()) <= TEST_KEYS
            and isinstance(obj.get("test"), str)
            and isinstance(obj.get("status"), str)
            and ("actual" not in obj or is_finite_number(obj["actual"]))
        ):
            rows.append(obj)
        else:
            return [], None
    return rows, summary


def rule_holds(rule: tuple, actual, limit) -> bool:
    op = rule[0]
    if op == "u32_range":
        _, lo, hi, trusted_limit = rule
        return is_u32(actual) and is_u32(limit) and limit == trusted_limit and lo <= actual <= hi
    _, bound, trusted_limit = rule
    if op.startswith("u32_"):
        if not (is_u32(actual) and is_u32(limit)) or limit != trusted_limit:
            return False
        if op == "u32_eq":
            return actual == bound
        if op == "u32_ge":
            return actual >= bound
        if op == "u32_gt":
            return actual > bound
        return False
    if not (is_finite_number(actual) and is_finite_number(limit)) or limit != trusted_limit:
        return False
    if op == "eq":
        return actual == bound
    if op == "ge":
        return actual >= bound
    if op == "gt":
        return actual > bound
    if op == "pos_le":
        return 0.0 < actual <= bound
    if op == "pos_lt":
        return 0.0 < actual < bound
    return False


def validate_compound_metrics(name: str, row: dict) -> str | None:
    """Independent domain & predicate validation for all compound checks. Returns error string or None."""
    if name in BENCH_NAMES:
        m = row.get("metrics")
        if name == "bench_4k_tier2_hans_all":
            expected_keys = {"samples", "p50", "p95", "p99", "measureFailures", "flags", "hansDispatches"}
        else:
            expected_keys = {"samples", "p50", "p95", "p99", "measureFailures"}
        if not isinstance(m, dict) or set(m.keys()) != expected_keys:
            return "metrics_schema"
        if not is_u32(m["samples"]) or m["samples"] != 600:
            return "bench_samples"
        if not is_u32(m["measureFailures"]) or m["measureFailures"] != 0:
            return "bench_failures"
        p50, p95, p99 = m["p50"], m["p95"], m["p99"]
        if not (is_finite_number(p50) and is_finite_number(p95) and is_finite_number(p99)):
            return "bench_nonfinite"
        if not (0.0 < p50 <= p95 <= 3.0 and p95 <= p99 < 6.25):
            return "bench_percentiles"
        if not is_finite_number(row.get("actual")) or abs(p95 - row["actual"]) > 1e-4 or row["actual"] > p99:
            return "bench_p95_mismatch"
        if name == "bench_4k_tier2_hans_all":
            if not is_u32(m["flags"]) or m["flags"] != 207: # exact kFlagRcas|Denoise|Deband|MultiScale|LocalHighlights|OutputDither
                return "tier2_flags"
            if not is_u32(m["hansDispatches"]) or m["hansDispatches"] != 600:
                return "tier2_hans_dispatches"
        return None

    if name == "c2_quartic_pq_continuity_and_monotonic":
        keys = {"minDeltaNits", "d2Knee", "d2Peak", "topStepPq10", "strictMonotonic"}
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != keys:
            return "metrics_schema"
        if not (is_bit(m["strictMonotonic"]) and m["strictMonotonic"] == 1):
            return "c2_not_monotonic"
        first_step = 203.0 * ((1.0 / 10000.0) ** 2.2)
        if not (is_finite_number(m["minDeltaNits"]) and 0.0 < m["minDeltaNits"] <= first_step * 1.05):
            return "c2_min_delta"
        if not (is_finite_number(m["d2Knee"]) and 0.0 <= m["d2Knee"] < 1e-3):
            return "c2_d2_knee"
        if not (is_finite_number(m["d2Peak"]) and 0.0 <= m["d2Peak"] < 1e-3):
            return "c2_d2_peak"
        if not (is_finite_number(m["topStepPq10"]) and 5.0 <= m["topStepPq10"] <= 5.5):
            return "c2_top_step"
        return None

    if name == "margin_dimmer_cinfinity_rolloff":
        keys = {"belowKneeErr", "s180", "s250", "s500", "edgeAtPeak", "strictBelowCap"}
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != keys:
            return "metrics_schema"
        if not (is_bit(m["strictBelowCap"]) and m["strictBelowCap"] == 1):
            return "margin_not_below_cap"
        if not (is_finite_number(m["belowKneeErr"]) and 0.0 <= m["belowKneeErr"] <= 1e-4):
            return "margin_below_knee_err"
        s180, s250, s500, ep = m["s180"], m["s250"], m["s500"], m["edgeAtPeak"]
        if not all(is_finite_number(v) for v in (s180, s250, s500, ep)):
            return "margin_nonfinite"
        if not (s180 < s250 < s500 < ep < 203.0):
            return "margin_not_strict_rolloff"
        for val, ref_x in ((s180, 180.0), (s250, 250.0), (s500, 500.0), (ep, 1207.0)):
            if abs(val - cinf_rolloff_ref(ref_x, 203.0)) > 1.0:
                return f"margin_ref_err_{int(ref_x)}"
        return None

    if name == "emissive_yf_lift_hue_preserving":
        keys = {"samples", "neutralDiff", "baseRedNits", "liftedRedNits", "maxHueDriftDeg", "maxOutNits"}
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != keys:
            return "metrics_schema"
        if not is_u32(m["samples"]) or m["samples"] != 4249:
            return "lift_samples"
        if not (is_finite_number(m["neutralDiff"]) and 0.0 <= m["neutralDiff"] <= 1e-4):
            return "lift_neutral_diff"
        if not (is_finite_number(m["baseRedNits"]) and 150.0 <= m["baseRedNits"] <= 220.0):
            return "lift_base_red"
        if not (is_finite_number(m["liftedRedNits"]) and m["baseRedNits"] + 1.0 < m["liftedRedNits"] <= 300.0):
            return "lift_no_boost"
        if not (is_finite_number(m["maxHueDriftDeg"]) and 0.0 < m["maxHueDriftDeg"] <= 0.1):
            return "lift_hue_drift"
        if not (is_finite_number(m["maxOutNits"]) and 1000.0 <= m["maxOutNits"] <= 1207.0):
            return "lift_max_out"
        return None

    if name == "gamut_p3_hyperbolic_headroom_and_guard":
        keys = {"samples", "neg709Count", "p3OutOfGamut", "storedChannelMin", "maxHueDriftDeg", "monotoneSteps", "nanCount"}
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != keys:
            return "metrics_schema"
        if not is_u32(m["samples"]) or m["samples"] != 4249:
            return "p3_samples"
        if not is_u32(m["neg709Count"]) or not (1 <= m["neg709Count"] <= m["samples"]):
            return "p3_no_neg709"
        if not is_u32(m["p3OutOfGamut"]) or m["p3OutOfGamut"] != 0:
            return "p3_out_of_gamut"
        if not is_u32(m["nanCount"]) or m["nanCount"] != 0:
            return "p3_nan"
        if not (is_bit(m["monotoneSteps"]) and m["monotoneSteps"] == 1):
            return "p3_not_monotone"
        if not (is_finite_number(m["storedChannelMin"]) and m["storedChannelMin"] == 0.0):
            return "p3_stored_min_nonzero"
        if not (is_finite_number(m["maxHueDriftDeg"]) and 0.0 < m["maxHueDriftDeg"] <= 0.2):
            return "p3_hue_drift"
        return None

    if name == "hans_local_highlights_and_margin_order":
        keys = {"flatWhiteNits", "sparkNits", "edgeHansOnlyNits", "edgeDimmerOnlyNits", "edgeBothNits"}
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != keys:
            return "metrics_schema"
        fw, sp, eh, ed, eb = m["flatWhiteNits"], m["sparkNits"], m["edgeHansOnlyNits"], m["edgeDimmerOnlyNits"], m["edgeBothNits"]
        if not all(is_finite_number(v) for v in (fw, sp, eh, ed, eb)):
            return "hans_nonfinite"
        if not (1150.0 < sp <= 1210.0 and 200.0 < fw < 700.0 and 200.0 < eh < 700.0 and
                150.0 < ed < 203.0 and 150.0 < eb < 203.0 and eb < eh - 100.0 and eb <= ed + 0.5):
            return "hans_order_fail"
        return None

    if name == "specular_blowout_and_dither_black_exact":
        keys = {"blowoutChromaDrop", "blowoutMaxYfErr", "blackMax", "ditherBinsFilled",
                "ditherMinPq10", "ditherMaxPq10", "ditherMeanPq10", "ditherMaxAbsPq10", "falseColorDiffPixels"}
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != keys:
            return "metrics_schema"
        if not (is_finite_number(m["blowoutChromaDrop"]) and 0.05 < m["blowoutChromaDrop"] < 1.0):
            return "blowout_chroma"
        if not (is_finite_number(m["blowoutMaxYfErr"]) and 0.0 <= m["blowoutMaxYfErr"] <= 0.5):
            return "blowout_yf_err"
        if not (is_finite_number(m["blackMax"]) and m["blackMax"] == 0.0):
            return "dither_black_nonzero"
        if not (is_u32(m["ditherBinsFilled"]) and m["ditherBinsFilled"] == 10):
            return "dither_bins"
        if not (is_finite_number(m["ditherMinPq10"]) and -0.55 <= m["ditherMinPq10"] < -0.25):
            return "dither_min"
        if not (is_finite_number(m["ditherMaxPq10"]) and 0.25 < m["ditherMaxPq10"] <= 0.55):
            return "dither_max"
        if not (is_finite_number(m["ditherMeanPq10"]) and abs(m["ditherMeanPq10"]) < 0.02):
            return "dither_mean"
        if not (is_finite_number(m["ditherMaxAbsPq10"]) and 0.25 < m["ditherMaxAbsPq10"] <= 0.55):
            return "dither_max_abs"
        if abs(max(abs(m["ditherMinPq10"]), abs(m["ditherMaxPq10"])) - m["ditherMaxAbsPq10"]) > 1e-4:
            return "dither_extrema_mismatch"
        if not (is_u32(m["falseColorDiffPixels"]) and m["falseColorDiffPixels"] == 0):
            return "dither_false_color"
        return None

    if name == "display_starters_oled_miniled_and_presets_v3":
        keys = {"preservedPeak", "preservedPaper", "miniLedDimmer", "miniLedAdapt", "miniLedAplFloor",
                "oledDimmer", "oledAdapt", "refZeroExtras", "v1Loaded", "v2Loaded", "v3RoundTrip", "badRejected"}
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != keys:
            return "metrics_schema"
        if not (is_finite_number(m["preservedPeak"]) and m["preservedPeak"] == 950.0 and
                is_finite_number(m["preservedPaper"]) and m["preservedPaper"] == 165.0):
            return "starter_calibration"
        if not (is_bit(m["miniLedDimmer"]) and m["miniLedDimmer"] == 1 and
                is_bit(m["miniLedAdapt"]) and m["miniLedAdapt"] == 1 and
                is_finite_number(m["miniLedAplFloor"]) and abs(m["miniLedAplFloor"] - 0.35) < 1e-4):
            return "starter_miniled"
        if not (is_bit(m["oledDimmer"]) and m["oledDimmer"] == 0 and
                is_bit(m["oledAdapt"]) and m["oledAdapt"] == 0):
            return "starter_oled"
        if not all(is_bit(m[k]) and m[k] == 1 for k in ("refZeroExtras", "v1Loaded", "v2Loaded", "v3RoundTrip")):
            return "starter_flags"
        if not (is_u32(m["badRejected"]) and m["badRejected"] == 11):
            return "starter_bad_rejected"
        return None

    if name == "renofx_itm_curve_and_gamut":
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != RENOFX_KEYS:
            return "metrics_schema"
        for key, want in RENOFX_EXACT.items():
            if not (is_u32(m[key]) and m[key] == want):
                return f"renofx_{key}"
        if not all(is_finite_number(m[key]) for key in RENOFX_KEYS):
            return "renofx_nonfinite"
        # FP16 storage alone costs up to 0.625 nit near white, so an error of exactly zero was never measured.
        if not 0.0 < m["neutralMaxErr"] <= 0.75:
            return "renofx_neutralMaxErr"
        if m["belowStartDelta"] != 0.0:
            return "renofx_belowStartDelta"
        if not 0.0 < m["colorMaxErr"] <= 1.5:
            return "renofx_colorMaxErr"
        for key, want in RENOFX_NITS.items():
            if abs(m[key] - want) > 0.25:
                return f"renofx_{key}"
        if not (m["redNits"] > 60.0 and m["redStandardNits"] < 45.0):
            return "renofx_red_not_lifted"
        if not m["blue2020Nits"] > m["blueP3Nits"] + 10.0:
            return "renofx_color_range_ignored"
        return None

    if name in LEARN_EXACT_METRICS:
        exact, measured = LEARN_EXACT_METRICS[name], LEARN_MEASURED_RANGES[name]
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != set(exact) | set(measured):
            return "metrics_schema"
        for key, want in exact.items():
            if not (is_u32(m[key]) and m[key] == want):
                return f"learn_{key}"
        for key, (lo, hi, lo_allowed) in measured.items():
            if not is_finite_number(m[key]) or not (lo < m[key] <= hi or (lo_allowed and m[key] == lo)):
                return f"learn_{key}"
        return None

    if name in MASK_EXACT_METRICS:
        exact = MASK_EXACT_METRICS[name]
        measured = MASK_MEASURED_KEYS[name]
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != set(exact) | set(measured):
            return "metrics_schema"
        for key, want in exact.items():
            if not (is_u32(m[key]) and m[key] == want):
                return f"mask_{key}"
        if not all(is_finite_number(m[key]) for key in measured):
            return "mask_nonfinite"
        if name == "ui_mask_gpu_rolloff":
            for key, s in (("fullNits", 1.0), ("grayNits", 128.0 / 255.0), ("bothNits", 128.0 / 255.0),
                           ("invertedNits", 127.0 / 255.0), ("inactiveNits", 0.0)):
                if not (m[key] > 0.0 and abs(m[key] - mask_ref(s)) <= 0.75):
                    return f"mask_{key}"
            if abs(m["grayNits"] - m["bothNits"]) > 0.75:
                return "mask_overlap_not_max"
            if m["belowKneeDelta"] != 0.0:
                return "mask_belowKneeDelta"
        elif name == "ui_mask_preview_and_shots":
            dimmed = 0.45 * mask_ref(1.0)
            for key, want in (("tintR", dimmed), ("tintG", dimmed + 0.55 * 203.0), ("tintB", dimmed + 0.55 * 203.0)):
                if not (m[key] > 0.0 and abs(m[key] - want) <= 0.5):
                    return f"mask_{key}"
        elif name == "ui_mask_live_repaint":
            # At most a few presents can happen in the two seconds each step is given.
            if not (is_u32(m["minPresentDelta"]) and 1 <= m["minPresentDelta"] <= 1000):
                return "mask_minPresentDelta"
        return None

    if name == "gpu_gamut_17cubed_hue_drift":
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != {"samples", "negScrgb", "maxHueDriftDeg"}:
            return "metrics_schema"
        if not is_u32(m["samples"]) or not (500 < m["samples"] <= 4249):
            return "gamut_samples"
        if not is_bit(m["negScrgb"]) or m["negScrgb"] != 1:
            return "gamut_neg_scrgb"
        drift = m["maxHueDriftDeg"]
        if not is_finite_number(drift) or not (0.0 < drift <= 0.5) or not is_finite_number(row.get("actual")) or abs(drift - row["actual"]) > 1e-3:
            return "gamut_drift"
        return None

    if name == "n7_topmost_boundary_placement":
        keys = {"setup", "insertAfterPrev", "shown", "adjacent", "nonTopmost"}
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != keys:
            return "metrics_schema"
        if not all(is_bit(m[k]) and m[k] == 1 for k in keys):
            return "n7_flags"
        return None

    if name == "analysis_split_measures_clean_hdr":
        keys = {"meanOff", "meanSplit", "meanGate", "meanHeat", "maxMeanSpread", "cleanShotMatch"}
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != keys:
            return "metrics_schema"
        vals = [m["meanOff"], m["meanSplit"], m["meanGate"], m["meanHeat"]]
        spread = m["maxMeanSpread"]
        if not (all(is_finite_number(v) and abs(v - 1206.875) <= 0.05 for v in vals) and is_finite_number(spread)):
            return "clean_means_domain"
        real_spread = max(vals) - min(vals)
        if spread < 0.0 or spread > 1e-3 or real_spread > 1e-3 or abs(spread - real_spread) > 1e-3:
            return "clean_means_spread"
        if not is_bit(m["cleanShotMatch"]) or m["cleanShotMatch"] != 1:
            return "clean_shot_match"
        return None

    if name == "deband_flat_exact_and_grain_gate_zero":
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != {"flatCode", "flatExact", "flatGate", "grainGate"}:
            return "metrics_schema"
        if not (is_finite_number(m["flatCode"]) and m["flatCode"] == 100.0):
            return "deband_flat_code"
        if not is_bit(m["flatExact"]) or m["flatExact"] != 1:
            return "deband_flat_exact"
        if not (is_finite_number(m["flatGate"]) and 0.99 < m["flatGate"] <= 1.00001):
            return "deband_flat_gate"
        if not (is_finite_number(m["grainGate"]) and m["grainGate"] == 0.0):
            return "deband_grain_gate"
        return None

    if name in ("smoke_helper_footprint", "smoke_helper_resized_footprint"):
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != {"outerW", "outerH", "clientW", "clientH", "inCorner"}:
            return "metrics_schema"
        if not (is_u32(m["outerW"]) and 1 <= m["outerW"] <= 192):
            return "helper_outer_w"
        if not (is_u32(m["outerH"]) and 1 <= m["outerH"] <= 96):
            return "helper_outer_h"
        exp_cw, exp_ch = (96, 32) if name == "smoke_helper_footprint" else (112, 40)
        if not (is_u32(m["clientW"]) and m["clientW"] == exp_cw and is_u32(m["clientH"]) and m["clientH"] == exp_ch):
            return "helper_client_size"
        if m["outerW"] < m["clientW"] or m["outerH"] < m["clientH"]:
            return "helper_outer_smaller_than_client"
        if not is_bit(m["inCorner"]) or m["inCorner"] != 1:
            return "helper_in_corner"
        return None

    if name == "smoke_split_preview":
        keys = {"lr", "lg", "lb", "rr", "rg", "rb", "expSdr", "expHdr"}
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != keys:
            return "metrics_schema"
        if not all(is_finite_number(m[k]) for k in keys):
            return "split_nonfinite"
        exp_smoke_sdr = 203.0 * ((224.0 / 255.0) ** 2.2) / 80.0
        exp_smoke_hdr = tone_ref(224.0, "smoothPQ", 203.0, 1207.0) / 80.0
        es, eh = m["expSdr"], m["expHdr"]
        if abs(es - exp_smoke_sdr) > 1e-4 or abs(eh - exp_smoke_hdr) > 1e-4:
            return "split_expected_mismatch"
        if any(abs(m[k] - exp_smoke_sdr) >= 0.02 for k in ("lr", "lg", "lb")):
            return "split_left_tol"
        if any(abs(m[k] - exp_smoke_hdr) >= 0.02 for k in ("rr", "rg", "rb")):
            return "split_right_tol"
        if (m["rr"] - m["lr"]) <= 0.2:
            return "split_separation"
        return None

    if name == "smoke_cross_process_hit":
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != {"localHit", "remoteHit"}:
            return "metrics_schema"
        if not (is_bit(m["localHit"]) and m["localHit"] == 1 and is_bit(m["remoteHit"]) and m["remoteHit"] == 1):
            return "hit_flags"
        return None

    if name == "smoke_suspend_resets_ready":
        flags = ("suspended", "hidden", "readyCleared", "resumedVisible")
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != set(flags) | {"resumePresentsDelta"}:
            return "metrics_schema"
        if not all(is_bit(m[k]) and m[k] == 1 for k in flags):
            return "suspend_flags"
        if not is_u32(m["resumePresentsDelta"]) or not (1 <= m["resumePresentsDelta"] <= 400):
            return "resume_presents_delta"
        return None

    if name == "smoke_dda_oracle_matches":
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != {"matches", "iterations"}:
            return "metrics_schema"
        if not (is_u32(m["matches"]) and is_u32(m["iterations"])):
            return "dda_types"
        if not (5 <= m["iterations"] <= 250):
            return "dda_iterations_range"
        if not (5 <= m["matches"] <= m["iterations"]):
            return "dda_matches_gt_iterations"
        if not (is_u32(row.get("actual")) and m["matches"] == row["actual"]):
            return "dda_actual_mismatch"
        return None

    if name == "smoke_foreground_policy_input":
        m = row.get("metrics")
        if not isinstance(m, dict) or set(m.keys()) != {"policyMode"}:
            return "metrics_schema"
        if type(m["policyMode"]) is not str or m["policyMode"] not in {"pinned_helper", "real_foreground"}:
            return "policy_mode"
        return None

    return None


# UI mask rows: metrics with one accepted value, and the measured ones checked against formulas above.
MASK_EXACT_METRICS: dict[str, dict[str, int]] = {
    "ui_mask_decode_and_containment": {
        "validGroups": 6, "rejectedGroups": 12, "gray": 128, "red": 54, "green": 182, "blue": 18,
        "halfAlpha": 128, "transparent": 0, "escapedReads": 0},
    "ui_mask_gpu_rolloff": {"uvGroups": 3, "fallbackOk": 1},
    "ui_mask_preview_and_shots": {
        "routes": 4, "cleanDiff": 0, "includedDiff": 0, "meterDiff": 0, "rawDiff": 0, "bypassDiff": 0},
    "ui_mask_preset_v4": {
        "legacyVersions": 3, "rejectedGroups": 8, "starters": 3, "roundTrip": 1, "missingRetained": 1,
        "baselineOk": 1, "privateDefault": 1},
    "ui_mask_live_repaint": {
        "steps": 6, "contentUploads": 3, "freshDelta": 0, "generationDelta": 0, "hides": 0, "staleCommits": 0},
}
MASK_MEASURED_KEYS: dict[str, tuple[str, ...]] = {
    "ui_mask_decode_and_containment": (),
    "ui_mask_gpu_rolloff": ("fullNits", "grayNits", "bothNits", "invertedNits", "inactiveNits", "belowKneeDelta"),
    "ui_mask_preview_and_shots": ("tintR", "tintG", "tintB"),
    "ui_mask_preset_v4": (),
    "ui_mask_live_repaint": ("minPresentDelta",),
}


# Learn HUD rows: one accepted value, or (lowest, highest, lowest itself allowed). A time, a rate or a storage
# error of exactly zero was never measured; a share of wrongly masked scenery may well be zero.
LEARN_EXACT_METRICS: dict[str, dict[str, int]] = {
    "hud_learner_algorithm_and_gates": {
        "samples": 60, "excludedMax": 0, "keptMin": 255, "mergeDiff": 0, "stillRefused": 1, "flashRefused": 1,
        "fadeRefused": 1, "cutRefused": 1, "sidewaysAdvice": 1, "verticalAdvice": 1, "recovered": 1},
    "hud_learner_io_and_live_pipeline": {
        "saved": 2, "refused": 6, "leftovers": 0, "roundTripDiff": 0, "pngDepth": 8, "pngColor": 0, "idleDispatches": 0,
        "ringDepth": 3, "outputDiff": 0, "cleanShotDiff": 0, "guarded": 2, "aborts": 7, "settingsTouched": 0,
        "filesBeforeSave": 0, "frameCb": 224},
}
LEARN_MEASURED_RANGES: dict[str, dict[str, tuple[float, float, bool]]] = {
    "hud_learner_algorithm_and_gates": {
        "brightRecall": (0.90, 1.0, True), "glassRecall": (0.90, 1.0, True), "textRecall": (0.90, 1.0, True),
        "changingRecall": (0.95, 1.0, True), "worldFalse": (0.0, 0.03, True), "gentleFalse": (0.0, 0.03, True),
        "gentleRecall": (0.90, 1.0, True), "rebuildMs": (0.0, 20.0, False)},
    "hud_learner_io_and_live_pipeline": {"tapMaxErr": (0.0, 0.001, False), "samplesPerSecond": (5.0, 15.5, False)},
}


# Rows that get every one-change forgery below, in the synthetic runs and in the real log.
FORGED_ROWS: dict[str, tuple[frozenset[str], frozenset[str]]] = {
    **{name: (frozenset(exact), frozenset(MASK_MEASURED_KEYS[name])) for name, exact in MASK_EXACT_METRICS.items()},
    "renofx_itm_curve_and_gamut": (frozenset(RENOFX_EXACT), frozenset(RENOFX_KEYS - set(RENOFX_EXACT))),
    **{name: (frozenset(exact), frozenset(LEARN_MEASURED_RANGES[name])) for name, exact in LEARN_EXACT_METRICS.items()},
}


def row_forgeries(row: dict) -> list[tuple[str, dict]]:
    """One-change forgeries of a valid UI mask, RenoFX ITM or Learn HUD row. Every one of them must be rejected."""
    name, good = row["test"], row["metrics"]
    out: list[tuple[str, dict]] = []

    def with_metric(label: str, key: str, value) -> None:
        out.append((label, dict(row, metrics=dict(good, **{key: value}))))

    out.append(("no_metrics", {k: v for k, v in row.items() if k != "metrics"}))
    out.append(("skipped", dict(row, status="skip")))
    out.append(("zero_actual", dict(row, actual=0)))
    out.append(("bool_actual", dict(row, actual=True)))
    out.append(("changed_limit", dict(row, limit=2)))
    with_metric("extra_key", "extra", 1)
    for key in good:
        out.append((f"missing_{key}", dict(row, metrics={k: v for k, v in good.items() if k != key})))
        for label, value in (("bool", True), ("bool_false", False), ("text", str(good[key])), ("null", None), ("list", [good[key]]),
                             ("nan", float("nan")), ("infinite", float("inf")), ("negative", -1), ("u32_max", 0xFFFFFFFF),
                             ("huge", 10 ** 350)):
            with_metric(f"{label}_{key}", key, value)
        if key in FORGED_ROWS[name][0]:
            with_metric(f"off_by_one_{key}", key, good[key] + 1)
            with_metric(f"float_{key}", key, float(good[key]))
    twice = (1.0 - 128.0 / 255.0) * mask_ref(0.5) + 128.0 / 255.0 * cinf_rolloff_ref(mask_ref(0.5), 203.0)
    targeted = {
        "ui_mask_decode_and_containment": [
            ("alpha_applied_twice", "halfAlpha", 64), ("outside_file_read", "escapedReads", 1),
            ("reparse_file_accepted", "rejectedGroups", 11)],
        "ui_mask_gpu_rolloff": [
            ("dimmer_off", "fullNits", 1206.875), ("fallback_inverted", "inactiveNits", mask_ref(1.0)),
            ("hard_clamp", "fullNits", 203.0), ("limited_twice", "bothNits", twice), ("dark_changed", "belowKneeDelta", 0.25)],
        "ui_mask_preview_and_shots": [
            ("tint_on_clean_shot", "cleanDiff", 36864), ("tint_missing_from_included_shot", "includedDiff", 36864),
            ("tint_measured", "meterDiff", 512), ("before_changed", "rawDiff", 1), ("bypass_leak", "bypassDiff", 1),
            ("tint_absent", "tintG", 0.45 * mask_ref(1.0))],
        "ui_mask_preset_v4": [
            ("version_dropped", "legacyVersions", 2), ("reference_lost", "missingRetained", 0),
            ("shipped_default_changed", "privateDefault", 0), ("baseline_moved", "baselineOk", 0)],
        "ui_mask_live_repaint": [
            ("no_present", "minPresentDelta", 0), ("fresh_frame", "freshDelta", 1), ("stale_upload", "staleCommits", 1),
            ("new_generation", "generationDelta", 1), ("overlay_hidden", "hides", 1)],
        "renofx_itm_curve_and_gamut": [
            ("neutral_error_over", "neutralMaxErr", 0.76), ("neutral_error_unmeasured", "neutralMaxErr", 0.0),
            ("changed_below_start", "belowStartDelta", 0.0001), ("color_error_over", "colorMaxErr", 1.51),
            ("color_error_unmeasured", "colorMaxErr", 0.0), ("red_not_lifted", "redNits", RENOFX_NITS["redStandardNits"]),
            ("red_range_ignored", "redStandardNits", RENOFX_NITS["redNits"]),
            ("boost_changes_brightness", "redNoBoostNits", RENOFX_NITS["redStandardNits"]),
            ("blue_range_ignored", "blue2020Nits", RENOFX_NITS["blueP3Nits"]),
            ("blue_p3_too_bright", "blueP3Nits", RENOFX_NITS["blue2020Nits"]), ("one_out_of_gamut", "oogCount", 1),
            ("grid_not_covered", "samples", 4896), ("local_highlights_ignored", "hansLocalOk", 0),
            ("mask_ignored", "maskOk", 0), ("preset_broken", "presetOk", 0)],
        "hud_learner_algorithm_and_gates": [
            ("hud_missed", "brightRecall", 0.899), ("glass_missed", "glassRecall", 0.5), ("letters_missed", "textRecall", 0.0),
            ("recall_over_one", "brightRecall", 1.01), ("interior_hollow", "changingRecall", 0.19), ("scenery_masked", "worldFalse", 0.031),
            ("passing_edge_masked", "gentleFalse", 0.23), ("timid_sweep_useless", "gentleRecall", 0.89), ("still_camera_learned", "stillRefused", 0),
            ("flash_learned", "flashRefused", 0), ("fade_learned", "fadeRefused", 0), ("cut_learned", "cutRefused", 0),
            ("one_direction_enough", "sidewaysAdvice", 0), ("removed_area_kept", "excludedMax", 255), ("letters_gray", "keptMin", 254),
            ("old_mask_lost", "mergeDiff", 1), ("rebuild_slow", "rebuildMs", 20.5), ("rebuild_unmeasured", "rebuildMs", 0.0)],
        "hud_learner_io_and_live_pipeline": [
            ("temp_file_left", "leftovers", 1), ("junction_followed", "refused", 5), ("bytes_changed", "roundTripDiff", 1),
            ("rgb_png", "pngColor", 2), ("cost_while_idle", "idleDispatches", 1), ("sampling_changes_picture", "outputDiff", 1),
            ("draft_in_clean_shot", "cleanShotDiff", 36864), ("app_folder_used", "guarded", 1), ("abort_kept_memory", "aborts", 6),
            ("draft_became_setting", "settingsTouched", 1), ("saved_before_review", "filesBeforeSave", 1), ("constants_grew", "frameCb", 240),
            ("filtered_source", "tapMaxErr", 0.02), ("tap_unmeasured", "tapMaxErr", 0.0), ("sampled_every_frame", "samplesPerSecond", 60.0),
            ("never_sampled", "samplesPerSecond", 0.0)],
    }
    for label, key, value in targeted[name]:
        with_metric(label, key, value)
    return out


def _parse_and_split_jsonl(stdout: str) -> tuple[list[dict] | None, dict | None, str | None]:
    rows: list[dict] = []
    for line in stdout.splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            obj = strict_loads(line)
        except (ValueError, RecursionError, OverflowError) as exc:
            return None, None, "duplicate_json_key" if "duplicate_json_key" in str(exc) else "non_json_line"
        if not isinstance(obj, dict):
            return None, None, "non_object_line"
        rows.append(obj)
    summaries = [i for i, r in enumerate(rows) if "summary" in r]
    if len(summaries) != 1 or summaries[0] != len(rows) - 1 or rows[-1].get("summary") is not True:
        return None, None, "summary_not_single_and_terminal"
    summary = rows.pop()
    if set(summary.keys()) != SUMMARY_KEYS:
        return None, None, "summary_extra_or_missing_keys"
    for key in ("run", "failed", "skipped", "errorCount"):
        if not is_u32(summary.get(key)):
            return None, None, f"summary_field_{key}"
    for r in rows:
        if "summary" in r or not (set(r.keys()) <= TEST_KEYS):
            return None, None, "bad_test_row_schema"
        if "detail" in r and type(r["detail"]) is not str:
            return None, None, "bad_detail_type"
        if "metrics" in r and not isinstance(r["metrics"], dict):
            return None, None, "bad_metrics_type"
        if not (isinstance(r.get("test"), str) and isinstance(r.get("status"), str)):
            return None, None, "bad_test_or_status_type"
    return rows, summary, None


def validate_selftest_oracles(rows: list[dict]) -> list[str]:
    info_map = {r["test"]: r for r in rows if r.get("status") == "info"}
    if set(info_map.keys()) != SELFTEST_ALLOWED_INFO:
        return ["oracle_set_mismatch"]
    for name, r in info_map.items():
        if not (is_u32(r.get("limit")) and r["limit"] == 0 and is_finite_number(r.get("actual"))):
            return [f"oracle_schema:{name}"]
    codes = [0.0, 1.0, 8.0, 127.5, 128.0, 192.0, 224.0, 252.0, 253.0, 254.0, 255.0]
    for idx, c in enumerate(codes):
        epq = tone_ref(c, "smoothPQ")
        era = tone_ref(c, "rational")
        if abs(info_map[f"oracle_smooth_pq_code_{idx}"]["actual"] - epq) >= 1e-4:
            return [f"oracle_smooth_pq_err:{idx}"]
        if abs(info_map[f"oracle_rational_code_{idx}"]["actual"] - era) >= 1e-4:
            return [f"oracle_rational_err:{idx}"]
    exp_mean = 7.9012742518519
    if abs(info_map["oracle_twosum_4k_mean"]["actual"] - exp_mean) >= 2e-6:
        return ["oracle_twosum_4k_mean_err"]
    return []


def validate_cross_row_invariants(rows: list[dict]) -> list[str]:
    """Cross-row checks binding Tier 2 benchmark timings independently against ITM-only and default-all."""
    by_name = {r.get("test"): r for r in rows if r.get("status") == "pass"}
    t2 = by_name.get("bench_4k_tier2_hans_all")
    itm = by_name.get("bench_4k_itm_only")
    dfl = by_name.get("bench_4k_default_all")
    if not t2 or not itm:
        return []
    m2 = t2.get("metrics")
    mi = itm.get("metrics")
    if not (isinstance(m2, dict) and isinstance(mi, dict)):
        return []
    if not all(is_finite_number(m2.get(k)) and is_finite_number(mi.get(k)) for k in ("p50", "p95", "p99")):
        return []
    if (m2["p50"], m2["p95"], m2["p99"]) == (mi["p50"], mi["p95"], mi["p99"]):
        return ["tier2_timings_copied_from_itm_only"]
    if m2["p50"] <= mi["p50"]:
        return ["tier2_p50_not_above_itm_only"]
    if dfl is not None:
        md = dfl.get("metrics")
        if isinstance(md, dict) and all(is_finite_number(md.get(k)) for k in ("p50", "p95", "p99")):
            if m2["p50"] <= md["p50"]:
                return ["tier2_p50_not_above_default_all"]
    return []


def validate_run(rc: int, stdout: str, rules: dict[str, tuple],
                 allowed_info: frozenset[str] | None = None) -> list[str]:
    """Strict acceptance of a JSON-lines test run. Returns the problems found (empty = accepted)."""
    rows, summary, parse_err = _parse_and_split_jsonl(stdout)
    if parse_err is not None or rows is None or summary is None:
        return [parse_err or "parse_error"]
    if allowed_info is None:
        allowed_info = SELFTEST_ALLOWED_INFO if rules is SELFTEST_RULES else SMOKE_ALLOWED_INFO

    problems: list[str] = []
    names = [r["test"] for r in rows]
    if len(names) != len(set(names)):
        problems.append("duplicate_test_name")
    if any(r["status"] not in {"pass", "fail", "info", "skip"} for r in rows):
        problems.append("unknown_status")
    bad_info = [r["test"] for r in rows if r["status"] == "info" and r["test"] not in allowed_info]
    if bad_info:
        problems.append("unexpected_info:" + ",".join(bad_info[:3]))
    if rules is SELFTEST_RULES:
        problems.extend(validate_selftest_oracles(rows))
    bad_metric_rows = [r["test"] for r in rows if "metrics" in r and (
        r["status"] != "pass" or r["test"] not in COMPOUND_METRIC_TESTS or r["test"] not in rules)]
    if bad_metric_rows:
        problems.append("unexpected_metrics:" + ",".join(bad_metric_rows[:3]))
    bare = [r["test"] for r in rows if r["status"] != "skip"
            and not (is_finite_number(r.get("actual")) and is_finite_number(r.get("limit")))]
    if bare:
        problems.append("missing_numeric_evidence:" + ",".join(bare[:3]))
    judged = {r["test"]: r["status"] for r in rows if r["status"] in {"pass", "fail"}}
    missing = [n for n in rules if judged.get(n) != "pass"]
    if missing:
        problems.append("required_missing_or_failed:" + ",".join(missing[:3]))
    broken = [r["test"] for r in rows if r["status"] == "pass" and r["test"] in rules
              and not rule_holds(rules[r["test"]], r.get("actual"), r.get("limit"))]
    if broken:
        problems.append("predicate_violation:" + ",".join(broken[:3]))
    bad_metrics = []
    for r in rows:
        if r["status"] == "pass" and r["test"] in rules:
            merr = validate_compound_metrics(r["test"], r)
            if merr is not None:
                bad_metrics.append(f"{r['test']}:{merr}")
    if bad_metrics:
        problems.append("metrics_violation:" + ",".join(bad_metrics[:3]))
    if rules is SELFTEST_RULES:
        problems.extend(validate_cross_row_invariants(rows))
    unexpected = sorted(n for n in judged if n not in rules)
    if unexpected:
        problems.append("unexpected_check:" + ",".join(unexpected[:3]))
    if summary["run"] != len(judged) or summary["run"] < len(rules):
        problems.append(f"run_count:{summary['run']}")
    if summary["failed"] != 0 or any(r["status"] == "fail" for r in rows):
        problems.append("failed_nonzero")
    if summary["skipped"] != 0 or any(r["status"] == "skip" for r in rows):
        problems.append("skipped_nonzero")
    if summary["errorCount"] != 0:
        problems.append("errorCount_nonzero")
    if rc != 0:
        problems.append(f"exit_code:{rc}")
    return problems


def validate_failure_control(rc: int, stdout: str) -> list[str]:
    """Strict acceptance of --selftest-fail-fixture negative control."""
    rows, summary, parse_err = _parse_and_split_jsonl(stdout)
    if parse_err is not None or rows is None or summary is None:
        return [parse_err or "parse_error"]
    problems: list[str] = []
    if rc != 1:
        problems.append(f"exit_code:{rc}")
    names = [r["test"] for r in rows]
    if len(names) != len(set(names)):
        problems.append("duplicate_test_name")
    if any(r["status"] not in {"pass", "fail", "info", "skip"} for r in rows):
        problems.append("unknown_status")
    bad_info = [r["test"] for r in rows if r["status"] == "info" and r["test"] not in SELFTEST_ALLOWED_INFO]
    if bad_info:
        problems.append("unexpected_info:" + ",".join(bad_info[:3]))
    problems.extend(validate_selftest_oracles(rows))
    bad_metric_rows = [r["test"] for r in rows if "metrics" in r and (
        r["status"] != "pass" or r["test"] not in COMPOUND_METRIC_TESTS or r["test"] not in SELFTEST_RULES)]
    if bad_metric_rows:
        problems.append("unexpected_metrics:" + ",".join(bad_metric_rows[:3]))
    bare = [r["test"] for r in rows if r["status"] != "skip"
            and not (is_finite_number(r.get("actual")) and is_finite_number(r.get("limit")))]
    if bare:
        problems.append("missing_numeric_evidence:" + ",".join(bare[:3]))
    fail_rows = [r for r in rows if r["status"] == "fail"]
    if len(fail_rows) != 1 or summary["failed"] != 1:
        problems.append("failed_count_not_one")
    else:
        fr = fail_rows[0]
        if (fr["test"] != "deliberate_failure_fixture" or
                not (is_bit(fr.get("actual")) and fr["actual"] == 1) or
                not (is_u32(fr.get("limit")) and fr["limit"] == 0) or
                "metrics" in fr):
            problems.append("invalid_deliberate_failure_row")
    if summary["skipped"] != 0 or any(r["status"] == "skip" for r in rows):
        problems.append("skipped_nonzero")
    if summary["errorCount"] != 0:
        problems.append("errorCount_nonzero")
    judged = {r["test"]: r["status"] for r in rows if r["status"] in {"pass", "fail"}}
    expected_judged = set(SELFTEST_RULES) | {"deliberate_failure_fixture"}
    if set(judged.keys()) != expected_judged:
        problems.append("unexpected_or_missing_judged_rows")
    missing = [n for n in SELFTEST_RULES if judged.get(n) != "pass"]
    if missing:
        problems.append("required_missing_or_failed:" + ",".join(missing[:3]))
    broken = [r["test"] for r in rows if r["status"] == "pass" and r["test"] in SELFTEST_RULES
              and not rule_holds(SELFTEST_RULES[r["test"]], r.get("actual"), r.get("limit"))]
    if broken:
        problems.append("predicate_violation:" + ",".join(broken[:3]))
    bad_metrics = []
    for r in rows:
        if r["status"] == "pass" and r["test"] in SELFTEST_RULES:
            merr = validate_compound_metrics(r["test"], r)
            if merr is not None:
                bad_metrics.append(f"{r['test']}:{merr}")
    if bad_metrics:
        problems.append("metrics_violation:" + ",".join(bad_metrics[:3]))
    problems.extend(validate_cross_row_invariants(rows))
    if summary["run"] != len(SELFTEST_RULES) + 1:
        problems.append(f"run_count:{summary['run']}")
    return problems


def _passing_value(rule: tuple):
    op = rule[0]
    if op == "u32_range":
        return int(rule[1])
    bound = rule[1]
    if op == "u32_gt":
        return int(bound) + 1
    if op.startswith("u32_"):
        return int(bound)
    if op == "gt":
        return bound + 1.0
    if op.startswith("pos_"):
        return bound / 2.0
    return bound


def _default_metrics(name: str, actual) -> dict | None:
    if name in BENCH_NAMES:
        if name == "bench_4k_itm_only":
            return {"samples": 600, "p50": 0.16, "p95": 0.18, "p99": 0.35, "measureFailures": 0}
        if name == "bench_4k_default_all":
            return {"samples": 600, "p50": 0.34, "p95": 0.65, "p99": 0.78, "measureFailures": 0}
        if name == "bench_4k_tier2_hans_all":
            return {"samples": 600, "p50": 0.45, "p95": 0.75, "p99": 0.90, "measureFailures": 0,
                    "flags": 207, "hansDispatches": 600}
        return {"samples": 600, "p50": actual * 0.8, "p95": actual, "p99": min(6.0, actual * 1.1), "measureFailures": 0}
    if name == "c2_quartic_pq_continuity_and_monotonic":
        return {"minDeltaNits": 203.0 * ((1.0 / 10000.0) ** 2.2), "d2Knee": 1e-5, "d2Peak": 1e-5, "topStepPq10": 5.38, "strictMonotonic": 1}
    if name == "margin_dimmer_cinfinity_rolloff":
        return {
            "belowKneeErr": 0.0,
            "s180": cinf_rolloff_ref(180.0, 203.0),
            "s250": cinf_rolloff_ref(250.0, 203.0),
            "s500": cinf_rolloff_ref(500.0, 203.0),
            "edgeAtPeak": cinf_rolloff_ref(1207.0, 203.0),
            "strictBelowCap": 1,
        }
    if name == "emissive_yf_lift_hue_preserving":
        return {"samples": 4249, "neutralDiff": 0.0, "baseRedNits": 202.9688, "liftedRedNits": 226.4062,
                "maxHueDriftDeg": 0.06, "maxOutNits": 1206.875}
    if name == "gamut_p3_hyperbolic_headroom_and_guard":
        return {"samples": 4249, "neg709Count": 2757, "p3OutOfGamut": 0, "storedChannelMin": 0.0,
                "maxHueDriftDeg": 0.045, "monotoneSteps": 1, "nanCount": 0}
    if name == "hans_local_highlights_and_margin_order":
        return {"flatWhiteNits": 554.0, "sparkNits": 1206.875, "edgeHansOnlyNits": 554.0,
                "edgeDimmerOnlyNits": 201.5625, "edgeBothNits": 199.6875}
    if name == "specular_blowout_and_dither_black_exact":
        return {"blowoutChromaDrop": 0.315, "blowoutMaxYfErr": 0.127, "blackMax": 0.0, "ditherBinsFilled": 10,
                "ditherMinPq10": -0.45, "ditherMaxPq10": 0.45, "ditherMeanPq10": 0.0,
                "ditherMaxAbsPq10": 0.45, "falseColorDiffPixels": 0}
    if name == "display_starters_oled_miniled_and_presets_v3":
        return {"preservedPeak": 950.0, "preservedPaper": 165.0, "miniLedDimmer": 1, "miniLedAdapt": 1,
                "miniLedAplFloor": 0.35, "oledDimmer": 0, "oledAdapt": 0, "refZeroExtras": 1,
                "v1Loaded": 1, "v2Loaded": 1, "v3RoundTrip": 1, "badRejected": 11}
    if name == "renofx_itm_curve_and_gamut":
        return {"neutralMaxErr": 0.59, "belowStartDelta": 0.0, "colorMaxErr": 0.62, **RENOFX_NITS, **RENOFX_EXACT}
    if name in LEARN_EXACT_METRICS:
        typical = {"brightRecall": 0.99, "glassRecall": 0.98, "textRecall": 0.97, "changingRecall": 1.0, "worldFalse": 0.001,
                   "gentleFalse": 0.0, "gentleRecall": 1.0, "rebuildMs": 3.5, "tapMaxErr": 0.0005, "samplesPerSecond": 14.9}
        return {**LEARN_EXACT_METRICS[name], **{k: typical[k] for k in LEARN_MEASURED_RANGES[name]}}
    if name in MASK_EXACT_METRICS:
        m: dict = dict(MASK_EXACT_METRICS[name])
        if name == "ui_mask_gpu_rolloff":
            m.update(fullNits=mask_ref(1.0), grayNits=mask_ref(128.0 / 255.0), bothNits=mask_ref(128.0 / 255.0),
                     invertedNits=mask_ref(127.0 / 255.0), inactiveNits=mask_ref(0.0), belowKneeDelta=0.0)
        elif name == "ui_mask_preview_and_shots":
            dimmed = 0.45 * mask_ref(1.0)
            m.update(tintR=dimmed, tintG=dimmed + 0.55 * 203.0, tintB=dimmed + 0.55 * 203.0)
        elif name == "ui_mask_live_repaint":
            m["minPresentDelta"] = 1
        return m
    if name == "gpu_gamut_17cubed_hue_drift":
        return {"samples": 1000, "negScrgb": 1, "maxHueDriftDeg": actual}
    if name == "n7_topmost_boundary_placement":
        return {"setup": 1, "insertAfterPrev": 1, "shown": 1, "adjacent": 1, "nonTopmost": 1}
    if name == "analysis_split_measures_clean_hdr":
        return {"meanOff": 1206.875, "meanSplit": 1206.875, "meanGate": 1206.875,
                "meanHeat": 1206.875, "maxMeanSpread": 0.0, "cleanShotMatch": 1}
    if name == "deband_flat_exact_and_grain_gate_zero":
        return {"flatCode": 100.0, "flatExact": 1, "flatGate": 1.0, "grainGate": 0.0}
    if name == "smoke_helper_footprint":
        return {"outerW": 118, "outerH": 88, "clientW": 96, "clientH": 32, "inCorner": 1}
    if name == "smoke_helper_resized_footprint":
        return {"outerW": 134, "outerH": 96, "clientW": 112, "clientH": 40, "inCorner": 1}
    if name == "smoke_split_preview":
        es = 203.0 * ((224.0 / 255.0) ** 2.2) / 80.0
        eh = tone_ref(224.0, "smoothPQ", 203.0, 1207.0) / 80.0
        return {"lr": es, "lg": es, "lb": es, "rr": eh, "rg": eh, "rb": eh,
                "expSdr": es, "expHdr": eh}
    if name == "smoke_cross_process_hit":
        return {"localHit": 1, "remoteHit": 1}
    if name == "smoke_suspend_resets_ready":
        return {"suspended": 1, "hidden": 1, "readyCleared": 1, "resumedVisible": 1, "resumePresentsDelta": 2}
    if name == "smoke_dda_oracle_matches":
        return {"matches": int(actual), "iterations": max(int(actual), 100)}
    if name == "smoke_foreground_policy_input":
        return {"policyMode": "real_foreground"}
    return None


def negative_harness_fixtures() -> list[str]:
    """The validator must reject forged or contradictory runs (and accept valid ones)."""
    def render(rows: list[dict], run: int | None = None, failed: int = 0, skipped: int = 0,
               errors: int = 0) -> str:
        judged = sum(1 for r in rows if r.get("status") in ("pass", "fail"))
        summary = {"summary": True, "run": judged if run is None else run, "failed": failed,
                   "skipped": skipped, "errorCount": errors}
        return "\n".join(json.dumps(r) for r in rows + [summary])

    def build_good(rules: dict[str, tuple[str, float, float]]) -> list[dict]:
        out = []
        for n, rule in rules.items():
            act = _passing_value(rule)
            m = _default_metrics(n, act)
            if n in ("bench_4k_itm_only", "bench_4k_default_all", "bench_4k_tier2_hans_all") and m is not None:
                act = m["p95"]
            row: dict = {"test": n, "status": "pass", "actual": act, "limit": rule[-1]}
            if m is not None:
                row["metrics"] = m
            out.append(row)
        return out

    def patch(rows: list[dict], name: str, **updates) -> list[dict]:
        out = []
        for r in rows:
            if r["test"] == name:
                nr = dict(r)
                for k, v in updates.items():
                    if v is None:
                        nr.pop(k, None)
                    else:
                        nr[k] = v
                out.append(nr)
            else:
                out.append(r)
        return out

    good = build_good(SELFTEST_RULES)
    smoke_good = build_good(SMOKE_RULES)
    codes_ref = [0.0, 1.0, 8.0, 127.5, 128.0, 192.0, 224.0, 252.0, 253.0, 254.0, 255.0]
    info = [{"test": "oracle_twosum_4k_mean", "status": "info", "actual": 7.9012742518519, "limit": 0}]
    for _i, _c in enumerate(codes_ref):
        info.append({"test": f"oracle_smooth_pq_code_{_i}", "status": "info", "actual": tone_ref(_c, "smoothPQ"), "limit": 0})
        info.append({"test": f"oracle_rational_code_{_i}", "status": "info", "actual": tone_ref(_c, "rational"), "limit": 0})
    good_with_info = good + info
    huge_int_line = json.dumps({"test": "coverage_4096_debug_0", "status": "pass", "actual": 4096, "limit": 4096}).replace("4096", str(10**350), 1)
    mixed_summary = render(good_with_info)[:-1] + ',"test":"x","status":"fail"}'
    exp_sdr = 203.0 * ((224.0 / 255.0) ** 2.2) / 80.0
    exp_hdr = tone_ref(224.0, "smoothPQ", 203.0, 1207.0) / 80.0

    cases = [
        ("zero_tests", render(info, run=0), SELFTEST_RULES),
        ("missing_required_name", render(good_with_info[1:]), SELFTEST_RULES),
        ("missing_oracles", render(good), SELFTEST_RULES),
        ("corrupted_oracle_limit", render(good + [dict(info[0], limit=1)] + info[1:]), SELFTEST_RULES),
        ("corrupted_oracle_value", render(good + [dict(info[0], actual=-55.0)] + info[1:]), SELFTEST_RULES),
        ("array_status", render(good_with_info + [{"test": "bad_status", "status": ["pass"], "actual": 1, "limit": 1}]), SELFTEST_RULES),
        ("padded_with_other_names", render(good_with_info[1:] + [{"test": "filler", "status": "pass"}]), SELFTEST_RULES),
        ("duplicate_summary", render(good_with_info) + "\n" + render(good_with_info).splitlines()[-1], SELFTEST_RULES),
        ("summary_not_terminal", render(good_with_info) + "\n" + json.dumps(info[0]), SELFTEST_RULES),
        ("no_summary", "\n".join(json.dumps(r) for r in good_with_info), SELFTEST_RULES),
        ("skip_row", render(good_with_info + [{"test": "x", "status": "skip"}], skipped=1), SELFTEST_RULES),
        ("hidden_failure", render(good_with_info[1:] + [dict(good_with_info[0], status="fail")]), SELFTEST_RULES),
        ("duplicate_name", render(good_with_info + [good[0]]), SELFTEST_RULES),
        ("runtime_error", render(good_with_info, errors=1), SELFTEST_RULES),
        ("inflated_run", render(good_with_info, run=len(good) + 5), SELFTEST_RULES),
        ("duplicate_status_member", render(good_with_info).replace('"status": "pass"', '"status": "fail", "status": "pass"', 1), SELFTEST_RULES),
        ("duplicate_summary_member", render(good_with_info).replace('"failed": 0', '"failed": 3, "failed": 0'), SELFTEST_RULES),
        ("stripped_evidence", render([{"test": r["test"], "status": "pass"} for r in good] + info), SELFTEST_RULES),
        ("null_evidence", render([dict(good[0], actual=None)] + good[1:] + info), SELFTEST_RULES),
        ("text_evidence", render([dict(good[0], limit="1")] + good[1:] + info), SELFTEST_RULES),
        ("boolean_evidence", render([dict(good[0], actual=True)] + good[1:] + info), SELFTEST_RULES),
        ("non_finite_evidence", render([dict(good[0], actual=float("nan"))] + good[1:] + info), SELFTEST_RULES),
        ("zeroed_actuals", render([dict(r, actual=0) for r in good] + info), SELFTEST_RULES),
        ("forged_limits", render([dict(r, limit=r["limit"] + 1000) for r in good] + info), SELFTEST_RULES),
        ("non_string_name", render(good_with_info + [{"test": ["x"], "status": "info"}]), SELFTEST_RULES),
        ("bench_p99_80", render(patch(good_with_info, "bench_4k_itm_only", metrics={"samples": 600, "p50": 1.0, "p95": 1.5, "p99": 80.0, "measureFailures": 0})), SELFTEST_RULES),
        ("bench_p99_6_25", render(patch(good_with_info, "bench_4k_itm_only", metrics={"samples": 600, "p50": 1.0, "p95": 1.5, "p99": 6.25, "measureFailures": 0})), SELFTEST_RULES),
        ("bench_p95_3_0009", render(patch(good_with_info, "bench_4k_itm_only", actual=3.0, metrics={"samples": 600, "p50": 1.0, "p95": 3.0009, "p99": 4.0, "measureFailures": 0})), SELFTEST_RULES),
        ("bench_p95_scalar_mismatch_1e3", render(patch(good_with_info, "bench_4k_tier2_hans_all", actual=0.00095, metrics={"samples": 600, "p50": 0.0001, "p95": 0.0001, "p99": 0.0001, "measureFailures": 0, "flags": 192, "hansDispatches": 600})), SELFTEST_RULES),
        ("bench_tier2_missing_flags", render(patch(good_with_info, "bench_4k_tier2_hans_all", metrics={"samples": 600, "p50": 1.0, "p95": 1.5, "p99": 2.0, "measureFailures": 0})), SELFTEST_RULES),
        ("bench_tier2_flags_192_rejected", render(patch(good_with_info, "bench_4k_tier2_hans_all", actual=0.75, metrics={"samples": 600, "p50": 0.45, "p95": 0.75, "p99": 0.90, "measureFailures": 0, "flags": 192, "hansDispatches": 600})), SELFTEST_RULES),
        ("bench_tier2_copied_itm_timings_rejected", render(patch(good_with_info, "bench_4k_tier2_hans_all", actual=0.18, metrics={"samples": 600, "p50": 0.16, "p95": 0.18, "p99": 0.35, "measureFailures": 0, "flags": 207, "hansDispatches": 600})), SELFTEST_RULES),
        ("bench_tier2_p50_below_itm_rejected", render(patch(good_with_info, "bench_4k_tier2_hans_all", actual=0.16, metrics={"samples": 600, "p50": 0.15, "p95": 0.16, "p99": 0.25, "measureFailures": 0, "flags": 207, "hansDispatches": 600})), SELFTEST_RULES),
        ("bench_tier2_p50_below_default_rejected", render(patch(good_with_info, "bench_4k_tier2_hans_all", actual=0.65, metrics={"samples": 600, "p50": 0.30, "p95": 0.65, "p99": 0.80, "measureFailures": 0, "flags": 207, "hansDispatches": 600})), SELFTEST_RULES),
        ("bench_tier2_p50_equal_default_rejected", render(patch(good_with_info, "bench_4k_tier2_hans_all", actual=0.65, metrics={"samples": 600, "p50": 0.34, "p95": 0.65, "p99": 0.80, "measureFailures": 0, "flags": 207, "hansDispatches": 600})), SELFTEST_RULES),
        ("bench_tier2_zero_hans_dispatches", render(patch(good_with_info, "bench_4k_tier2_hans_all", metrics={"samples": 600, "p50": 1.0, "p95": 1.5, "p99": 2.0, "measureFailures": 0, "flags": 207, "hansDispatches": 0})), SELFTEST_RULES),
        ("lift_samples_4913_rejected", render(patch(good_with_info, "emissive_yf_lift_hue_preserving", metrics={"samples": 4913, "neutralDiff": 0.0, "baseRedNits": 202.9688, "liftedRedNits": 226.4062, "maxHueDriftDeg": 0.06, "maxOutNits": 1206.875})), SELFTEST_RULES),
        ("p3_samples_4913_rejected", render(patch(good_with_info, "gamut_p3_hyperbolic_headroom_and_guard", metrics={"samples": 4913, "neg709Count": 2757, "p3OutOfGamut": 0, "storedChannelMin": 0.0, "maxHueDriftDeg": 0.045, "monotoneSteps": 1, "nanCount": 0})), SELFTEST_RULES),
        ("p3_neg709_u32_max_rejected", render(patch(good_with_info, "gamut_p3_hyperbolic_headroom_and_guard", metrics={"samples": 4249, "neg709Count": 4294967295, "p3OutOfGamut": 0, "storedChannelMin": 0.0, "maxHueDriftDeg": 0.045, "monotoneSteps": 1, "nanCount": 0})), SELFTEST_RULES),
        ("p3_stored_min_neg_00009_rejected", render(patch(good_with_info, "gamut_p3_hyperbolic_headroom_and_guard", metrics={"samples": 4249, "neg709Count": 2757, "p3OutOfGamut": 0, "storedChannelMin": -0.00009, "maxHueDriftDeg": 0.045, "monotoneSteps": 1, "nanCount": 0})), SELFTEST_RULES),
        ("p3_stored_min_pos_1e6_rejected", render(patch(good_with_info, "gamut_p3_hyperbolic_headroom_and_guard", metrics={"samples": 4249, "neg709Count": 2757, "p3OutOfGamut": 0, "storedChannelMin": 1e-6, "maxHueDriftDeg": 0.045, "monotoneSteps": 1, "nanCount": 0})), SELFTEST_RULES),
        ("p3_stored_min_0_05_rejected", render(patch(good_with_info, "gamut_p3_hyperbolic_headroom_and_guard", metrics={"samples": 4249, "neg709Count": 2757, "p3OutOfGamut": 0, "storedChannelMin": 0.05, "maxHueDriftDeg": 0.045, "monotoneSteps": 1, "nanCount": 0})), SELFTEST_RULES),
        ("c2_min_delta_1e5_rejected", render(patch(good_with_info, "c2_quartic_pq_continuity_and_monotonic", metrics={"minDeltaNits": 1e-5, "d2Knee": 1e-5, "d2Peak": 1e-5, "topStepPq10": 5.38, "strictMonotonic": 1})), SELFTEST_RULES),
        ("hans_edge_both_neg2_rejected", render(patch(good_with_info, "hans_local_highlights_and_margin_order", metrics={"flatWhiteNits": 554.0, "sparkNits": 1206.875, "edgeHansOnlyNits": 554.0, "edgeDimmerOnlyNits": 201.5625, "edgeBothNits": -2.0})), SELFTEST_RULES),
        ("dither_extrema_55_rejected", render(patch(good_with_info, "specular_blowout_and_dither_black_exact", metrics={"blowoutChromaDrop": 0.315, "blowoutMaxYfErr": 0.127, "blackMax": 0.0, "ditherBinsFilled": 10, "ditherMinPq10": -55.0, "ditherMaxPq10": 55.0, "ditherMeanPq10": 0.0, "ditherMaxAbsPq10": 0.545448, "falseColorDiffPixels": 0})), SELFTEST_RULES),
        ("starter_bad_rejected_10_rejected", render(patch(good_with_info, "display_starters_oled_miniled_and_presets_v3", metrics={"preservedPeak": 950.0, "preservedPaper": 165.0, "miniLedDimmer": 1, "miniLedAdapt": 1, "miniLedAplFloor": 0.35, "oledDimmer": 0, "oledAdapt": 0, "refZeroExtras": 1, "v1Loaded": 1, "v2Loaded": 1, "v3RoundTrip": 1, "badRejected": 10})), SELFTEST_RULES),
        ("starter_bad_rejected_u32_max_rejected", render(patch(good_with_info, "display_starters_oled_miniled_and_presets_v3", metrics={"preservedPeak": 950.0, "preservedPaper": 165.0, "miniLedDimmer": 1, "miniLedAdapt": 1, "miniLedAplFloor": 0.35, "oledDimmer": 0, "oledAdapt": 0, "refZeroExtras": 1, "v1Loaded": 1, "v2Loaded": 1, "v3RoundTrip": 1, "badRejected": 4294967295})), SELFTEST_RULES),
        ("smoke_dda_2000_rejected", render(patch(smoke_good, "smoke_dda_oracle_matches", actual=2000)), SMOKE_RULES),
        ("smoke_dda_gt_iterations_rejected", render(patch(smoke_good, "smoke_dda_oracle_matches", actual=120, metrics={"matches": 120, "iterations": 100})), SMOKE_RULES),
        ("smoke_dda_mismatch_actual_rejected", render(patch(smoke_good, "smoke_dda_oracle_matches", actual=10, metrics={"matches": 11, "iterations": 100})), SMOKE_RULES),
        ("smoke_dda_iterations_251_rejected", render(patch(smoke_good, "smoke_dda_oracle_matches", actual=100, metrics={"matches": 100, "iterations": 251})), SMOKE_RULES),
        ("bench_samples_0", render(patch(good_with_info, "bench_4k_itm_only", metrics={"samples": 0, "p50": 1.0, "p95": 1.5, "p99": 2.0, "measureFailures": 0})), SELFTEST_RULES),
        ("bench_samples_601", render(patch(good_with_info, "bench_4k_itm_only", metrics={"samples": 601, "p50": 1.0, "p95": 1.5, "p99": 2.0, "measureFailures": 0})), SELFTEST_RULES),
        ("bench_missing_metrics", render(patch(good_with_info, "bench_4k_itm_only", metrics=None)), SELFTEST_RULES),
        ("margin_hard_cap_rejected", render(patch(good_with_info, "margin_dimmer_cinfinity_rolloff", metrics={"belowKneeErr": 0.0, "s180": 180.0, "s250": 203.0, "s500": 203.0, "edgeAtPeak": 203.0, "strictBelowCap": 1})), SELFTEST_RULES),
        ("dither_zero_bins_rejected", render(patch(good_with_info, "specular_blowout_and_dither_black_exact", metrics={"blowoutChromaDrop": 0.25, "blowoutMaxYfErr": 0.05, "blackMax": 0.0, "ditherBinsFilled": 2, "ditherMinPq10": -0.45, "ditherMaxPq10": 0.09, "ditherMeanPq10": 0.0, "ditherMaxAbsPq10": 0.49, "falseColorDiffPixels": 0})), SELFTEST_RULES),
        ("dither_false_color_dirty", render(patch(good_with_info, "specular_blowout_and_dither_black_exact", metrics={"blowoutChromaDrop": 0.25, "blowoutMaxYfErr": 0.05, "blackMax": 0.0, "ditherBinsFilled": 10, "ditherMinPq10": -0.45, "ditherMaxPq10": 0.45, "ditherMeanPq10": 0.0, "ditherMaxAbsPq10": 0.49, "falseColorDiffPixels": 441})), SELFTEST_RULES),
        ("gamut_neg_scrgb_0", render(patch(good_with_info, "gpu_gamut_17cubed_hue_drift", metrics={"samples": 1000, "negScrgb": 0, "maxHueDriftDeg": 0.25})), SELFTEST_RULES),
        ("gamut_zero_samples", render(patch(good_with_info, "gpu_gamut_17cubed_hue_drift", metrics={"samples": 0, "negScrgb": 1, "maxHueDriftDeg": 0.25})), SELFTEST_RULES),
        ("gamut_samples_4913_rejected", render(patch(good_with_info, "gpu_gamut_17cubed_hue_drift", metrics={"samples": 4913, "negScrgb": 1, "maxHueDriftDeg": 0.25})), SELFTEST_RULES),
        ("gamut_samples_u32_max", render(patch(good_with_info, "gpu_gamut_17cubed_hue_drift", metrics={"samples": 4294967295, "negScrgb": 1, "maxHueDriftDeg": 0.25})), SELFTEST_RULES),
        ("n7_failed_adjacent", render(patch(good_with_info, "n7_topmost_boundary_placement", metrics={"setup": 1, "insertAfterPrev": 1, "shown": 1, "adjacent": 0, "nonTopmost": 1})), SELFTEST_RULES),
        ("clean_means_unequal", render(patch(good_with_info, "analysis_split_measures_clean_hdr", metrics={"meanOff": 1200.0, "meanSplit": 1205.0, "meanGate": 1200.0, "meanHeat": 1200.0, "maxMeanSpread": 5.0, "cleanShotMatch": 1})), SELFTEST_RULES),
        ("clean_means_spread_0_009", render(patch(good_with_info, "analysis_split_measures_clean_hdr", metrics={"meanOff": 1206.875, "meanSplit": 1206.884, "meanGate": 1206.875, "meanHeat": 1206.875, "maxMeanSpread": 0.009, "cleanShotMatch": 1})), SELFTEST_RULES),
        ("clean_means_1_nit", render(patch(good_with_info, "analysis_split_measures_clean_hdr", metrics={"meanOff": 1.0, "meanSplit": 1.0, "meanGate": 1.0, "meanHeat": 1.0, "maxMeanSpread": 0.0, "cleanShotMatch": 1})), SELFTEST_RULES),
        ("clean_split_plus_0_4", render(patch(good_with_info, "analysis_split_measures_clean_hdr", metrics={"meanOff": 1206.875, "meanSplit": 1207.275, "meanGate": 1206.875, "meanHeat": 1206.875, "maxMeanSpread": 0.4, "cleanShotMatch": 1})), SELFTEST_RULES),
        ("deband_grain_nonzero", render(patch(good_with_info, "deband_flat_exact_and_grain_gate_zero", metrics={"flatCode": 100.0, "flatExact": 1, "flatGate": 1.0, "grainGate": 0.1})), SELFTEST_RULES),
        ("deband_flat_gate_1_00009", render(patch(good_with_info, "deband_flat_exact_and_grain_gate_zero", metrics={"flatCode": 100.0, "flatExact": 1, "flatGate": 1.00009, "grainGate": 0.0})), SELFTEST_RULES),
        ("deband_flat_gate_45", render(patch(good_with_info, "deband_flat_exact_and_grain_gate_zero", metrics={"flatCode": 100.0, "flatExact": 1, "flatGate": 45.0, "grainGate": 0.0})), SELFTEST_RULES),
        ("smoke_split_zeros", render(patch(smoke_good, "smoke_split_preview", metrics={"lr": 0.0, "lg": 0.0, "lb": 0.0, "rr": 0.0, "rg": 0.0, "rb": 0.0, "expSdr": exp_sdr, "expHdr": exp_hdr})), SMOKE_RULES),
        ("smoke_split_reversed", render(patch(smoke_good, "smoke_split_preview", metrics={"lr": exp_hdr, "lg": exp_hdr, "lb": exp_hdr, "rr": exp_sdr, "rg": exp_sdr, "rb": exp_sdr, "expSdr": exp_hdr, "expHdr": exp_sdr})), SMOKE_RULES),
        ("smoke_split_negative", render(patch(smoke_good, "smoke_split_preview", metrics={"lr": -3.95, "lg": -3.95, "lb": -3.95, "rr": -1.90, "rg": -1.90, "rb": -1.90, "expSdr": -3.95, "expHdr": -1.90})), SMOKE_RULES),
        ("smoke_outer_height_128", render(patch(smoke_good, "smoke_helper_footprint", metrics={"outerW": 118, "outerH": 128, "clientW": 96, "clientH": 32, "inCorner": 1})), SMOKE_RULES),
        ("smoke_outer_1x1_for_96x32", render(patch(smoke_good, "smoke_helper_footprint", metrics={"outerW": 1, "outerH": 1, "clientW": 96, "clientH": 32, "inCorner": 1})), SMOKE_RULES),
        ("smoke_bad_policy_mode", render(patch(smoke_good, "smoke_foreground_policy_input", metrics={"policyMode": "nonsense"})), SMOKE_RULES),
        ("smoke_remote_only_hit", render(patch(smoke_good, "smoke_cross_process_hit", metrics={"localHit": 0, "remoteHit": 1})), SMOKE_RULES),
        ("smoke_suspend_no_resume", render(patch(smoke_good, "smoke_suspend_resets_ready", metrics={"suspended": 1, "hidden": 1, "readyCleared": 1, "resumedVisible": 0, "resumePresentsDelta": 0})), SMOKE_RULES),
        ("smoke_suspend_u32_max", render(patch(smoke_good, "smoke_suspend_resets_ready", metrics={"suspended": 1, "hidden": 1, "readyCleared": 1, "resumedVisible": 1, "resumePresentsDelta": 4294967295})), SMOKE_RULES),
        ("smoke_wgc_u32_max", render(patch(smoke_good, "smoke_wgc_frames", actual=4294967295)), SMOKE_RULES),
        ("smoke_presents_u32_max", render(patch(smoke_good, "smoke_presents", actual=4294967295)), SMOKE_RULES),
        ("smoke_dda_u32_max", render(patch(smoke_good, "smoke_dda_oracle_matches", actual=4294967295)), SMOKE_RULES),
        ("smoke_resize_u32_max", render(patch(smoke_good, "smoke_titled_resize_no_freeze", actual=4294967295)), SMOKE_RULES),
        ("smoke_float_presents", render(patch(smoke_good, "smoke_presents", actual=10.5)), SMOKE_RULES),
        ("smoke_huge_float_frames", render(patch(smoke_good, "smoke_wgc_frames", actual=1e200)), SMOKE_RULES),
        ("overflow_int_10_pow_350", "\n".join(json.dumps(r) for r in good[1:]) + "\n" + huge_int_line + "\n" + "\n".join(json.dumps(r) for r in info) + "\n" + json.dumps({"summary": True, "run": len(good), "failed": 0, "skipped": 0, "errorCount": 0}), SELFTEST_RULES),
        ("mixed_summary_and_test", mixed_summary, SELFTEST_RULES),
        ("detail_object", render(patch(good_with_info, "odd_size_1x2", detail={"bad": 1})), SELFTEST_RULES),
        ("scalar_with_metrics", render(patch(good_with_info, "odd_size_1x2", metrics={"extra": 1})), SELFTEST_RULES),
        ("unknown_smoke_info", render(smoke_good + [{"test": "unknown_info", "status": "info", "actual": 0, "limit": 0}]), SMOKE_RULES),
    ]

    def patch_dda_metrics(rows: list[dict], **kwargs) -> list[dict]:
        out = []
        for r in rows:
            if r["test"] == "smoke_dda_oracle_matches":
                nr = dict(r)
                if "replace_metrics" in kwargs:
                    nr["metrics"] = kwargs["replace_metrics"]
                elif kwargs.get("omit_metrics"):
                    nr.pop("metrics", None)
                else:
                    nm = dict(nr.get("metrics") or {})
                    nm.update(kwargs)
                    nr["metrics"] = nm
                out.append(nr)
            else:
                out.append(r)
        return out

    def render_compact(rows: list[dict], run: int | None = None, failed: int = 0, skipped: int = 0,
                       errors: int = 0) -> str:
        judged = sum(1 for r in rows if r.get("status") in ("pass", "fail"))
        summary = {"summary": True, "run": judged if run is None else run, "failed": failed,
                   "skipped": skipped, "errorCount": errors}
        return "\n".join(json.dumps(r, separators=(",", ":")) for r in rows + [summary])

    malformed_dda_cases = [
        ("smoke_dda_iterations_null", render_compact(patch_dda_metrics(smoke_good, iterations=None)), SMOKE_RULES),
        ("smoke_dda_iterations_str", render_compact(patch_dda_metrics(smoke_good, iterations="108")), SMOKE_RULES),
        ("smoke_dda_iterations_list", render_compact(patch_dda_metrics(smoke_good, iterations=[])), SMOKE_RULES),
        ("smoke_dda_iterations_dict", render_compact(patch_dda_metrics(smoke_good, iterations={})), SMOKE_RULES),
        ("smoke_dda_metrics_null", render_compact(patch_dda_metrics(smoke_good, replace_metrics=None)), SMOKE_RULES),
        ("smoke_dda_metrics_list", render_compact(patch_dda_metrics(smoke_good, replace_metrics=[])), SMOKE_RULES),
        ("smoke_dda_metrics_omitted", render_compact(patch_dda_metrics(smoke_good, omit_metrics=True)), SMOKE_RULES),
    ]
    cases.extend(malformed_dda_cases)

    wrong: list[str] = []
    for name, out, rules in cases:
        try:
            if not validate_run(0, out, rules):
                wrong.append(name)
        except Exception as exc:
            wrong.append(f"{name}_raised_{type(exc).__name__}")
    for name, out, rules in malformed_dda_cases:
        try:
            forged_probs, _ = forged_real_log_problems(0, out, rules)
            if any("_raised_" in p for p in forged_probs):
                wrong.append(f"{name}_forged_internal_exc")
        except Exception as exc:
            wrong.append(f"{name}_forged_raised_{type(exc).__name__}")

    # Negative-control validator must reject summary-only, boolean failed: true, renamed/corrupted controls, etc.
    fail_row = {"test": "deliberate_failure_fixture", "status": "fail", "actual": 1, "limit": 0}
    bad_controls = [
        ("negctl_summary_only", json.dumps({"summary": True, "run": 1, "failed": 1, "skipped": 0, "errorCount": 0})),
        ("negctl_bool_failed", json.dumps({"test": "x", "status": "fail", "actual": 1, "limit": 0}) + "\n" +
                               json.dumps({"summary": True, "run": 1, "failed": True, "skipped": 0, "errorCount": 0})),
        ("negctl_no_fail_row", render(good_with_info, failed=1)),
        ("negctl_renamed_fail", render(good_with_info + [{"test": "unrelated_fail", "status": "fail", "actual": 1, "limit": 0}], failed=1)),
        ("negctl_missing_oracles", render([fail_row] + good, failed=1)),
        ("negctl_corrupted_oracle", render([fail_row] + good + [dict(info[0], actual=-55.0, limit=123)] + info[1:], failed=1)),
        ("negctl_corrupted_counts", json.dumps({"test": "unrelated_fail", "status": "fail"}) + "\n" +
                                    json.dumps({"summary": True, "run": 0, "failed": 1, "skipped": 2, "errorCount": 999})),
        ("negctl_missing_actual_limit", render(good_with_info + [{"test": "deliberate_failure_fixture", "status": "fail"}], failed=1)),
        ("negctl_with_metrics", render(good_with_info + [dict(fail_row, metrics={"x": 1})], failed=1)),
    ]
    for name, out in bad_controls:
        try:
            if not validate_failure_control(1, out):
                wrong.append(name)
        except Exception as exc:
            wrong.append(f"{name}_raised_{type(exc).__name__}")

    if validate_run(0, render(good + info), SELFTEST_RULES):
        wrong.append("complete_selftest_rejected")
    if len(SELFTEST_RULES) != 107 or len(good) != 107 or len(SMOKE_RULES) != 18:
        wrong.append("manifest_size")
    if validate_run(0, render(smoke_good), SMOKE_RULES):
        wrong.append("complete_smoke_rejected")
    good_ctl = render([fail_row] + good + info, failed=1)
    if validate_failure_control(1, good_ctl):
        wrong.append("valid_negctl_rejected")
    if json.loads(good_ctl.splitlines()[-1])["run"] != 108:
        wrong.append("negctl_size")

    # UI mask, RenoFX ITM and Learn HUD rows, one change at a time, in a normal run and in the deliberate-failure run.
    by_name = {r["test"]: r for r in good}
    v14 = [r for r in good_with_info if r["test"] not in LEARN_EXACT_METRICS]
    v13 = [dict(r, actual=208, limit=208) if r["test"] == "shader_compile_and_abi_reflection" else r
           for r in v14 if r["test"] != "renofx_itm_curve_and_gamut"]
    v12 = [r for r in v13 if r["test"] not in MASK_EXACT_METRICS]
    mask_cases = [("v12_log", v12, None), ("v12_summary", good_with_info, 99),
                  ("v13_log", v13, None), ("v13_summary", good_with_info, 104),
                  ("v13_row_missing", [r for r in good_with_info if r["test"] != "renofx_itm_curve_and_gamut"], None),
                  ("v13_constant_buffer", v13 + [by_name["renofx_itm_curve_and_gamut"]], None),
                  ("v14_log", v14, None), ("v14_summary", good_with_info, 105), ("v14_padded", v14, 107)]
    for name in LEARN_EXACT_METRICS:
        mask_cases.append((f"v14_plus_{name}", v14 + [by_name[name]], None))
    for name in FORGED_ROWS:
        rest = [r for r in good_with_info if r["test"] != name]
        mask_cases.append((f"{name}_omitted", rest, None))
        mask_cases.append((f"{name}_duplicated", good_with_info + [by_name[name]], None))
        mask_cases += [(f"{name}_{label}", rest + [forged], None) for label, forged in row_forgeries(by_name[name])]
    for label, rows, run in mask_cases:
        skipped = sum(1 for r in rows if r.get("status") == "skip")
        try:
            if not validate_run(0, render(rows, run=run, skipped=skipped), SELFTEST_RULES):
                wrong.append(label)
            if not validate_failure_control(1, render([fail_row] + rows, run=run, failed=1, skipped=skipped)):
                wrong.append("negctl_" + label)
        except Exception as exc:
            wrong.append(f"{label}_raised_{type(exc).__name__}")
    return wrong


def forged_real_log_problems(rc: int, stdout: str,
                             rules: dict[str, tuple[str, float, float]]) -> tuple[list[str], int]:
    """Mutate a real log the ways a forger would; every mutation must be rejected without traceback."""
    lines = stdout.splitlines()
    index = next((i for i, l in enumerate(lines) if '"status":"pass"' in l), None)
    if index is None:
        return ["no_passing_row_to_mutate"], 0

    def with_line(at: int, text: str) -> str:
        return "\n".join(lines[:at] + [text] + lines[at + 1:])

    duplicated = with_line(index, lines[index].replace('"status":"pass"', '"status":"fail","status":"pass"', 1))
    duplicated = duplicated.replace('"failed":0', '"failed":1,"failed":0')
    stripped = "\n".join(
        re.sub(r',"(?:actual|limit)":[-+0-9.eE]+', "", l) if '"status":"pass"' in l else l for l in lines)
    stripped_metrics = "\n".join(
        re.sub(r',"metrics":\{[^}]*\}', "", l) if '"metrics":{' in l else l for l in lines)

    zeroed_all = list(lines)
    zeroed_rows: list[tuple[str, str]] = []
    for at, line in enumerate(lines):
        if '"status":"pass"' not in line:
            continue
        forged_line, count = re.subn(r'"actual":[-+0-9.eE]+', '"actual":0', line, count=1)
        name = re.search(r'"test":"([^"]+)"', line)
        if count and name and forged_line != line:
            zeroed_all[at] = forged_line
            zeroed_rows.append((name.group(1), with_line(at, forged_line)))

    accepted = []
    cases = [("duplicate_keys", duplicated), ("stripped_evidence", stripped),
             ("zeroed_actuals", "\n".join(zeroed_all))]
    if stripped_metrics != stdout.rstrip("\n"):
        cases.append(("stripped_metrics", stripped_metrics))
    # Inject unknown info row, object-valued detail, and arbitrary metrics on a scalar row.
    unknown_info = "\n".join(lines[:-1] + [json.dumps({"test": "forged_info", "status": "info", "actual": 0, "limit": 0})] + lines[-1:])
    cases.append(("unknown_info_row", unknown_info))
    no_detail_idx = next((i for i, l in enumerate(lines) if '"status":"pass"' in l and '"detail":' not in l), None)
    if no_detail_idx is not None:
        cases.append(("detail_object", with_line(no_detail_idx, lines[no_detail_idx][:-1] + ',"detail":{"x":1}}')))
    scalar_idx = next((i for i, l in enumerate(lines) if '"status":"pass"' in l and '"metrics":' not in l), None)
    if scalar_idx is not None:
        cases.append(("scalar_extra_metrics", with_line(scalar_idx, lines[scalar_idx][:-1] + ',"metrics":{"x":1}}')))
    # Inject array-valued status (must fail cleanly without TypeError)
    cases.append(("array_status_real_log", with_line(index, lines[index].replace('"status":"pass"', '"status":["pass"]', 1))))
    if rules is SELFTEST_RULES:
        # Remove all oracle rows, or mutate bench_4k_tier2_hans_all to ITM-only metrics
        no_oracles = "\n".join(l for l in lines if '"status":"info"' not in l)
        if no_oracles != stdout.rstrip("\n"):
            cases.append(("removed_oracles", no_oracles))
        t2_idx = next((i for i, l in enumerate(lines) if '"test":"bench_4k_tier2_hans_all"' in l), None)
        itm_line = next((l for l in lines if '"test":"bench_4k_itm_only"' in l), None)
        if t2_idx is not None and itm_line is not None:
            copied = itm_line.replace('"test":"bench_4k_itm_only"', '"test":"bench_4k_tier2_hans_all"', 1)
            cases.append(("tier2_copied_itm_timings", with_line(t2_idx, copied)))
            try:
                itm_obj = strict_loads(itm_line)
                t2_obj = strict_loads(lines[t2_idx])
            except (ValueError, RecursionError, OverflowError):
                itm_obj = None
                t2_obj = None
            itm_m = itm_obj.get("metrics") if isinstance(itm_obj, dict) else None
            t2_m = t2_obj.get("metrics") if isinstance(t2_obj, dict) else None
            if (isinstance(itm_obj, dict) and isinstance(t2_obj, dict) and
                    isinstance(itm_m, dict) and isinstance(t2_m, dict) and
                    is_finite_number(itm_obj.get("actual")) and
                    all(is_finite_number(itm_m.get(k)) for k in ("p50", "p95", "p99"))):
                t2_cp = dict(t2_obj)
                t2_cp_m = dict(t2_m)
                t2_cp["actual"] = itm_obj["actual"]
                t2_cp_m["p50"] = itm_m["p50"]
                t2_cp_m["p95"] = itm_m["p95"]
                t2_cp_m["p99"] = itm_m["p99"]
                t2_cp_m["flags"] = 207
                t2_cp_m["hansDispatches"] = 600
                t2_cp["metrics"] = t2_cp_m
                cases.append(("tier2_copied_itm_timings_keep_flags",
                              with_line(t2_idx, json.dumps(t2_cp, separators=(",", ":")))))
            if isinstance(t2_obj, dict) and isinstance(t2_m, dict):
                t2_f192 = dict(t2_obj)
                t2_f192_m = dict(t2_m)
                t2_f192_m["flags"] = 192
                t2_f192["metrics"] = t2_f192_m
                cases.append(("tier2_flags_192", with_line(t2_idx, json.dumps(t2_f192, separators=(",", ":")))))
            dfl_line = next((l for l in lines if '"test":"bench_4k_default_all"' in l), None)
            if dfl_line is not None and isinstance(t2_obj, dict) and isinstance(t2_m, dict):
                try:
                    dfl_obj = strict_loads(dfl_line)
                except (ValueError, RecursionError, OverflowError):
                    dfl_obj = None
                dfl_m = dfl_obj.get("metrics") if isinstance(dfl_obj, dict) else None
                if (isinstance(dfl_m, dict) and is_finite_number(dfl_m.get("p50")) and
                        is_finite_number(t2_m.get("p95"))):
                    t2_eq_dfl = dict(t2_obj)
                    t2_eq_dfl_m = dict(t2_m)
                    t2_eq_dfl_m["p50"] = dfl_m["p50"]
                    if t2_eq_dfl_m["p95"] < t2_eq_dfl_m["p50"]:
                        t2_eq_dfl_m["p95"] = t2_eq_dfl_m["p50"]
                        t2_eq_dfl["actual"] = t2_eq_dfl_m["p50"]
                    t2_eq_dfl["metrics"] = t2_eq_dfl_m
                    cases.append(("tier2_p50_eq_default",
                                  with_line(t2_idx, json.dumps(t2_eq_dfl, separators=(",", ":")))))
        m_idx = next((i for i, l in enumerate(lines) if '"test":"margin_dimmer_cinfinity_rolloff"' in l), None)
        if m_idx is not None:
            hardcap = re.sub(r'"metrics":\{[^}]*\}',
                             '"metrics":{"belowKneeErr":0.0,"s180":180.0,"s250":203.0,"s500":203.0,"edgeAtPeak":203.0,"strictBelowCap":1}',
                             lines[m_idx])
            cases.append(("margin_hardcap_real_log", with_line(m_idx, hardcap)))
        d_idx = next((i for i, l in enumerate(lines) if '"test":"specular_blowout_and_dither_black_exact"' in l), None)
        if d_idx is not None:
            zerod = re.sub(r'"ditherBinsFilled":[0-9]+', '"ditherBinsFilled":0', lines[d_idx])
            cases.append(("dither_zero_bins_real_log", with_line(d_idx, zerod)))
        for name in FORGED_ROWS:
            at = next((i for i, l in enumerate(lines) if f'"test":"{name}"' in l), None)
            try:
                real = strict_loads(lines[at]) if at is not None else None
            except (ValueError, RecursionError, OverflowError):
                real = None
            if not isinstance(real, dict) or real.get("status") != "pass" or not isinstance(real.get("metrics"), dict):
                accepted.append(name + "_not_found")
                continue
            if set(real["metrics"]) != FORGED_ROWS[name][0] | FORGED_ROWS[name][1]:
                accepted.append(name + "_unexpected_metrics")
                continue
            cases.append((name + "_omitted", "\n".join(lines[:at] + lines[at + 1:])))
            cases.append((name + "_duplicated", "\n".join(lines[:at + 1] + lines[at:])))
            for label, forged_row in row_forgeries(real):
                cases.append((f"{name}_{label}", with_line(at, json.dumps(forged_row, separators=(",", ":")))))
    else:
        for sname in ("smoke_wgc_frames", "smoke_presents", "smoke_dda_oracle_matches", "smoke_titled_resize_no_freeze"):
            s_idx = next((i for i, l in enumerate(lines) if f'"test":"{sname}"' in l), None)
            if s_idx is not None:
                mut = re.sub(r'"actual":[0-9]+', '"actual":4294967295', lines[s_idx], count=1)
                cases.append((f"{sname}_u32_max", with_line(s_idx, mut)))
        dda_idx = next((i for i, l in enumerate(lines) if '"test":"smoke_dda_oracle_matches"' in l), None)
        if dda_idx is not None:
            try:
                dda_obj = strict_loads(lines[dda_idx])
            except (ValueError, RecursionError, OverflowError):
                dda_obj = None
            dda_m = dda_obj.get("metrics") if isinstance(dda_obj, dict) else None
            if isinstance(dda_obj, dict) and isinstance(dda_m, dict):
                raw_iters = dda_m.get("iterations")
                if is_u32(raw_iters):
                    mut_obj = dict(dda_obj)
                    mut_m = dict(dda_m)
                    mut_obj["actual"] = raw_iters + 1
                    mut_m["matches"] = raw_iters + 1
                    mut_obj["metrics"] = mut_m
                    cases.append(("smoke_dda_matches_gt_iterations_real_log",
                                  with_line(dda_idx, json.dumps(mut_obj, separators=(",", ":")))))
    cases += [("zeroed_" + name, forged) for name, forged in zeroed_rows]
    if not zeroed_rows:
        accepted.append("no_nonzero_actual_to_mutate")
    for name, forged in cases:
        if forged == stdout.rstrip("\n"):
            accepted.append(name + "_not_applied")
            continue
        try:
            if not validate_run(rc, forged, rules):
                accepted.append(name + "_accepted")
        except Exception as exc:
            accepted.append(f"{name}_raised_{type(exc).__name__}")
    return accepted, len(zeroed_rows)


def embedded_icc_problem() -> str:
    text = (ROOT / "src" / "screenshot.cpp").read_text(encoding="utf-8")
    match = re.search(r"kIccZlib\[\] = \{(.*?)\};", text, re.S)
    if not match:
        return "array_missing"
    packed = bytes(int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", match.group(1)))
    try:
        icc = zlib.decompress(packed)
    except zlib.error:
        return "bad_zlib"
    if len(icc) != 4344 or hashlib.sha256(icc).hexdigest() != ICC_SHA256:
        return "content_mismatch"
    notices = (ROOT / "THIRD_PARTY_NOTICES.txt").read_text(encoding="utf-8")
    for needle in (
        "FidelityFX",
        "Ottosson",
        "RGB_D65_202_Rel_PeQ",
        "Patrick Mours",
        "CInfinityRollOff",
        "RenoFX",
        "CInfinityInverseTonemap",
        "ApplyGamutExpansionGuardBT709",
        "BlendHDRBoostGamutExpansion",
        "Copyright (c) 2026 Carlos Lopez",
        "CIE 170-2:2015",
        "Stojkovic",
        "CurvedDesaturate",
    ):
        if needle not in notices:
            return "notice_missing:" + needle
    return ""


def _is_link(path: str) -> bool:
    tag = getattr(os.lstat(path), "st_reparse_tag", 0)
    return os.path.islink(path) or tag == getattr(stat, "IO_REPARSE_TAG_MOUNT_POINT", 0xA0000003)


def shipped_files(root: Path = ROOT) -> list[Path]:
    """Files that belong to the package. User folders are skipped before they are opened, and links are never followed."""
    def unreadable(exc: OSError) -> None:
        raise exc  # a shipped folder that cannot be listed must not pass as empty

    found: list[Path] = []
    for folder, dirnames, filenames in os.walk(root, topdown=True, onerror=unreadable, followlinks=False):
        here = Path(folder)
        if here == root:
            dirnames[:] = [d for d in dirnames if d.lower() not in UNSHIPPED_DIRS]
        dirnames[:] = [d for d in dirnames if not _is_link(os.path.join(folder, d))]
        for name in filenames:
            low = name.lower()
            # The user's own presets, including the private copy of Default. Leftover temp files still count.
            if (here.parent == root and here.name.lower() == "presets" and low.endswith(".json") and
                    name != SHIPPED_PRESET and not low.startswith(".tmp_")):
                continue
            found.append(here / name)
    return found


def _redirected(path: Path, root: Path) -> bool:
    """True for a link or junction of any kind, and for anything that resolves outside the package."""
    info = os.lstat(path)
    if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        return True
    real_root = os.path.normcase(os.path.realpath(root, strict=True))
    real = os.path.normcase(os.path.realpath(path, strict=True))
    return not real.startswith(os.path.join(real_root, ""))


def shipped_preset_problem(root: Path = ROOT) -> str:
    try:
        # Checked before anything is opened: a valid preset somewhere else is not the shipped one.
        if any(_redirected(p, root) for p in (root / "presets", root / "presets" / SHIPPED_PRESET)):
            return "redirected"
        data = (root / "presets" / SHIPPED_PRESET).read_bytes().replace(b"\r\n", b"\n")
        preset = strict_loads(data.decode("utf-8"))
    except (OSError, ValueError, RecursionError):
        return "unreadable"
    if not isinstance(preset, dict) or type(preset.get("version")) is not int or preset["version"] != 3:
        return "not_version_3"
    if "uiMaskFile" in preset or "invertMask" in preset:
        return "names_a_mask"
    if preset.get("toneCurve") == "renofx" or any(k.startswith("renofx") for k in preset):
        return "uses_a_newer_curve"
    return "" if hashlib.sha256(data).hexdigest() == SHIPPED_PRESET_SHA256 else "content_changed"


def tracked_user_files(listing: str) -> list[str]:
    """User files in a NUL-delimited index listing. Windows ignores case in names, so this does too."""
    found: list[str] = []
    for path in filter(None, listing.split("\0")):
        parts = path.lower().split("/")
        own_preset = (len(parts) == 2 and parts[0] == "presets" and parts[1].endswith(".json") and
                      parts[1] != SHIPPED_PRESET.lower())
        temp_file = parts[-1].startswith(".tmp_") and parts[-1].endswith(".json")
        if parts[0] in UNSHIPPED_DIRS or own_preset or temp_file:
            found.append(path)
    return found


def _git_env() -> dict[str, str]:
    """No inherited GIT_DIR, GIT_INDEX_FILE and so on: the index read must be the one in the folder."""
    return {k: v for k, v in os.environ.items() if not k.upper().startswith("GIT_")}


def tracked_runtime_problem(root: Path = ROOT, git: tuple[str, ...] = ("git",),
                            timeout_s: float = 30) -> tuple[str | None, str]:
    """(problem or None, what was checked). Only a source tree without .git may do without an index."""
    if not os.path.lexists(root / ".git"):
        return None, "archive_no_git"
    try:
        proc = subprocess.run([*git, "ls-files", "-z"], cwd=str(root), env=_git_env(), stdin=subprocess.DEVNULL,
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=timeout_s)
    except subprocess.TimeoutExpired:
        return "git_timeout", "checkout"
    except OSError:
        return "git_unavailable", "checkout"
    if proc.returncode != 0:
        return "git_failed", "checkout"
    extra = tracked_user_files(proc.stdout.decode("utf-8", errors="replace"))
    return (f"{len(extra)} tracked" if extra else None), "checkout_index"


def tracked_runtime_control_problem() -> str:
    """Synthetic checkouts: each tracked user file is found, and no answer from Git is never a pass."""
    user_files = ("MASKS/sentinel.png", "masks/sentinel.png", "Screenshots/sentinel.png", "__PyCache__/c.pyc",
                  "presets/Default.local.json", "Presets/Mine.JSON", "presets/.tmp_1_2.json", "src/.TMP_3.json")
    shipped = ("src/a.cpp", "presets/Default.json", "presets/readme.txt", "tools/masks/note.txt", "mask.png")
    if tracked_user_files("\0".join(shipped) + "\0"):
        return "shipped_entry_rejected"
    for rel in user_files:
        if tracked_user_files("\0".join((*shipped, rel)) + "\0") != [rel]:
            return "entry_missed:" + rel
    with tempfile.TemporaryDirectory(prefix="itm_index_") as tmp:
        base = Path(tmp)
        plain = base / "plain"
        plain.mkdir()
        if tracked_runtime_problem(plain, git=(str(base / "no_such_git.exe"),)) != (None, "archive_no_git"):
            return "archive_not_recognized"
        fake = base / "fake"
        (fake / ".git").mkdir(parents=True)
        for want, git in (("git_unavailable", (str(base / "no_such_git.exe"),)),
                          ("git_failed", (sys.executable, "-c", "raise SystemExit(3)")),
                          ("git_timeout", (sys.executable, "-c", "import time; time.sleep(20)"))):
            if tracked_runtime_problem(fake, git=git, timeout_s=1 if want == "git_timeout" else 30)[0] != want:
                return want + "_accepted"
        worktree = base / "worktree"
        worktree.mkdir()
        (worktree / ".git").write_text("gitdir: missing\n", encoding="utf-8")
        if tracked_runtime_problem(worktree, git=(str(base / "no_such_git.exe"),))[0] != "git_unavailable":
            return "worktree_not_recognized"

        def git_ok(repo: Path, *args: str) -> bool:
            return subprocess.run(["git", *args], cwd=str(repo), env=_git_env(), stdin=subprocess.DEVNULL,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30).returncode == 0

        # A real index as well. An archive may be checked on a machine without Git; a checkout may not.
        if not os.path.lexists(ROOT / ".git"):
            try:
                subprocess.run(["git", "--version"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)
            except OSError:
                return ""
        for i, rel in enumerate((None, "MASKS/sentinel.png", "Screenshots/sentinel.png", "presets/Default.local.json")):
            repo = base / f"repo{i}"
            for name in (*shipped, *((rel,) if rel else ())):
                (repo / name).parent.mkdir(parents=True, exist_ok=True)
                (repo / name).write_bytes(b"synthetic")
            try:
                staged = git_ok(repo, "init", "-q", "--template=") and git_ok(repo, "add", "-f", ".")
            except (OSError, subprocess.SubprocessError):
                staged = False
            if not staged:
                return "git_fixture_failed"
            if tracked_runtime_problem(repo) != ("1 tracked" if rel else None, "checkout_index"):
                return "index_control:" + (rel or "clean")
    return ""


def redirected_preset_control_problem() -> str:
    """A junction to a folder with the genuine preset must be refused, as folder and as file."""
    try:
        genuine = (ROOT / "presets" / SHIPPED_PRESET).read_bytes()
    except OSError:
        return "unreadable"
    with tempfile.TemporaryDirectory(prefix="itm_link_") as tmp:
        base = Path(tmp)
        real = base / "real" / "presets"
        real.mkdir(parents=True)
        (real / SHIPPED_PRESET).write_bytes(genuine)
        if shipped_preset_problem(base / "real") != "":
            return "ordinary_folder_rejected"
        (base / "folder").mkdir()
        (base / "leaf" / "presets").mkdir(parents=True)
        for root, link in ((base / "folder", base / "folder" / "presets"),
                           (base / "leaf", base / "leaf" / "presets" / SHIPPED_PRESET)):
            try:
                if os.name == "nt":
                    import _winapi
                    _winapi.CreateJunction(str(real), str(link))
                else:
                    os.symlink(real, link, target_is_directory=True)
            except OSError:
                return "junction_fixture_failed"
            try:
                if shipped_preset_problem(root) != "redirected":
                    return "junction_followed:" + link.name
            finally:
                os.rmdir(link) if os.name == "nt" else os.unlink(link)  # the link only, never its target
        if not (real / SHIPPED_PRESET).is_file():
            return "junction_target_changed"
    return ""


def runtime_exclusion_problem() -> str:
    """Synthetic package: the same private bytes must be ignored in user files and found in shipped ones."""
    secret = b"synthetic-private-sentinel"
    with tempfile.TemporaryDirectory(prefix="itm_scan_") as tmp:
        root = Path(tmp)
        for rel in ("src/a.cpp", "presets/Default.json", "tools/masks/note.txt", "README.md"):
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            (root / rel).write_bytes(b"clean")
        for rel in ("masks/user.png", "MASKS/deep/x.png", "Screenshots/s.png", "presets/Default.local.json",
                    "presets/Mine.json", "__pycache__/c.pyc"):
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            (root / rel).write_bytes(secret)

        def scan() -> list[str]:
            return scan_privacy_and_cleanliness(root, [secret.decode()])

        # A user folder that cannot even be opened: entering it at all is an error.
        real_scandir = os.scandir

        def guarded(path="."):
            if Path(path).parent == root and Path(path).name.lower() in UNSHIPPED_DIRS:
                raise PermissionError("entered an excluded folder")
            return real_scandir(path)

        os.scandir = guarded
        try:
            if scan():
                return "user_file_scanned"
        except PermissionError:
            return "excluded_folder_entered"
        finally:
            os.scandir = real_scandir
        # Excluded names count only at the top level, and only for the user's own files.
        for rel in ("src/a.cpp", "presets/Default.json", "tools/masks/note.txt", "presets/readme.txt", "mask.png"):
            before = (root / rel).read_bytes() if (root / rel).exists() else None
            (root / rel).write_bytes(secret)
            hits = scan()
            if len(hits) != 1 or not hits[0].startswith("privacy:" + Path(rel).name + ":"):
                return "shipped_file_missed:" + rel
            if before is None:
                (root / rel).unlink()
            else:
                (root / rel).write_bytes(before)
        (root / "presets" / ".tmp_1_2.json").write_bytes(b"{}")
        if scan() != ["artifact_residue:.tmp_1_2.json"]:
            return "temp_file_missed"
    return ""


def scan_privacy_and_cleanliness(root: Path = ROOT, extra_tokens: list[str] | None = None) -> list[str]:
    issues: list[str] = []
    bad_exts = {".obj", ".pdb", ".ilk", ".map", ".csv", ".exp", ".lib"}
    files = shipped_files(root)
    for p in files:
        if p.suffix.lower() in bad_exts or p.name.startswith(".tmp_"):
            issues.append(f"artifact_residue:{p.name}")

    # Purely runtime-derived forbidden tokens (zero hardcoded/split personal or game strings)
    tokens: list[tuple[str, bool]] = []
    user = os.environ.get("USERNAME", "")
    if len(user) >= 3:
        tokens.append((user, True))
    home = str(Path.home())
    if len(home) >= 6:
        tokens.append((home, False))
    tokens.append((str(ROOT.parent.parent), False))
    extra = os.environ.get("ITM_FORBIDDEN_TOKENS", "")
    for item in extra.split(";"):
        item = item.strip()
        if len(item) >= 3:
            tokens.append((item, False))
    if extra_tokens is not None:
        tokens = [(t, False) for t in extra_tokens]

    needles: list[tuple[str, bytes, bool]] = []
    for idx, (tok, is_user) in enumerate(tokens):
        lo = tok.lower()
        needles.append((f"ascii_tok_{idx}", lo.encode("ascii", errors="ignore"), is_user))
        needles.append((f"utf16_tok_{idx}", lo.encode("utf-16le", errors="ignore"), is_user))

    prohibited_src = [
        b"dcomp" + b".lib",
        b"dxguid" + b".lib",
        b"comdlg32" + b".lib",
        b"SetWindowsHook" + b"Ex",
        b"WriteProcess" + b"Memory",
        b"ReadProcess" + b"Memory",
        b"CreateRemote" + b"Thread",
        b"Send" + b"Input",
    ]

    # Scan ALL shipped files including verify_itm.py itself
    for p in files:
        data = p.read_bytes()
        low = data.lower()
        for label, needle, is_user in needles:
            if is_user and p == root / "LICENSE":
                continue
            if needle and needle in low:
                issues.append(f"privacy:{p.name}:{label}")
        if p.suffix.lower() in {".cpp", ".h", ".hlsl", ".ps1"}:
            for api in prohibited_src:
                if api.lower() in low:
                    issues.append(f"prohibited_api:{p.name}:{api.decode()}")
    return issues


def main() -> int:
    failures: list[str] = []
    checks = 0

    def record(name: str, ok: bool, detail: str = "") -> None:
        nonlocal checks
        checks += 1
        status = "PASS" if ok else "FAIL"
        print(f"[{status}] {name}" + (f" ({detail})" if detail else ""))
        if not ok:
            failures.append(f"{name}: {detail}")

    record("exe_present", EXE.is_file(), EXE.name)
    if not EXE.is_file():
        return 1

    accepted_forgeries = negative_harness_fixtures()
    record("negative_harness_fixtures_rejected", not accepted_forgeries,
           f"manifest v{MANIFEST_VERSION}" if not accepted_forgeries else ",".join(accepted_forgeries))
    icc_problem = embedded_icc_problem()
    record("embedded_icc_profile_and_notices", not icc_problem, icc_problem or "4344 bytes, sha256 match")
    preset_problem = shipped_preset_problem() or redirected_preset_control_problem()
    record("shipped_default_preset_v3", not preset_problem, preset_problem or "version 3, sha256 match, not redirected")
    tracked_problem, tracked_mode = tracked_runtime_problem()
    exclusion_problem = runtime_exclusion_problem() or tracked_runtime_control_problem() or tracked_problem
    record("runtime_files_excluded", not exclusion_problem,
           exclusion_problem or f"masks, screenshots and user presets never opened or tracked, {tracked_mode}")

    rc, _, _ = run_cmd([str(EXE), "--invalid-flag"], timeout_s=15)
    record("invalid_cli_exit_2", rc == 2, f"rc={rc}")

    rc_bad_smoke, _, _ = run_cmd([str(EXE), "--smoke-ms", "100"], timeout_s=15)
    record("invalid_smoke_range_exit_2", rc_bad_smoke == 2, f"rc={rc_bad_smoke}")

    rc_fail, out_fail, _ = run_cmd([str(EXE), "--selftest-fail-fixture"], timeout_s=300)
    ctl_problems = validate_failure_control(rc_fail, out_fail)
    rows_fail, sum_fail = parse_jsonl(out_fail)
    record(
        "deliberate_failure_detected",
        not ctl_problems,
        f"rc={rc_fail} failed={sum_fail.get('failed') if sum_fail else None}" +
        ("" if not ctl_problems else " " + ";".join(ctl_problems)),
    )
    if ctl_problems and rows_fail:
        for row in rows_fail:
            if row.get("status") in {"fail", "skip"} and row.get("test") != "deliberate_failure_fixture":
                print(f"  fail_control: {row.get('test')} {row.get('status')} {row.get('detail', '')}")

    rc1, out1, _ = run_cmd([str(EXE), "--selftest"], timeout_s=300)
    rows1, sum1 = parse_jsonl(out1)
    rc2, out2, _ = run_cmd([str(EXE), "--selftest"], timeout_s=300)
    rows2, sum2 = parse_jsonl(out2)

    run1_ok = not validate_run(rc1, out1, SELFTEST_RULES)
    run2_ok = not validate_run(rc2, out2, SELFTEST_RULES)
    for label, rc, out, summary in (("selftest_run1_pass", rc1, out1, sum1), ("selftest_run2_pass", rc2, out2, sum2)):
        problems = validate_run(rc, out, SELFTEST_RULES)
        record(label, not problems,
               f"rc={rc} run={summary.get('run') if summary else 0}" + ("" if not problems else " " + ";".join(problems)))

    forged, zeroed = forged_real_log_problems(rc1, out1, SELFTEST_RULES) if run1_ok else (["run1_invalid"], 0)
    record("forged_real_log_mutations_rejected", not forged,
           f"duplicate keys, stripped actual/limit/metrics, zeroed actual ({zeroed} rows one by one), UI mask, RenoFX ITM and Learn HUD rows"
           if not forged else ",".join(forged[:6]))

    if rows1 and rows2 and sum1 is not None and sum2 is not None:
        for label, out in (("run1", out1), ("run2", out2)):
            for row in parse_jsonl(out)[0]:
                if row.get("status") in {"fail", "skip"}:
                    print(f"  {label}: {row.get('test')} {row.get('status')} {row.get('detail', '')}")

        def nondet_filter(rows: list[dict]) -> dict[str, tuple]:
            out = {}
            for r in rows:
                t = r.get("test", "")
                if t.startswith("bench_4k_") or t == "dxbc_disassembly_twosum":
                    continue
                if r.get("status") in {"pass", "fail", "info"}:
                    out[t] = (r.get("status"), round(float(r.get("actual", 0.0)), 6))
            return out

        d1 = nondet_filter(rows1)
        d2 = nondet_filter(rows2)
        record("selftest_deterministic_pair", d1 == d2 and len(d1) >= 20, f"keys={len(d1)}")

        codes = [0.0, 1.0, 8.0, 127.5, 128.0, 192.0, 224.0, 252.0, 253.0, 254.0, 255.0]
        row_map = {r["test"]: r["actual"] for r in rows1 if "actual" in r}
        max_py_err = 0.0
        for idx, c in enumerate(codes):
            epq = tone_ref(c, "smoothPQ")
            era = tone_ref(c, "rational")
            gpq = row_map.get(f"oracle_smooth_pq_code_{idx}")
            gra = row_map.get(f"oracle_rational_code_{idx}")
            if gpq is None or gra is None:
                max_py_err = 999.0
                break
            max_py_err = max(max_py_err, abs(gpq - epq), abs(gra - era))
        record("python_cross_check_11_checkpoints", max_py_err < 1e-4, f"maxErr={max_py_err:.2e}")

        w_scrgb = half_trunc(1207.0 / 80.0)
        record("python_fp16_white_15_0859375", w_scrgb == 15.0859375, f"white={w_scrgb}")

        exp_mean = 7.9012742518519
        got_mean = row_map.get("oracle_twosum_4k_mean", 0.0)
        record("python_twosum_4k_oracle", abs(got_mean - exp_mean) < 2e-6, f"err={abs(got_mean - exp_mean):.2e}")
    else:
        record("selftest_deterministic_pair", False, "invalid_run_log")
        record("python_cross_check_11_checkpoints", False, "invalid_run_log")
        record("python_fp16_white_15_0859375", False, "invalid_run_log")
        record("python_twosum_4k_oracle", False, "invalid_run_log")

    rc_sm, out_sm, _ = run_cmd([str(EXE), "--smoke-ms", "3000"], timeout_s=30)
    _, sum_sm = parse_jsonl(out_sm)
    smoke_problems = validate_run(rc_sm, out_sm, SMOKE_RULES)
    record("smoke_3000_pass", not smoke_problems,
           f"rc={rc_sm} run={sum_sm.get('run') if sum_sm else 0}" +
           ("" if not smoke_problems else " " + ";".join(smoke_problems)))
    forged, zeroed = forged_real_log_problems(rc_sm, out_sm, SMOKE_RULES) if not smoke_problems else (["smoke_invalid"], 0)
    record("forged_smoke_log_mutations_rejected", not forged,
           f"duplicate keys, stripped actual/limit/metrics, zeroed actual ({zeroed} rows one by one)"
           if not forged else ",".join(forged[:6]))

    scan_issues = scan_privacy_and_cleanliness()
    record("privacy_and_cleanliness_scan", len(scan_issues) == 0,
           "clean" if not scan_issues else ",".join(scan_issues[:10]))

    print(f"SUMMARY: checks={checks} failed={len(failures)}")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
