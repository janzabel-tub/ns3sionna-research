#!/usr/bin/env python3
"""Independent references for HE MU compressed feedback (Phase 6.6).

Writes two files under data/:
- he_mu_feedback_angles.json: single-antenna station channels h (N_tx = 2, 4, 8)
  and their quantized Givens angle indices for the HE MU codebooks (7,5) and
  (9,7), following IEEE 802.11 Eq. 19-79 (V = D G_21^T ... G_N1^T e_1).
- he_feedback_tones.json: HE feedback tone indices for 20/40/80 MHz, Ng 4/16.

Run from the module directory: python3 tools/generate_mu_feedback_reference.py
"""

from __future__ import annotations

import json
import pathlib

import numpy as np

CODEBOOKS = {"MU_COARSE": (7, 5), "MU_FINE": (9, 7)}
TONE_SOURCE = (
    "Written from the IEEE 802.11ax compressed-beamforming feedback pattern "
    "(full-band RU) from memory; NOT yet checked against the standard's table."
)


def givens_angles(v: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    """phi(1..N-1) and psi(2..N) of a unit column v per Eq. 19-79."""
    v = v * np.exp(-1j * np.angle(v[-1]))  # last element real, non-negative
    phi = np.mod(np.angle(v[:-1]), 2 * np.pi)
    magnitudes = np.abs(v)
    psi, top = [], magnitudes[0]
    for magnitude in magnitudes[1:]:
        psi.append(np.arctan2(magnitude, top))  # rotate row l into row 1
        top = np.hypot(top, magnitude)
    return phi, np.array(psi)


def rebuild(phi: np.ndarray, psi: np.ndarray) -> np.ndarray:
    """Forward model D G_21^T G_31^T ... G_N1^T e_1, for the self-check."""
    n = len(phi) + 1
    product = np.eye(n, dtype=complex)
    for l, angle in enumerate(psi, start=1):
        g = np.eye(n, dtype=complex)
        g[0, 0] = g[l, l] = np.cos(angle)
        g[0, l], g[l, 0] = -np.sin(angle), np.sin(angle)
        product = product @ g
    return np.diag(np.append(np.exp(1j * phi), 1)) @ product[:, 0]


def nearest(values: np.ndarray, codebook: np.ndarray, period: float | None) -> list[int]:
    """Index of the closest codebook value (circular distance when period is set)."""
    distance = np.abs(values[:, None] - codebook[None, :])
    if period is not None:
        distance = np.minimum(distance, period - distance)
    ordered = np.sort(distance, axis=1)
    assert np.all(ordered[:, 1] - ordered[:, 0] > 1e-9), "angle too close to a decision edge"
    return np.argmin(distance, axis=1).tolist()


def angle_cases() -> list[dict]:
    rng = np.random.default_rng(20261202)
    cases = []
    for num_tx in (2, 4, 8):
        h = rng.normal(size=(6, num_tx)) + 1j * rng.normal(size=(6, num_tx))
        case = {"num_tx": num_tx, "h_real": h.real.ravel().tolist(),
                "h_imag": h.imag.ravel().tolist()}
        for name, (b_phi, b_psi) in CODEBOOKS.items():
            phi_book = np.arange(2**b_phi) * np.pi / 2 ** (b_phi - 1) + np.pi / 2**b_phi
            psi_book = np.arange(2**b_psi) * np.pi / 2 ** (b_psi + 1) + np.pi / 2 ** (b_psi + 2)
            phi_idx, psi_idx = [], []
            for row in h:
                v = row.conj() / np.linalg.norm(row)  # station direction h^H/|h|
                phi, psi = givens_angles(v)
                ref = v * np.exp(-1j * np.angle(v[-1]))
                assert np.allclose(rebuild(phi, psi), ref, atol=1e-12)
                phi_idx += nearest(phi, phi_book, 2 * np.pi)
                psi_idx += nearest(psi, psi_book, None)
            case[name] = {"phi": phi_idx, "psi": psi_idx}
        cases.append(case)
    return cases


def tones() -> dict:
    table = {}
    for width, edge in ((20, 122), (40, 244), (80, 500)):
        table[str(width)] = {}
        for ng in (4, 16):
            if width == 20:
                start = -120 if ng == 4 else -116
                negative = [-122] + list(range(start, -3, ng)) + [-2]
            else:
                negative = list(range(-edge, -3, ng))
            table[str(width)][str(ng)] = negative + [-t for t in reversed(negative)]
    counts = {w: {g: len(v) for g, v in d.items()} for w, d in table.items()}
    assert counts == {"20": {"4": 64, "16": 20}, "40": {"4": 122, "16": 32},
                      "80": {"4": 250, "16": 64}}, counts
    return table


def main() -> None:
    data = pathlib.Path(__file__).resolve().parent.parent / "data"
    (data / "he_mu_feedback_angles.json").write_text(json.dumps(
        {"source": "tools/generate_mu_feedback_reference.py, IEEE 802.11 Eq. 19-79, "
                   "nearest codebook value; h rows are tones, columns TX antennas",
         "cases": angle_cases()}) + "\n")
    (data / "he_feedback_tones.json").write_text(json.dumps(
        {"source": TONE_SOURCE, "tones": tones()}) + "\n")


if __name__ == "__main__":
    main()
