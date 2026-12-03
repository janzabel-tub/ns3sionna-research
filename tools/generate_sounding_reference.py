#!/usr/bin/env python3
"""Independent reference for the HE sounding airtime T_sound (Phase 6.7).

Writes data/he_sounding_durations.json. T_sound = NDPA + SIFS + NDP + SIFS +
BFRP Trigger Frame + SIFS + HE TB PPDU with every station's compressed
beamforming report (fine (9,7) codebook, Ng 16, one column, equal RUs), timed
like ns-3.40: non-HT 6 Mb/s frames, HE preamble fields, 2x HE-LTF + 1.6 us GI,
no packet extension, data rate rounded up to whole bit/s.

Run from the module directory: python3 tools/generate_sounding_reference.py
"""

from __future__ import annotations

import json
import math
import pathlib
from fractions import Fraction

SIFS = 16
TONES_NG16 = {20: 20, 40: 32, 80: 64}  # feedback tones Ns (he_feedback_tones.json)
# Data tones of the largest RU that each of U users can get, per channel width.
RU_TONES = [(980, {80: 1}), (468, {40: 1, 80: 2}), (234, {20: 1, 40: 2, 80: 4}),
            (102, {20: 2, 40: 4, 80: 8}), (48, {20: 4, 40: 8, 80: 16}),
            (24, {20: 9, 40: 18, 80: 37})]
MCS3 = (4, Fraction(1, 2))  # 16-QAM, rate 1/2


def non_ht_6mbps(octets: int) -> int:
    return 20 + 4 * math.ceil((16 + 8 * octets + 6) / 24)


def ndp(num_tx: int) -> int:
    ltfs = {1: 1, 2: 2, 3: 4, 4: 4, 5: 6, 6: 6, 7: 8, 8: 8}[num_tx]
    return 16 + 8 + 8 + 4 + 8 * ltfs  # L-STF/LTF, L-SIG/RL-SIG, HE-SIG-A, HE-STF, HE-LTFs


def report_tb(width: int, users: int, num_tx: int) -> Fraction:
    bits = TONES_NG16[width] * ((num_tx - 1) * (9 + 7) + 4) + 8
    octets = 4 + 35 + math.ceil(bits / 8)  # delimiter + Action No Ack MPDU
    data_tones = next(t for t, count in RU_TONES if count.get(width, 0) >= users)
    symbol = Fraction(144, 10**7)  # 12.8 + 1.6 us in seconds
    rate = math.ceil(data_tones * MCS3[0] * MCS3[1] / symbol)
    symbols = math.ceil((16 + 8 * octets + 6) / (rate * symbol))
    return 16 + 8 + 8 + 8 + 8 + symbols * Fraction(72, 5)  # TB preamble, 1 HE-LTF


def main() -> None:
    cases = []
    for users, num_tx in ((2, 4), (4, 4), (8, 8)):
        for width in (20, 40, 80):
            total = (non_ht_6mbps(21 + 4 * users) + ndp(num_tx) + non_ht_6mbps(28 + 6 * users)
                     + report_tb(width, users, num_tx) + 3 * SIFS)
            cases.append({"width": width, "users": users, "num_tx": num_tx,
                          "t_sound_us": float(total)})
    path = pathlib.Path(__file__).resolve().parent.parent / "data" / "he_sounding_durations.json"
    path.write_text(json.dumps({"source": "tools/generate_sounding_reference.py, MCS 3, (9,7), Ng 16",
                                "cases": cases}) + "\n")


if __name__ == "__main__":
    main()
