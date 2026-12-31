#!/usr/bin/env python3
"""Offline optical subpixel stitcher for microscope_app scan directories.

Reads ``scan_capture.mkv`` and ``scan_metadata.json`` from a scan directory,
subsamples each strip to well-spaced keyframes (~28% of frame height apart),
pre-fits global optical scale and camera tilt, refines intra-strip keyframe
positions and inter-strip column overlaps via ambiguity-guarded subpixel
normalized cross-correlation, applies smooth bright-field vignette correction,
and blends keyframes with sharp center-weighted cosine^4 feathering and bicubic
subpixel resampling into a lossless TIFF.

Usage:
    .venv/Scripts/python.exe scripts/stitch_scan.py videos/scan_region_01_1795982744
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import gc
import json
import os
import struct
import threading
import time
import zlib
from pathlib import Path

import cv2
import numpy as np


def _rotate_frame(bgr: np.ndarray, rot_deg: int) -> np.ndarray:
    if rot_deg == 90:
        return cv2.rotate(bgr, cv2.ROTATE_90_CLOCKWISE)
    if rot_deg == 180:
        return cv2.rotate(bgr, cv2.ROTATE_180)
    if rot_deg == 270:
        return cv2.rotate(bgr, cv2.ROTATE_90_COUNTERCLOCKWISE)
    return bgr


def _subpixel_peak(res: np.ndarray, mx: int, my: int) -> tuple[float, float]:
    sx, sy = float(mx), float(my)
    if 1 <= mx < res.shape[1] - 1:
        vl, vc, vr = float(res[my, mx - 1]), float(res[my, mx]), float(res[my, mx + 1])
        denom = vl - 2.0 * vc + vr
        if abs(denom) > 1e-9:
            delta = 0.5 * (vl - vr) / denom
            if abs(delta) <= 1.0:
                sx += delta
    if 1 <= my < res.shape[0] - 1:
        vu, vc, vd = float(res[my - 1, mx]), float(res[my, mx]), float(res[my + 1, mx])
        denom = vu - 2.0 * vc + vd
        if abs(denom) > 1e-9:
            delta = 0.5 * (vu - vd) / denom
            if abs(delta) <= 1.0:
                sy += delta
    return sx, sy


def _peak_margin(res: np.ndarray, mx: int, my: int, suppress_rad: int) -> float:
    """Return (best_peak - best_second_peak) outside a suppression box around (mx, my).

    Rejects periodic patterns (halftone dot grids, ruled lines) where multiple shifted
    peaks have nearly identical NCC scores.
    """
    best_val = float(res[my, mx])
    h, w = res.shape
    y0 = max(0, my - suppress_rad)
    y1 = min(h, my + suppress_rad + 1)
    x0 = max(0, mx - suppress_rad)
    x1 = min(w, mx + suppress_rad + 1)
    if y0 == 0 and y1 == h and x0 == 0 and x1 == w:
        return best_val
    masked = res.copy()
    masked[y0:y1, x0:x1] = -2.0
    second_val = float(masked.max())
    return best_val - second_val


def _highpass_channel(img_bgr: np.ndarray, bg_gray: np.ndarray | None, chan: int) -> np.ndarray:
    ch = img_bgr[:, :, chan].astype(np.float32)
    if bg_gray is not None:
        ch = ch - bg_gray
    h, w = ch.shape
    small = cv2.resize(ch, (max(1, w // 4), max(1, h // 4)), interpolation=cv2.INTER_AREA)
    low_small = cv2.GaussianBlur(small, (0, 0), 25.0 / 4.0)
    low = cv2.resize(low_small, (w, h), interpolation=cv2.INTER_LINEAR)
    return ch - low


def _select_strip_keyframes(
    idxs: list[int],
    init_x: np.ndarray,
    init_y: np.ndarray,
    target_step_px: float,
    min_stride: int = 1,
) -> list[int]:
    """Select well-spaced keyframes along a strip so overlap stays ~65-75%."""
    if len(idxs) <= 2:
        return list(idxs)

    picked = [idxs[0]]
    last_i = idxs[0]
    last_k = 0
    for k in range(1, len(idxs) - 1):
        if k - last_k < min_stride:
            continue
        cur_i = idxs[k]
        dist = float(np.hypot(init_x[cur_i] - init_x[last_i], init_y[cur_i] - init_y[last_i]))
        if dist >= target_step_px:
            # Avoid large step overshoots (e.g. high-speed 3000 mm/min scans) by picking
            # the preceding frame when it already achieves >= 45% of target_step_px.
            if k - 1 > last_k and (k - 1 - last_k) >= min_stride and dist > target_step_px * 1.25:
                prev_i = idxs[k - 1]
                pdist = float(np.hypot(init_x[prev_i] - init_x[last_i], init_y[prev_i] - init_y[last_i]))
                if pdist >= target_step_px * 0.45:
                    picked.append(prev_i)
                    last_i = prev_i
                    last_k = k - 1
                    dist2 = float(np.hypot(init_x[cur_i] - init_x[last_i], init_y[cur_i] - init_y[last_i]))
                    if dist2 >= target_step_px and (k - last_k) >= min_stride:
                        picked.append(cur_i)
                        last_i = cur_i
                        last_k = k
                    continue
            picked.append(cur_i)
            last_i = cur_i
            last_k = k

    end_i = idxs[-1]
    if end_i != picked[-1]:
        end_dist = float(np.hypot(init_x[end_i] - init_x[picked[-1]], init_y[end_i] - init_y[picked[-1]]))
        if end_dist < target_step_px * 0.25 and len(picked) >= 2:
            picked[-1] = end_i
        else:
            picked.append(end_i)
    return picked


def _match_pair_subpixel(
    hp_a: np.ndarray,
    hp_b: np.ndarray,
    pred_fdx: float,
    pred_fdy: float,
    search_rx: int = 28,
    search_ry: int = 52,
    ds: int = 2,
    suppress_zero_shift: bool = False,
) -> tuple[float, float, float, float, float] | None:
    """Measure feature shift (fdx, fdy) where feature at (u, v) in A moves to (u+fdx, v+fdy) in B.

    Returns (fdx, fdy, corr, patch_std, peak_margin) or None if overlap is too small.
    """
    H, W = hp_a.shape
    pdx_i = int(round(pred_fdx))
    pdy_i = int(round(pred_fdy))

    px0 = max(40, -pdx_i + search_rx + 8)
    px1 = min(W - 40, W - pdx_i - search_rx - 8)
    py0 = max(40, -pdy_i + search_ry + 8)
    py1 = min(H - 40, H - pdy_i - search_ry - 8)
    if px1 - px0 < 200 or py1 - py0 < 200:
        return None

    patch_full = hp_a[py0:py1, px0:px1]
    patch_std = float(patch_full.std())
    if patch_std < 2.5:
        return 0.0, 0.0, 0.0, patch_std, 0.0

    sx0 = px0 + pdx_i - search_rx
    sy0 = py0 + pdy_i - search_ry
    sx1 = px1 + pdx_i + search_rx
    sy1 = py1 + pdy_i + search_ry
    search_full = hp_b[sy0:sy1, sx0:sx1]

    if ds > 1:
        p_s = cv2.resize(patch_full, (patch_full.shape[1] // ds, patch_full.shape[0] // ds), interpolation=cv2.INTER_AREA)
        s_s = cv2.resize(search_full, (search_full.shape[1] // ds, search_full.shape[0] // ds), interpolation=cv2.INTER_AREA)
        if s_s.shape[0] <= p_s.shape[0] + 2 or s_s.shape[1] <= p_s.shape[1] + 2:
            return None
        res_c = cv2.matchTemplate(s_s, p_s, cv2.TM_CCOEFF_NORMED)
        if suppress_zero_shift:
            # Mask out static sensor dust / illumination residual near (fdx=0, fdy=0)
            zx = int(round((px0 - sx0) / ds))
            zy = int(round((py0 - sy0) / ds))
            zr = max(4, 14 // ds)
            zy0, zy1 = max(0, zy - zr), min(res_c.shape[0], zy + zr + 1)
            zx0, zx1 = max(0, zx - zr), min(res_c.shape[1], zx + zr + 1)
            if zy1 > zy0 and zx1 > zx0:
                res_c[zy0:zy1, zx0:zx1] = -2.0
        _, _, _, ml_c = cv2.minMaxLoc(res_c)
        margin = _peak_margin(res_c, ml_c[0], ml_c[1], suppress_rad=max(4, 14 // ds))
        cdx = (sx0 + ml_c[0] * ds) - px0
        cdy = (sy0 + ml_c[1] * ds) - py0
    else:
        res_c = cv2.matchTemplate(search_full, patch_full, cv2.TM_CCOEFF_NORMED)
        if suppress_zero_shift:
            zx = px0 - sx0
            zy = py0 - sy0
            zr = 14
            zy0, zy1 = max(0, zy - zr), min(res_c.shape[0], zy + zr + 1)
            zx0, zx1 = max(0, zx - zr), min(res_c.shape[1], zx + zr + 1)
            if zy1 > zy0 and zx1 > zx0:
                res_c[zy0:zy1, zx0:zx1] = -2.0
        _, _, _, ml_c = cv2.minMaxLoc(res_c)
        margin = _peak_margin(res_c, ml_c[0], ml_c[1], suppress_rad=14)
        cdx = (sx0 + ml_c[0]) - px0
        cdy = (sy0 + ml_c[1]) - py0

    rad = 6
    rx0 = max(0, px0 + cdx - rad)
    ry0 = max(0, py0 + cdy - rad)
    rx1 = min(W, px1 + cdx + rad)
    ry1 = min(H, py1 + cdy + rad)
    pw = px1 - px0
    ph = py1 - py0
    if rx1 - rx0 <= pw or ry1 - ry0 <= ph:
        return None

    res_f = cv2.matchTemplate(hp_b[ry0:ry1, rx0:rx1], patch_full, cv2.TM_CCOEFF_NORMED)
    _, max_val, _, max_loc = cv2.minMaxLoc(res_f)
    sub_x, sub_y = _subpixel_peak(res_f, max_loc[0], max_loc[1])
    fdx = (rx0 + sub_x) - px0
    fdy = (ry0 + sub_y) - py0
    return fdx, fdy, float(max_val), patch_std, float(margin)


def _solve_global_pose_graph_cg(
    x0: np.ndarray,
    y0: np.ndarray,
    edges: list[tuple[int, int, float, float, float]],
    anchor_weight: float = 0.01,
    max_iter: int = 600,
    tol: float = 1e-6,
) -> tuple[np.ndarray, np.ndarray]:
    """Solve sparse 2D pose graph (x_j - x_i = dx_ij, y_j - y_i = dy_ij) via matrix-free CG.

    Uses O(N + E) memory so it scales cleanly from 50 to 10,000+ keyframes without scipy.
    """
    n = len(x0)
    if n <= 1 or not edges:
        return x0.copy(), y0.copy()

    ii = np.array([e[0] for e in edges], dtype=np.int32)
    jj = np.array([e[1] for e in edges], dtype=np.int32)
    dxs = np.array([e[2] for e in edges], dtype=np.float64)
    dys = np.array([e[3] for e in edges], dtype=np.float64)
    ws = np.array([e[4] for e in edges], dtype=np.float64)

    diag = np.full(n, anchor_weight, dtype=np.float64)
    np.add.at(diag, ii, ws)
    np.add.at(diag, jj, ws)
    inv_diag = 1.0 / np.maximum(diag, 1e-12)

    def _solve_1d(p0: np.ndarray, dps: np.ndarray) -> np.ndarray:
        b = anchor_weight * p0
        np.add.at(b, ii, -ws * dps)
        np.add.at(b, jj, ws * dps)

        def _matvec(v: np.ndarray) -> np.ndarray:
            out = anchor_weight * v
            diff = ws * (v[ii] - v[jj])
            np.add.at(out, ii, diff)
            np.add.at(out, jj, -diff)
            return out

        x = p0.copy()
        r = b - _matvec(x)
        z = inv_diag * r
        p = z.copy()
        rz = float(np.dot(r, z))
        b_norm = max(1.0, float(np.linalg.norm(b)))
        for _ in range(max_iter):
            if float(np.linalg.norm(r)) <= tol * b_norm:
                break
            Ap = _matvec(p)
            pAp = float(np.dot(p, Ap))
            if pAp <= 1e-18:
                break
            alpha = rz / pAp
            x += alpha * p
            r -= alpha * Ap
            z = inv_diag * r
            rz_new = float(np.dot(r, z))
            p = z + (rz_new / max(rz, 1e-30)) * p
            rz = rz_new
        return x

    return _solve_1d(x0, dxs), _solve_1d(y0, dys)


def _solve_strip_positions(
    x0: np.ndarray,
    y0: np.ndarray,
    opt_edges: list[tuple[int, int, float, float, float]],
    pose_edge_weight: float = 4.0,
    node_anchor_weight: float = 0.08,
) -> tuple[np.ndarray, np.ndarray]:
    """Solve 1D weighted pose graph per axis for a single strip's keyframes.

    Includes both consecutive stage-pose edges and a gentle per-keyframe spring
    anchor to the globally calibrated stage trajectory so long blank or periodic
    regions can never collapse or random-walk away from true stage geometry.
    """
    n = len(x0)
    if n <= 1:
        return x0.copy(), y0.copy()

    Ax = np.zeros((n, n), dtype=np.float64)
    bx = np.zeros(n, dtype=np.float64)
    Ay = np.zeros((n, n), dtype=np.float64)
    by = np.zeros(n, dtype=np.float64)

    for k in range(n):
        Ax[k, k] += node_anchor_weight
        bx[k] += node_anchor_weight * x0[k]
        Ay[k, k] += node_anchor_weight
        by[k] += node_anchor_weight * y0[k]

    for k in range(n - 1):
        dx_p = x0[k + 1] - x0[k]
        dy_p = y0[k + 1] - y0[k]
        w = pose_edge_weight
        Ax[k, k] += w
        Ax[k + 1, k + 1] += w
        Ax[k, k + 1] -= w
        Ax[k + 1, k] -= w
        bx[k] -= w * dx_p
        bx[k + 1] += w * dx_p

        Ay[k, k] += w
        Ay[k + 1, k + 1] += w
        Ay[k, k + 1] -= w
        Ay[k + 1, k] -= w
        by[k] -= w * dy_p
        by[k + 1] += w * dy_p

    for i, j, dx_m, dy_m, w in opt_edges:
        Ax[i, i] += w
        Ax[j, j] += w
        Ax[i, j] -= w
        Ax[j, i] -= w
        bx[i] -= w * dx_m
        bx[j] += w * dx_m

        Ay[i, i] += w
        Ay[j, j] += w
        Ay[i, j] -= w
        Ay[j, i] -= w
        by[i] -= w * dy_m
        by[j] += w * dy_m

    return np.linalg.solve(Ax, bx), np.linalg.solve(Ay, by)


def _make_feather_weight(h: int, w: int, power: float = 4.0) -> np.ndarray:
    """Sharp center-weighted cosine^power mask so frame centers dominate overlaps."""
    wy = np.sin(np.pi * (np.arange(h, dtype=np.float32) + 0.5) / h) ** power
    wx = np.sin(np.pi * (np.arange(w, dtype=np.float32) + 0.5) / w) ** power
    mask = np.outer(wy, wx)
    return np.maximum(mask, 1e-5).astype(np.float32)


class _KeyframeStore:
    """In-RAM or flat-file disk-backed JPEG-98 keyframe cache (thread-safe reads)."""

    def __init__(self, disk_path: Path | None = None):
        self.disk_path = disk_path
        self._mem: dict[int, np.ndarray] = {}
        self._disk_index: dict[int, tuple[int, int]] = {}
        self._wfp = open(disk_path, "wb") if disk_path is not None else None
        self._total_bytes = 0
        self._tls = threading.local()
        self._rfps: list = []
        self._lock = threading.Lock()

    def put(self, f_idx: int, jpg_buf: np.ndarray) -> None:
        raw = jpg_buf.tobytes()
        n = len(raw)
        self._total_bytes += n
        if self._wfp is not None:
            off = self._wfp.tell()
            self._wfp.write(raw)
            self._disk_index[f_idx] = (off, n)
        else:
            self._mem[f_idx] = jpg_buf

    def finish_writes(self) -> None:
        if self._wfp is not None:
            self._wfp.flush()
            self._wfp.close()
            self._wfp = None

    def __contains__(self, f_idx: int) -> bool:
        return (f_idx in self._disk_index) if self.disk_path is not None else (f_idx in self._mem)

    def __len__(self) -> int:
        return len(self._disk_index) if self.disk_path is not None else len(self._mem)

    def keys(self):
        return self._disk_index.keys() if self.disk_path is not None else self._mem.keys()

    @property
    def total_bytes(self) -> int:
        return self._total_bytes

    def _get_rfp(self):
        rfp = getattr(self._tls, "rfp", None)
        if rfp is None:
            rfp = open(self.disk_path, "rb")
            self._tls.rfp = rfp
            with self._lock:
                self._rfps.append(rfp)
        return rfp

    def get_bgr(self, f_idx: int) -> np.ndarray:
        if self.disk_path is not None:
            off, n = self._disk_index[f_idx]
            rfp = self._get_rfp()
            rfp.seek(off)
            raw = rfp.read(n)
            arr = np.frombuffer(raw, dtype=np.uint8)
            return cv2.imdecode(arr, cv2.IMREAD_COLOR)
        return cv2.imdecode(self._mem[f_idx], cv2.IMREAD_COLOR)

    def close(self) -> None:
        if self._wfp is not None:
            try:
                self._wfp.close()
            except Exception:
                pass
            self._wfp = None
        for rfp in self._rfps:
            try:
                rfp.close()
            except Exception:
                pass
        self._rfps.clear()
        self._mem.clear()
        self._disk_index.clear()
        if self.disk_path is not None and self.disk_path.exists():
            try:
                self.disk_path.unlink()
            except Exception:
                pass


class _StreamingBigTiffWriter:
    """Zero-dependency streaming BigTIFF writer (RGB8, Deflate + Horizontal Predictor).

    Writes Y-bands directly to disk with 64-bit offsets so arbitrarily large
    gigapixel mosaics (>4 GB) stream out in constant RAM.
    """

    def __init__(self, path: Path, width: int, height: int, rows_per_strip: int = 64, compress_level: int = 3):
        self.path = Path(path)
        self.width = int(width)
        self.height = int(height)
        self.rows_per_strip = int(rows_per_strip)
        self.compress_level = int(compress_level)
        self.offsets: list[int] = []
        self.bytecounts: list[int] = []
        self.rows_written = 0
        self.fp = open(self.path, "wb")
        self.fp.write(struct.pack("<2sHHHQ", b"II", 43, 8, 0, 0))
        self._pool = ThreadPoolExecutor(max_workers=min(8, max(1, os.cpu_count() or 4)))

    @staticmethod
    def _encode_strip(strip_bgr: np.ndarray, level: int) -> bytes:
        rgb = np.ascontiguousarray(strip_bgr[:, :, ::-1])
        pred = np.empty_like(rgb)
        pred[:, 0, :] = rgb[:, 0, :]
        if rgb.shape[1] > 1:
            pred[:, 1:, :] = rgb[:, 1:, :] - rgb[:, :-1, :]
        return zlib.compress(pred.tobytes(), level)

    def write_band_bgr(self, band_bgr: np.ndarray) -> None:
        h = band_bgr.shape[0]
        slices = [band_bgr[y:min(h, y + self.rows_per_strip)] for y in range(0, h, self.rows_per_strip)]
        if len(slices) > 1:
            compressed = list(self._pool.map(lambda s: self._encode_strip(s, self.compress_level), slices))
        else:
            compressed = [self._encode_strip(slices[0], self.compress_level)]
        for comp in compressed:
            self.offsets.append(self.fp.tell())
            self.bytecounts.append(len(comp))
            self.fp.write(comp)
        self.rows_written += h

    def close(self) -> None:
        try:
            self._pool.shutdown(wait=True)
            if self.rows_written != self.height:
                raise RuntimeError(f"BigTIFF row mismatch: expected {self.height}, wrote {self.rows_written}")
            n_strips = len(self.offsets)
            if n_strips > 1:
                off_pos = self.fp.tell()
                self.fp.write(struct.pack(f"<{n_strips}Q", *self.offsets))
                bc_pos = self.fp.tell()
                self.fp.write(struct.pack(f"<{n_strips}Q", *self.bytecounts))
            else:
                off_pos = self.offsets[0]
                bc_pos = self.bytecounts[0]

            ifd_pos = self.fp.tell()
            entries = [
                (256, 4, 1, struct.pack("<Q", self.width)),
                (257, 4, 1, struct.pack("<Q", self.height)),
                (258, 3, 3, struct.pack("<HHH2x", 8, 8, 8)),
                (259, 3, 1, struct.pack("<Q", 8)),  # ADOBE_DEFLATE
                (262, 3, 1, struct.pack("<Q", 2)),  # RGB
                (273, 16, n_strips, struct.pack("<Q", off_pos)),
                (274, 3, 1, struct.pack("<Q", 1)),  # TOPLEFT
                (277, 3, 1, struct.pack("<Q", 3)),
                (278, 4, 1, struct.pack("<Q", self.rows_per_strip)),
                (279, 16, n_strips, struct.pack("<Q", bc_pos)),
                (284, 3, 1, struct.pack("<Q", 1)),  # CONTIG
                (317, 3, 1, struct.pack("<Q", 2)),  # HORIZONTAL predictor
            ]
            self.fp.write(struct.pack("<Q", len(entries)))
            for tag, typ, cnt, val8 in entries:
                self.fp.write(struct.pack("<HHQ", tag, typ, cnt) + val8)
            self.fp.write(struct.pack("<Q", 0))
            self.fp.seek(8)
            self.fp.write(struct.pack("<Q", ifd_pos))
        finally:
            self.fp.close()


def _iter_selected_frames(mkv_path: Path, selected: set[int], max_idx: int, rot_deg: int):
    """Stream MKV sequentially, decoding only frame indices in `selected`."""
    cap = cv2.VideoCapture(str(mkv_path))
    if not cap.isOpened():
        raise RuntimeError(f"Could not open video: {mkv_path}")
    try:
        idx = 0
        while idx <= max_idx:
            if idx in selected:
                ok, bgr = cap.read()
                if not ok:
                    break
                yield idx, _rotate_frame(bgr, rot_deg)
            else:
                if not cap.grab():
                    break
            idx += 1
    finally:
        cap.release()


def stitch_scan(
    scan_dir: Path,
    output_path: Path | None = None,
    *,
    flatfield: bool = True,
    frame_stride: int = 1,
    keyframe_step_frac: float = 0.28,
    min_corr: float = 0.74,
    min_peak_margin: float = 0.05,
    save_debug_dir: Path | None = None,
) -> Path:
    t0 = time.perf_counter()
    meta_path = scan_dir / "scan_metadata.json"
    mkv_path = scan_dir / "scan_capture.mkv"
    if not meta_path.is_file() or not mkv_path.is_file():
        raise FileNotFoundError(f"Expected scan_metadata.json and scan_capture.mkv in {scan_dir}")

    meta = json.loads(meta_path.read_text(encoding="utf-8"))
    frames_meta = meta["frames"]
    n_meta = len(frames_meta)
    if n_meta == 0:
        raise RuntimeError("No frames recorded in scan_metadata.json.")

    scale_x = float(meta.get("scan_scale_x_px_per_mm") or meta["pixel_scale_px_per_mm"])
    scale_y = float(meta.get("scan_scale_y_px_per_mm") or meta["pixel_scale_px_per_mm"])
    rot_deg = int(meta.get("scan_camera_rotation_deg", 0))
    x_min = float(meta["scan_area_mm"]["x_min"])
    y_min = float(meta["scan_area_mm"]["y_min"])
    x_max = float(meta["scan_area_mm"]["x_max"])
    y_max = float(meta["scan_area_mm"]["y_max"])

    print(f"Scanning MKV (single-pass keyframe decode): {mkv_path} ({n_meta} metadata frames, scale={scale_x:.2f}x{scale_y:.2f} px/mm)", flush=True)

    # --- Select well-spaced keyframes per strip BEFORE decoding MKV ---
    # Read frame size from first frame quickly
    cap0 = cv2.VideoCapture(str(mkv_path))
    if not cap0.isOpened():
        raise RuntimeError(f"Could not open video: {mkv_path}")
    ok0, first_bgr = cap0.read()
    cap0.release()
    if not ok0 or first_bgr is None:
        raise RuntimeError("No frames decoded from MKV.")
    first_bgr = _rotate_frame(first_bgr, rot_deg)
    H, W = first_bgr.shape[:2]
    del first_bgr

    fov_x_mm = W / scale_x
    fov_y_mm = H / scale_y

    stage_x_mm = np.array([float(fr["stage_x_mm"]) for fr in frames_meta], dtype=np.float64)
    stage_y_mm = np.array([float(fr["stage_y_mm"]) for fr in frames_meta], dtype=np.float64)
    init_x_all = (stage_x_mm - fov_x_mm / 2.0 - x_min) * scale_x
    init_y_all = (stage_y_mm - fov_y_mm / 2.0 - y_min) * scale_y
    seg_arr = np.array([int(fr["segment_number"]) for fr in frames_meta], dtype=np.int32)

    segs_all: dict[int, list[int]] = {}
    for i, s in enumerate(seg_arr):
        segs_all.setdefault(int(s), []).append(i)
    seg_ids = sorted(segs_all.keys())

    target_step_px = max(64.0, min(H * 0.45, H * float(keyframe_step_frac)))
    kf_segs: dict[int, list[int]] = {}
    all_keyframes: list[int] = []
    for sid in seg_ids:
        kfs = _select_strip_keyframes(segs_all[sid], init_x_all, init_y_all, target_step_px, min_stride=max(1, frame_stride))
        kf_segs[sid] = kfs
        all_keyframes.extend(kfs)

    all_keyframes.sort()
    kf_set = set(all_keyframes)
    kf_to_pos = {f_idx: pos for pos, f_idx in enumerate(all_keyframes)}
    n_kf = len(all_keyframes)
    print(f"Selected {n_kf}/{n_meta} keyframes across {len(seg_ids)} strips (target step={target_step_px:.0f} px)", flush=True)

    # --- Single MKV pass: decode ONLY selected keyframes and cache (RAM or disk for large scans) ---
    use_disk_cache = n_kf > 2500
    cache_path = (scan_dir / ".stitch_kf_cache.bin") if use_disk_cache else None
    kf_store = _KeyframeStore(disk_path=cache_path)
    try:
        return _stitch_scan_impl(
            scan_dir=scan_dir,
            output_path=output_path,
            mkv_path=mkv_path,
            t0=t0,
            H=H,
            W=W,
            scale_x=scale_x,
            scale_y=scale_y,
            rot_deg=rot_deg,
            x_min=x_min,
            y_min=y_min,
            x_max=x_max,
            y_max=y_max,
            fov_x_mm=fov_x_mm,
            fov_y_mm=fov_y_mm,
            stage_x_mm=stage_x_mm,
            stage_y_mm=stage_y_mm,
            init_x_all=init_x_all,
            init_y_all=init_y_all,
            seg_arr=seg_arr,
            seg_ids=seg_ids,
            kf_segs=kf_segs,
            all_keyframes=all_keyframes,
            kf_set=kf_set,
            kf_to_pos=kf_to_pos,
            n_kf=n_kf,
            kf_store=kf_store,
            flatfield=flatfield,
            min_corr=min_corr,
            min_peak_margin=min_peak_margin,
            save_debug_dir=save_debug_dir,
        )
    finally:
        kf_store.close()


def _stitch_scan_impl(
    *,
    scan_dir: Path,
    output_path: Path | None,
    mkv_path: Path,
    t0: float,
    H: int,
    W: int,
    scale_x: float,
    scale_y: float,
    rot_deg: int,
    x_min: float,
    y_min: float,
    x_max: float,
    y_max: float,
    fov_x_mm: float,
    fov_y_mm: float,
    stage_x_mm: np.ndarray,
    stage_y_mm: np.ndarray,
    init_x_all: np.ndarray,
    init_y_all: np.ndarray,
    seg_arr: np.ndarray,
    seg_ids: list[int],
    kf_segs: dict[int, list[int]],
    all_keyframes: list[int],
    kf_set: set[int],
    kf_to_pos: dict[int, int],
    n_kf: int,
    kf_store: _KeyframeStore,
    flatfield: bool,
    min_corr: float,
    min_peak_margin: float,
    save_debug_dir: Path | None,
) -> Path:
    sample_step = max(1, n_kf // 64)
    sample_kf_positions = set(range(0, n_kf, sample_step))
    samples: list[np.ndarray] = []
    t_dec = time.perf_counter()
    log_every = 1000 if n_kf > 2500 else 400
    for f_idx, bgr in _iter_selected_frames(mkv_path, kf_set, max(all_keyframes), rot_deg):
        pos = kf_to_pos[f_idx]
        if pos in sample_kf_positions:
            samples.append(bgr.copy())
        ok_enc, buf = cv2.imencode(".jpg", bgr, [cv2.IMWRITE_JPEG_QUALITY, 98])
        if ok_enc:
            kf_store.put(f_idx, buf)
        if (len(kf_store) % log_every) == 0:
            dt = time.perf_counter() - t_dec
            eta = dt * (n_kf - len(kf_store)) / max(1, len(kf_store))
            print(f"  Decoded {len(kf_store)}/{n_kf} keyframes ({dt:.1f}s elapsed, ~{eta:.0f}s left)...", flush=True)
    kf_store.finish_writes()

    if not samples or len(kf_store) == 0:
        raise RuntimeError("No keyframes decoded from MKV.")
    cache_kind = f"disk {kf_store.disk_path.name}" if kf_store.disk_path is not None else "RAM"
    print(f"  Decoded & cached {len(kf_store)} keyframes in {time.perf_counter() - t_dec:.1f}s "
          f"({kf_store.total_bytes / 1e6:.1f} MB in {cache_kind})", flush=True)

    sample_stack = np.stack(samples, axis=0).astype(np.float32)
    del samples
    chan_means = sample_stack.mean(axis=(0, 1, 2), dtype=np.float64)
    best_chan = int(np.argmax(chan_means))
    bright_bgr = np.percentile(sample_stack, 80, axis=0).astype(np.float32)
    bg_median = np.median(sample_stack[:, :, :, best_chan], axis=0).astype(np.float32)
    del sample_stack
    gc.collect()

    print(f"Frame size {W}x{H}, mean BGR={chan_means.round(1).tolist()} -> tracking on channel {best_chan}", flush=True)

    if flatfield:
        vignette = cv2.GaussianBlur(bright_bgr, (0, 0), 90.0)
        center_val = vignette[H // 2 - 64:H // 2 + 64, W // 2 - 64:W // 2 + 64].mean(axis=(0, 1))
        gain_map: np.ndarray | None = np.ones_like(vignette, dtype=np.float32)
        for c in range(3):
            if center_val[c] > 20.0:
                gain_map[:, :, c] = np.clip(center_val[c] / np.maximum(vignette[:, :, c], 1.0), 0.80, 1.25)
        del vignette
    else:
        gain_map = None
    del bright_bgr

    _get_kf_bgr = kf_store.get_bgr

    if len(seg_ids) >= 2:
        nom_step_px = float(np.median([
            np.median(init_x_all[kf_segs[seg_ids[i + 1]]]) - np.median(init_x_all[kf_segs[seg_ids[i]]])
            for i in range(len(seg_ids) - 1)
        ]))
        nom_ov_w = int(round(W - nom_step_px))
    else:
        nom_ov_w = W // 4
    r_margin_r = 4 if nom_ov_w < 120 else 20
    r_pw_est = min(40, max(24, nom_ov_w - 24)) if nom_ov_w < 120 else min(220, max(60, nom_ov_w - 44))
    r_px0 = max(0, min(W - 32, W - r_pw_est - r_margin_r))
    r_px1 = W - r_margin_r

    # --- Step 1: Intra-strip optical registration from cached keyframes (parallel per strip) ---
    print("\n--- Step 1: Keyframe intra-strip optical registration ---", flush=True)
    right_band_stds = np.zeros(n_kf, dtype=np.float32)
    raw_edges_by_seg: dict[int, list[tuple[int, int, float, float, float, float, float, int]]] = {sid: [] for sid in seg_ids}
    decoded_kfs = set(kf_store.keys())

    def _process_strip_step1(sid: int):
        kfs = [f for f in kf_segs[sid] if f in decoded_kfs]
        n_strip_kfs = len(kfs)
        edges: list[tuple[int, int, float, float, float, float, float, int]] = []
        r_stds_local: list[tuple[int, float]] = []
        scales_y_local: list[float] = []
        tilts_x_local: list[float] = []
        rej_a = rej_s = rej_o = 0
        prev_hp: np.ndarray | None = None
        prev_fidx = -1
        for k_cur, f_idx in enumerate(kfs):
            bgr = _get_kf_bgr(f_idx)
            cur_hp = _highpass_channel(bgr, bg_median, best_chan)
            del bgr
            r_stds_local.append((kf_to_pos[f_idx], float(cur_hp[80:H - 80, r_px0:r_px1].std())))
            if prev_hp is not None:
                k_prev = k_cur - 1
                pred_dx = float(init_x_all[f_idx] - init_x_all[prev_fidx])
                pred_dy = float(init_y_all[f_idx] - init_y_all[prev_fidx])
                is_endpoint = (k_prev == 0) or (k_cur >= n_strip_kfs - 1)
                base_ry = 210 if is_endpoint else 96
                avail_ry = max(56, min(base_ry, (H - 80 - 220 - int(abs(pred_dy))) // 2 - 8))
                suppress_zero = float(np.hypot(pred_dx, pred_dy)) > 35.0
                m = _match_pair_subpixel(
                    prev_hp, cur_hp, -pred_dx, -pred_dy,
                    search_rx=48, search_ry=avail_ry, ds=2,
                    suppress_zero_shift=suppress_zero,
                )
                if m is not None:
                    fdx, fdy, corr, pstd, margin = m
                    meas_dx = -fdx
                    meas_dy = -fdy
                    corr_ok = (
                        (corr >= min_corr and margin >= min_peak_margin)
                        or (corr >= max(0.60, min_corr - 0.14) and margin >= max(0.05, min_peak_margin))
                        or (corr >= 0.42 and margin >= max(0.09, min_peak_margin * 1.6))
                    )
                    if pstd >= 2.5 and corr_ok:
                        if suppress_zero and np.hypot(meas_dx, meas_dy) < 12.0:
                            rej_s += 1
                        elif abs(meas_dx - pred_dx) < 44.0 and abs(meas_dy - pred_dy) < (avail_ry - 5.0):
                            dy_mm = float(stage_y_mm[f_idx] - stage_y_mm[prev_fidx])
                            edges.append((k_prev, k_cur, meas_dx, meas_dy, corr, margin, dy_mm, avail_ry))
                            if (not is_endpoint) and abs(dy_mm) > 0.12 and abs(meas_dy) > 80.0 and corr >= min_corr and margin >= max(0.06, min_peak_margin):
                                scales_y_local.append(meas_dy / dy_mm)
                                tilts_x_local.append(meas_dx / meas_dy)
                        else:
                            rej_o += 1
                    elif pstd >= 2.5 and corr >= max(0.60, min_corr - 0.14) and margin < min_peak_margin:
                        rej_a += 1
            prev_hp = cur_hp
            prev_fidx = f_idx
        return sid, edges, r_stds_local, scales_y_local, tilts_x_local, rej_a, rej_s, rej_o

    t_s1 = time.perf_counter()
    obs_scales_y: list[float] = []
    obs_tilts_x: list[float] = []
    rejected_ambig = 0
    rejected_static = 0
    rejected_outlier = 0

    n_workers_s1 = min(8, len(seg_ids), max(1, os.cpu_count() or 4)) if n_kf > 400 else 1
    if n_workers_s1 > 1:
        with ThreadPoolExecutor(max_workers=n_workers_s1) as pool:
            done_cnt = 0
            for sid, edges, r_stds_local, sy_l, tx_l, ra, rs, ro in pool.map(_process_strip_step1, seg_ids):
                raw_edges_by_seg[sid] = edges
                for pos_i, val in r_stds_local:
                    right_band_stds[pos_i] = val
                obs_scales_y.extend(sy_l)
                obs_tilts_x.extend(tx_l)
                rejected_ambig += ra
                rejected_static += rs
                rejected_outlier += ro
                done_cnt += 1
                if (done_cnt % 10) == 0 or done_cnt == len(seg_ids):
                    print(f"  Step 1 progress: {done_cnt}/{len(seg_ids)} strips ({time.perf_counter() - t_s1:.1f}s)...", flush=True)
    else:
        for sid in seg_ids:
            _, edges, r_stds_local, sy_l, tx_l, ra, rs, ro = _process_strip_step1(sid)
            raw_edges_by_seg[sid] = edges
            for pos_i, val in r_stds_local:
                right_band_stds[pos_i] = val
            obs_scales_y.extend(sy_l)
            obs_tilts_x.extend(tx_l)
            rejected_ambig += ra
            rejected_static += rs
            rejected_outlier += ro

    print(f"  Rejected edges: ambiguous/periodic={rejected_ambig}, static-dust={rejected_static}, outlier={rejected_outlier}")

    # Trim any keyframes that failed to decode
    for sid in seg_ids:
        kf_segs[sid] = [f for f in kf_segs[sid] if f in decoded_kfs]
    seg_ids = [sid for sid in seg_ids if kf_segs[sid]]
    if not seg_ids:
        raise RuntimeError("No keyframes decoded from MKV in Pass 1.")

    # Pre-fit global camera tilt (dx/dy) and effective optical scale_y from unambiguous steady-state matches
    eff_scale_y = scale_y
    tilt_dx_per_dy = 0.0
    if len(obs_scales_y) >= 15:
        med_sy = float(np.median(obs_scales_y))
        med_tilt = float(np.median(obs_tilts_x))
        if abs(med_sy - scale_y) / scale_y < 0.05:
            eff_scale_y = med_sy
        if abs(med_tilt) < 0.05:
            tilt_dx_per_dy = med_tilt
        print(f"  Global optical pre-fit ({len(obs_scales_y)} clean steady-state edges): "
              f"scale_y={eff_scale_y:.2f} px/mm (meta {scale_y:.2f}), "
              f"tilt={np.degrees(np.arctan(tilt_dx_per_dy)):+.3f} deg")

    # Solve per-strip keyframe positions using globally calibrated stage prior
    pos_x = init_x_all.copy()
    pos_y = init_y_all.copy()
    strip_textured_counts: dict[int, int] = {}
    intra_residuals_y: list[float] = []
    # Keep accepted global intra-strip edges for Step 2b joint refinement
    global_intra_edges: list[tuple[int, int, float, float, float]] = []

    y_mid_mm = 0.5 * (y_min + y_max)
    for sid in seg_ids:
        kfs = kf_segs[sid]
        dy_from_mid_px = (stage_y_mm[kfs] - y_mid_mm) * eff_scale_y
        y0 = (y_mid_mm - fov_y_mm / 2.0 - y_min) * scale_y + dy_from_mid_px
        x0 = init_x_all[kfs] + tilt_dx_per_dy * dy_from_mid_px

        opt_edges: list[tuple[int, int, float, float, float]] = []
        for k_prev, k_cur, meas_dx, meas_dy, corr, margin, _, avail_ry in raw_edges_by_seg[sid]:
            if k_prev < len(kfs) and k_cur < len(kfs):
                pred_dx = float(x0[k_cur] - x0[k_prev])
                pred_dy = float(y0[k_cur] - y0[k_prev])
                max_dy_dev = max(90.0, float(avail_ry) - 5.0)
                if abs(meas_dx - pred_dx) < 42.0 and abs(meas_dy - pred_dy) < max_dy_dev:
                    w = 60.0 * (corr ** 2) * min(1.5, margin / max(0.05, min_peak_margin))
                    opt_edges.append((k_prev, k_cur, meas_dx, meas_dy, w))
                    global_intra_edges.append((kfs[k_prev], kfs[k_cur], meas_dx, meas_dy, w))
                    if k_prev > 0 and k_cur < len(kfs) - 1:
                        intra_residuals_y.append(meas_dy - pred_dy)

        xs, ys = _solve_strip_positions(x0, y0, opt_edges, pose_edge_weight=0.06, node_anchor_weight=0.004)
        pos_x[kfs] = xs
        pos_y[kfs] = ys
        strip_textured_counts[sid] = len(opt_edges)
        max_opt_res = max(
            (max(abs((xs[j] - xs[i]) - dx), abs((ys[j] - ys[i]) - dy)) for i, j, dx, dy, _ in opt_edges),
            default=0.0,
        )
        print(f"  Strip {sid:2d}: {len(kfs):3d} keyframes, {len(opt_edges):3d}/{max(1, len(kfs)-1):3d} optical edges "
              f"(max residual={max_opt_res:.2f} px), "
              f"max adj vs calibrated pose: dX={float(np.max(np.abs(xs - x0))):.1f} px, "
              f"dY={float(np.max(np.abs(ys - y0))):.1f} px")

    if intra_residuals_y:
        arr = np.array(intra_residuals_y)
        print(f"  Steady-state optical vs calibrated stage Y diff: rms={np.sqrt(np.mean(arr**2)):.2f} px, p95={np.percentile(np.abs(arr), 95):.2f} px")

    # --- Pass 2: Inter-strip seam alignment on selected keyframes (ambiguity-guarded) ---
    print("\n--- Step 2: Inter-strip overlap alignment ---")
    n_strips = len(seg_ids)
    seam_plans: list[tuple[int, int, int, int, int, int, list[tuple[int, list[int]]]]] = []
    needed_right: set[int] = set()
    needed_left: set[int] = set()
    left_crop_w = min(W, max(760, nom_ov_w + 460))

    for i in range(n_strips - 1):
        s1, s2 = seg_ids[i], seg_ids[i + 1]
        id1, id2 = kf_segs[s1], kf_segs[s2]
        nom_dx = float(np.median(pos_x[id2]) - np.median(pos_x[id1]))
        ov_w = int(round(W - nom_dx))
        if ov_w < 20 or ov_w >= W - 64:
            print(f"  Strip {s1}->{s2}: unexpected overlap {ov_w} px, skipping")
            continue

        if ov_w < 120:
            margin_r = 4
            pw = min(38, max(28, ov_w - 26))
            px0 = W - pw - margin_r
            px1 = W - margin_r
        else:
            margin_r = 20
            pw = min(220, max(60, ov_w - 44))
            px0 = max(W - ov_w + 24, W - 260)
            px1 = W - margin_r

        r_stds = np.array([right_band_stds[kf_to_pos[f]] for f in id1])
        cands = np.where(r_stds > 3.5)[0]
        if len(cands) == 0:
            print(f"  Strip {s1}->{s2}: blank overlap (max std={r_stds.max():.1f}), keeping stage pose")
            continue

        picks = cands[np.linspace(0, len(cands) - 1, min(28, len(cands))).astype(int)]
        y2_arr = pos_y[id2]
        pair_list: list[tuple[int, list[int]]] = []
        for k1 in picks:
            f1 = id1[int(k1)]
            k2_c = int(np.argmin(np.abs(y2_arr - pos_y[f1])))
            f2s = [id2[k2] for k2 in range(max(0, k2_c - 2), min(len(id2), k2_c + 3))]
            pair_list.append((f1, f2s))
            needed_right.add(f1)
            needed_left.update(f2s)
        seam_plans.append((i, s1, s2, ov_w, px0, px1, pair_list))

    cache_r_px0 = min([r_px0] + [p[4] for p in seam_plans]) if seam_plans else r_px0
    right_cache: dict[int, np.ndarray] = {}
    left_cache: dict[int, np.ndarray] = {}
    seam_edges: list[tuple[int, int, float, float, float]] = []
    # Verified keyframe-to-keyframe seam constraints for Step 2b global refinement:
    # (f1, f2, meas_dx_f2_minus_f1, meas_dy_f2_minus_f1, weight)
    global_seam_kf_edges: list[tuple[int, int, float, float, float]] = []

    def _match_seam(
        px0: int,
        px1: int,
        pair_list: list[tuple[int, list[int]]],
        rx_left: int,
        rx_right: int,
        ry: int,
        max_dx_neg: float,
        max_dx_pos: float,
        max_dy: float,
        corr_thr: float,
        margin_thr: float,
        y_margin: int = 80,
    ) -> tuple[int, int, float, float, float, float, float, list[tuple[int, int, float, float, float]]]:
        obs_dx_list: list[float] = []
        obs_dy_list: list[float] = []
        obs_corr_list: list[float] = []
        obs_pairs: list[tuple[int, int, float, float]] = []
        pw = px1 - px0
        ph = (H - y_margin) - y_margin

        for f1, f2s in pair_list:
            hp1_r = right_cache.get(f1)
            if hp1_r is None:
                continue
            off1 = px0 - cache_r_px0
            if off1 < 0 or off1 + pw > hp1_r.shape[1]:
                continue
            patch = hp1_r[y_margin:H - y_margin, off1:off1 + pw].astype(np.float32)
            if float(patch.std()) < 3.5:
                continue
            x1_cur = pos_x[f1]
            y1_cur = pos_y[f1]
            best = None

            for f2 in f2s:
                hp2_l = left_cache.get(f2)
                if hp2_l is None:
                    continue
                pred_fdx = x1_cur - pos_x[f2]
                pred_fdy = y1_cur - pos_y[f2]
                ex0 = int(round(px0 + pred_fdx))
                ey0 = int(round(y_margin + pred_fdy))
                sx0 = max(0, ex0 - rx_left)
                sy0 = max(0, ey0 - ry)
                sx1 = min(hp2_l.shape[1], ex0 + pw + rx_right)
                sy1 = min(H, ey0 + ph + ry)
                if sx1 - sx0 <= pw + 4 or sy1 - sy0 <= ph + 4:
                    continue
                res = cv2.matchTemplate(hp2_l[sy0:sy1, sx0:sx1].astype(np.float32), patch, cv2.TM_CCOEFF_NORMED)
                _, mv, _, ml = cv2.minMaxLoc(res)
                margin = _peak_margin(res, ml[0], ml[1], suppress_rad=18)
                # Accept unambiguous peak or very high correlation with clear margin
                ok_match = (mv >= corr_thr and margin >= margin_thr) or (mv >= max(0.84, corr_thr + 0.10) and margin >= 0.025)
                if ok_match:
                    if best is None or mv > best[0]:
                        sub_x, sub_y = _subpixel_peak(res, ml[0], ml[1])
                        fdx = (sx0 + sub_x) - px0
                        fdy = (sy0 + sub_y) - float(y_margin)
                        # True relative vector (pos_f2 - pos_f1) = (-fdx, -fdy)
                        dX_req = (x1_cur - pos_x[f2]) - fdx
                        dY_req = (y1_cur - pos_y[f2]) - fdy
                        if -max_dx_neg <= dX_req <= max_dx_pos and abs(dY_req) <= max_dy:
                            best = (float(mv), dX_req, dY_req, f2, -fdx, -fdy)

            if best is not None:
                obs_corr_list.append(best[0])
                obs_dx_list.append(best[1])
                obs_dy_list.append(best[2])
                obs_pairs.append((f1, best[3], best[4], best[5]))

        if len(obs_dx_list) < 2:
            return 0, len(obs_dx_list), 0.0, 0.0, 0.0, 0.0, 0.0, []

        dxs = np.array(obs_dx_list)
        dys = np.array(obs_dy_list)
        corrs = np.array(obs_corr_list)
        best_inliers = None
        best_score = (-1, -1.0)
        for k in range(len(dxs)):
            mask = (np.abs(dxs - dxs[k]) < 5.0) & (np.abs(dys - dys[k]) < 6.5)
            cnt = int(np.sum(mask))
            csum = float(np.sum(corrs[mask]))
            if (cnt, csum) > best_score:
                best_score = (cnt, csum)
                best_inliers = mask
        inlier_cnt = best_score[0]
        inlier_med_corr = float(np.median(corrs[best_inliers])) if inlier_cnt > 0 else 0.0
        m_dx = float(np.median(dxs[best_inliers])) if inlier_cnt > 0 else 0.0
        m_dy = float(np.median(dys[best_inliers])) if inlier_cnt > 0 else 0.0
        std_dx = float(np.std(dxs[best_inliers])) if inlier_cnt > 0 else 0.0
        std_dy = float(np.std(dys[best_inliers])) if inlier_cnt > 0 else 0.0
        inlier_edges = [
            (obs_pairs[k][0], obs_pairs[k][1], obs_pairs[k][2], obs_pairs[k][3], float(corrs[k]))
            for k in range(len(obs_pairs)) if best_inliers[k]
        ]
        return inlier_cnt, len(dxs), inlier_med_corr, m_dx, m_dy, std_dx, std_dy, inlier_edges

    # Process one seam at a time so overlap caches stay < 60 MB even for 80+ strip scans
    for i, s1, s2, ov_w, px0, px1, pair_list in seam_plans:
        right_cache.clear()
        left_cache.clear()
        seam_r = {f1 for f1, _ in pair_list}
        seam_l = {f2 for _, f2s in pair_list for f2 in f2s}
        for f_idx in sorted(seam_r | seam_l):
            if f_idx not in kf_store:
                continue
            bgr = _get_kf_bgr(f_idx)
            hp = _highpass_channel(bgr, bg_median, best_chan)
            if f_idx in seam_r:
                right_cache[f_idx] = hp[:, cache_r_px0:W].astype(np.float16)
            if f_idx in seam_l:
                left_cache[f_idx] = hp[:, 0:left_crop_w].astype(np.float16)
            del hp, bgr
        is_narrow = ov_w < 120
        inlier_cnt, n_obs, med_c, m_dx, m_dy, std_dx, std_dy, inlier_edges = _match_seam(
            px0, px1, pair_list,
            rx_left=70 if is_narrow else 160,
            rx_right=260 if is_narrow else 160,
            ry=140,
            max_dx_neg=255.0 if is_narrow else 155.0,
            max_dx_pos=65.0 if is_narrow else 155.0,
            max_dy=135.0,
            corr_thr=min_corr,
            margin_thr=min_peak_margin,
        )
        tag = ""
        accepted = (inlier_cnt >= 3) or (inlier_cnt == 2 and med_c >= 0.78)
        if not accepted and is_narrow:
            # Ultra-narrow overlap fallback (down to ~26 px real overlap when nominal ~5% shrinks)
            u_px0 = W - 24 - 2
            u_px1 = W - 2
            u_cnt, u_obs, u_c, u_dx, u_dy, u_sdx, u_sdy, u_edges = _match_seam(
                u_px0, u_px1, pair_list,
                rx_left=65, rx_right=110, ry=140,
                max_dx_neg=105.0, max_dx_pos=60.0, max_dy=135.0,
                corr_thr=0.45, margin_thr=0.075,
            )
            max_u_corr = max((e[4] for e in u_edges), default=0.0)
            if u_cnt >= 3 and max_u_corr >= 0.68 and u_sdx < 3.0 and u_sdy < 3.5:
                inlier_cnt, n_obs, med_c, m_dx, m_dy, std_dx, std_dy, inlier_edges = (
                    u_cnt, u_obs, u_c, u_dx, u_dy, u_sdx, u_sdy, u_edges
                )
                accepted = True
                tag = " [ultra-narrow]"
        if not accepted and not is_narrow:
            # Wide-search fallback for large backlash/homing jumps on generous overlaps
            w_cnt, w_obs, w_c, w_dx, w_dy, w_sdx, w_sdy, w_edges = _match_seam(
                px0, px1, pair_list,
                rx_left=440, rx_right=440, ry=240,
                max_dx_neg=430.0, max_dx_pos=430.0, max_dy=230.0,
                corr_thr=max(min_corr, 0.78), margin_thr=max(min_peak_margin, 0.06),
            )
            if w_cnt >= 3 or (w_cnt == 2 and w_c >= 0.85):
                inlier_cnt, n_obs, med_c, m_dx, m_dy, std_dx, std_dy, inlier_edges = (
                    w_cnt, w_obs, w_c, w_dx, w_dy, w_sdx, w_sdy, w_edges
                )
                accepted = True
                tag = " [wide]"

        if accepted:
            seam_edges.append((i, i + 1, m_dx, m_dy, 40.0 * float(inlier_cnt)))
            for f1, f2, rel_dx, rel_dy, c_val in inlier_edges:
                global_seam_kf_edges.append((f1, f2, rel_dx, rel_dy, 25.0 * (c_val ** 2)))
            print(f"  Strip {s1:2d}->{s2:2d}: {inlier_cnt:2d}/{n_obs:2d} inliers "
                  f"(med_corr={med_c:.4f}), "
                  f"seam shift=(dX={m_dx:+.2f}±{std_dx:.2f}, dY={m_dy:+.2f}±{std_dy:.2f}) px{tag}")
        elif n_obs >= 2:
            print(f"  Strip {s1:2d}->{s2:2d}: inconsistent matches (max cluster {inlier_cnt}/{n_obs}), keeping stage pose")
        else:
            print(f"  Strip {s1:2d}->{s2:2d}: only {n_obs} clean matches >= {min_corr}, keeping stage pose")

    right_cache.clear()
    left_cache.clear()
    gc.collect()

    anchor_strip = max(range(n_strips), key=lambda i: strip_textured_counts[seg_ids[i]])
    Sx = np.zeros((n_strips, n_strips), dtype=np.float64)
    bx_s = np.zeros(n_strips, dtype=np.float64)
    Sy = np.zeros((n_strips, n_strips), dtype=np.float64)
    by_s = np.zeros(n_strips, dtype=np.float64)

    for i in range(n_strips - 1):
        w = 2.0
        for M in (Sx, Sy):
            M[i, i] += w
            M[i + 1, i + 1] += w
            M[i, i + 1] -= w
            M[i + 1, i] -= w

    for i, j, dx_req, dy_req, w in seam_edges:
        Sx[i, i] += w
        Sx[j, j] += w
        Sx[i, j] -= w
        Sx[j, i] -= w
        bx_s[i] -= w * dx_req
        bx_s[j] += w * dx_req

        Sy[i, i] += w
        Sy[j, j] += w
        Sy[i, j] -= w
        Sy[j, i] -= w
        by_s[i] -= w * dy_req
        by_s[j] += w * dy_req

    Sx[anchor_strip, anchor_strip] += 1e4
    Sy[anchor_strip, anchor_strip] += 1e4

    delta_sx = np.linalg.solve(Sx, bx_s)
    delta_sy = np.linalg.solve(Sy, by_s)
    print("  Solved strip offsets (px):",
          ", ".join(f"S{seg_ids[i]}=({delta_sx[i]:+.1f},{delta_sy[i]:+.1f})" for i in range(n_strips)))

    for i, sid in enumerate(seg_ids):
        kfs = kf_segs[sid]
        pos_x[kfs] += delta_sx[i]
        pos_y[kfs] += delta_sy[i]

    # --- Step 2b: Global 2D joint pose-graph refinement across all strips ---
    # Smoothly absorbs any 1-4 px cumulative intra-strip drift so every seam locks
    # subpixel-accurately from top to bottom without introducing intra-strip distortion.
    chosen_kfs = sorted({f_idx for sid in seg_ids for f_idx in kf_segs[sid]})
    if global_seam_kf_edges and len(chosen_kfs) >= 2:
        g_idx = {f_idx: idx for idx, f_idx in enumerate(chosen_kfs)}
        gx0 = pos_x[chosen_kfs].copy()
        gy0 = pos_y[chosen_kfs].copy()
        g_edges: list[tuple[int, int, float, float, float]] = []
        # Weak consecutive-strip prior edges (for any blank gaps)
        for sid in seg_ids:
            kfs = kf_segs[sid]
            for k in range(len(kfs) - 1):
                ia, ib = g_idx[kfs[k]], g_idx[kfs[k + 1]]
                g_edges.append((ia, ib, float(gx0[ib] - gx0[ia]), float(gy0[ib] - gy0[ia]), 0.15))
        for fa, fb, mdx, mdy, w in global_intra_edges:
            if fa in g_idx and fb in g_idx:
                g_edges.append((g_idx[fa], g_idx[fb], mdx, mdy, w))
        for f1, f2, rel_dx, rel_dy, w in global_seam_kf_edges:
            if f1 in g_idx and f2 in g_idx:
                g_edges.append((g_idx[f1], g_idx[f2], rel_dx, rel_dy, w))
        gxs, gys = _solve_global_pose_graph_cg(gx0, gy0, g_edges, anchor_weight=0.02)
        seam_res_before = [
            np.hypot((gx0[g_idx[f2]] - gx0[g_idx[f1]]) - dx, (gy0[g_idx[f2]] - gy0[g_idx[f1]]) - dy)
            for f1, f2, dx, dy, _ in global_seam_kf_edges if f1 in g_idx and f2 in g_idx
        ]
        seam_res_after = [
            np.hypot((gxs[g_idx[f2]] - gxs[g_idx[f1]]) - dx, (gys[g_idx[f2]] - gys[g_idx[f1]]) - dy)
            for f1, f2, dx, dy, _ in global_seam_kf_edges if f1 in g_idx and f2 in g_idx
        ]
        intra_res_after = [
            np.hypot((gxs[g_idx[fb]] - gxs[g_idx[fa]]) - dx, (gys[g_idx[fb]] - gys[g_idx[fa]]) - dy)
            for fa, fb, dx, dy, _ in global_intra_edges if fa in g_idx and fb in g_idx
        ]
        pos_x[chosen_kfs] = gxs
        pos_y[chosen_kfs] = gys
        print(f"  Global joint pose graph ({len(chosen_kfs)} keyframes, {len(global_intra_edges)} intra + "
              f"{len(global_seam_kf_edges)} seam edges): "
              f"seam rms {np.sqrt(np.mean(np.square(seam_res_before))):.2f} -> "
              f"{np.sqrt(np.mean(np.square(seam_res_after))):.2f} px, "
              f"intra rms={np.sqrt(np.mean(np.square(intra_res_after))):.2f} px")

    # --- Pass 3: Streaming subpixel center-weighted (cosine^4 + bicubic) blending of keyframes ---
    print("\n--- Step 3: Streaming subpixel keyframe blending ---", flush=True)
    chosen_set: set[int] = set(chosen_kfs)
    min_x_px = int(np.floor(min(pos_x[f] for f in chosen_set)))
    min_y_px = int(np.floor(min(pos_y[f] for f in chosen_set)))
    max_x_px = int(np.ceil(max(pos_x[f] for f in chosen_set) + W))
    max_y_px = int(np.ceil(max(pos_y[f] for f in chosen_set) + H))
    pos_x[chosen_kfs] -= float(min_x_px)
    pos_y[chosen_kfs] -= float(min_y_px)
    out_w = max(1, max_x_px - min_x_px)
    out_h = max(1, max_y_px - min_y_px)
    base_weight = _make_feather_weight(H, W, power=4.0)

    if output_path is None:
        output_path = scan_dir / "scan_composite_stitched.tif"

    raw_rgb_bytes = out_w * out_h * 3
    use_streaming_bigtiff = raw_rgb_bytes >= 1_500_000_000
    rows_per_strip = 64
    max_band_pixels = 75_000_000 if use_streaming_bigtiff else 100_000_000
    if out_w * out_h <= max_band_pixels and not use_streaming_bigtiff:
        band_height = out_h
    else:
        raw_bh = max(rows_per_strip, max_band_pixels // out_w)
        band_height = max(rows_per_strip, (raw_bh // rows_per_strip) * rows_per_strip)

    out_img: np.ndarray | None = None
    tiff_writer: _StreamingBigTiffWriter | None = None
    overview_img: np.ndarray | None = None
    ov_scale = 1.0
    if save_debug_dir is not None:
        save_debug_dir.mkdir(parents=True, exist_ok=True)
        ov_scale = min(1.0 / 16.0, 4096.0 / float(max(out_w, out_h))) if max(out_w, out_h) > 4096 else 1.0
        ov_w = max(1, int(round(out_w * ov_scale)))
        ov_h = max(1, int(round(out_h * ov_scale)))
        overview_img = np.full((ov_h, ov_w, 3), 255, dtype=np.uint8)

    if use_streaming_bigtiff:
        tiff_writer = _StreamingBigTiffWriter(output_path, out_w, out_h, rows_per_strip=rows_per_strip, compress_level=3)
    else:
        out_img = np.full((out_h, out_w, 3), 255, dtype=np.uint8)

    blended_total = 0
    valid_pixels = 0
    num_bands = (out_h + band_height - 1) // band_height
    if num_bands > 1 or use_streaming_bigtiff:
        mode_str = "streaming BigTIFF" if use_streaming_bigtiff else "in-RAM TIFF"
        print(f"  Large canvas ({out_w}x{out_h}, {raw_rgb_bytes / 1e9:.2f} GB raw): blending {len(chosen_set)} keyframes "
              f"in {num_bands} Y-bands of {band_height} px ({mode_str}).", flush=True)

    # For large debug runs, save 3 full-res 1:1 verification crops directly from blended bands
    crop_bands = {num_bands // 4, num_bands // 2, (3 * num_bands) // 4} if (save_debug_dir is not None and num_bands >= 4) else set()
    t_blend = time.perf_counter()

    try:
        for band_idx in range(num_bands):
            by0 = band_idx * band_height
            by1 = min(out_h, by0 + band_height)
            bh = by1 - by0

            band_frames = {
                f_idx for f_idx in chosen_set
                if pos_y[f_idx] + H + 1 > by0 and pos_y[f_idx] < by1
            }

            if band_frames:
                accum_bgr = np.zeros((bh, out_w, 3), dtype=np.float32)
                accum_w = np.zeros((bh, out_w), dtype=np.float32)

                for f_idx in sorted(band_frames):
                    if f_idx not in kf_store:
                        continue
                    bgr = _get_kf_bgr(f_idx)
                    x_f = float(pos_x[f_idx])
                    y_f = float(pos_y[f_idx])
                    ix = int(np.floor(x_f))
                    iy = int(np.floor(y_f))
                    fx = x_f - ix
                    fy = y_f - iy

                    tw, th = W + 1, H + 1
                    cx0 = max(0, ix)
                    cy0 = max(by0, iy)
                    cx1 = min(out_w, ix + tw)
                    cy1 = min(by1, iy + th)
                    if cx1 <= cx0 or cy1 <= cy0:
                        continue

                    img_f = bgr.astype(np.float32)
                    if gain_map is not None:
                        img_f *= gain_map

                    M = np.array([[1.0, 0.0, fx], [0.0, 1.0, fy]], dtype=np.float32)
                    shifted_bgr = cv2.warpAffine(img_f, M, (tw, th), flags=cv2.INTER_CUBIC, borderMode=cv2.BORDER_CONSTANT, borderValue=(0, 0, 0))
                    shifted_w = cv2.warpAffine(base_weight, M, (tw, th), flags=cv2.INTER_LINEAR, borderMode=cv2.BORDER_CONSTANT, borderValue=0.0)
                    np.clip(shifted_bgr, 0.0, 255.0, out=shifted_bgr)

                    sx0 = cx0 - ix
                    sy0 = cy0 - iy
                    sx1 = cx1 - ix
                    sy1 = cy1 - iy

                    w_crop = shifted_w[sy0:sy1, sx0:sx1]
                    accum_bgr[cy0 - by0:cy1 - by0, cx0:cx1] += shifted_bgr[sy0:sy1, sx0:sx1] * w_crop[:, :, None]
                    accum_w[cy0 - by0:cy1 - by0, cx0:cx1] += w_crop
                    blended_total += 1

                valid = accum_w > 1e-6
                valid_pixels += int(np.sum(valid))
                if out_img is not None:
                    band_out = out_img[by0:by1]
                else:
                    band_out = np.full((bh, out_w, 3), 255, dtype=np.uint8)
                band_out[valid] = np.clip(accum_bgr[valid] / accum_w[valid, None], 0.0, 255.0).astype(np.uint8)
                del accum_bgr, accum_w, valid
            else:
                band_out = out_img[by0:by1] if out_img is not None else np.full((bh, out_w, 3), 255, dtype=np.uint8)

            if overview_img is not None:
                oy0 = int(round(by0 * ov_scale))
                oy1 = min(overview_img.shape[0], max(oy0 + 1, int(round(by1 * ov_scale))))
                if oy1 > oy0:
                    overview_img[oy0:oy1] = cv2.resize(band_out, (overview_img.shape[1], oy1 - oy0), interpolation=cv2.INTER_AREA)

            if band_idx in crop_bands and save_debug_dir is not None:
                cw = min(2000, out_w)
                cx_mid = max(0, (out_w - cw) // 2)
                cv2.imwrite(str(save_debug_dir / f"{scan_dir.name}_band{band_idx:03d}_crop1to1.png"), band_out[:, cx_mid:cx_mid + cw])

            if tiff_writer is not None:
                tiff_writer.write_band_bgr(band_out)
                del band_out
            gc.collect()

            if num_bands >= 8 and (((band_idx + 1) % 5) == 0 or band_idx + 1 == num_bands):
                dt = time.perf_counter() - t_blend
                eta = dt * (num_bands - band_idx - 1) / (band_idx + 1)
                print(f"  Blended & wrote band {band_idx + 1}/{num_bands} ({100.0 * (band_idx + 1) / num_bands:.0f}%, {dt:.1f}s elapsed, ~{eta:.0f}s left)...", flush=True)
    finally:
        if tiff_writer is not None:
            tiff_writer.close()

    if out_img is not None:
        ok = cv2.imwrite(str(output_path), out_img, [cv2.IMWRITE_TIFF_COMPRESSION, 5])
        if not ok:
            ok = cv2.imwrite(str(output_path), out_img)
        if not ok:
            raise RuntimeError(f"Failed to write {output_path}")

    elapsed = time.perf_counter() - t0
    coverage = 100.0 * valid_pixels / float(out_w * out_h)
    print(f"Saved {output_path} ({out_w}x{out_h}, {len(chosen_set)} keyframes / {blended_total} tile writes, "
          f"coverage={coverage:.2f}%, {output_path.stat().st_size/1e6:.2f} MB) in {elapsed:.1f}s", flush=True)

    if save_debug_dir is not None and overview_img is not None:
        cv2.imwrite(str(save_debug_dir / f"{scan_dir.name}_stitched_overview.png"), overview_img)

    return output_path


def main() -> int:
    parser = argparse.ArgumentParser(description="Streaming optical subpixel stitcher for microscope scan directories.")
    parser.add_argument("scan_dir", type=Path, help="Path to scan directory containing scan_capture.mkv and scan_metadata.json.")
    parser.add_argument("-o", "--output", type=Path, default=None, help="Output TIFF path (default: <scan_dir>/scan_composite_stitched.tif).")
    parser.add_argument("--no-flatfield", action="store_true", help="Disable smooth illumination flat-field normalization.")
    parser.add_argument("--stride", type=int, default=1, help="Minimum frame index stride between keyframes (default: 1 = auto by step fraction).")
    parser.add_argument("--keyframe-step-frac", type=float, default=0.28, help="Target keyframe spacing as fraction of frame height (default: 0.28).")
    parser.add_argument("--min-corr", type=float, default=0.74, help="Minimum NCC correlation threshold (default: 0.74).")
    parser.add_argument("--min-peak-margin", type=float, default=0.05, help="Minimum primary-to-secondary NCC peak margin to reject periodic patterns (default: 0.05).")
    parser.add_argument("--debug-dir", type=Path, default=None, help="Optional directory to save overview verification PNG.")
    args = parser.parse_args()

    stitch_scan(
        args.scan_dir,
        args.output,
        flatfield=not args.no_flatfield,
        frame_stride=args.stride,
        keyframe_step_frac=args.keyframe_step_frac,
        min_corr=args.min_corr,
        min_peak_margin=args.min_peak_margin,
        save_debug_dir=args.debug_dir,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
