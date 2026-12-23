# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Summarize the most recent Markor document frame history, not the entire scroll."""
import argparse
import csv
import json
import statistics
from pathlib import Path


def analyze(path):
    lines = path.read_text(encoding="utf-8-sig").splitlines()
    windows = [i for i, line in enumerate(lines)
               if line.startswith("Window: ") and "net.gsantner.markor" in line
               and ".DocumentActivity" in line]
    if not windows:
        raise ValueError("No Markor document window in " + str(path))
    start = windows[-1] + 1
    end = next((i for i in range(start, len(lines)) if lines[i].startswith("Window: ")), len(lines))
    start = next(i for i in range(start, end) if lines[i].startswith("Flags,") and "IntendedVsync" in lines[i])
    end = next((i for i in range(start + 1, end) if lines[i].startswith("---PROFILEDATA---")), end)
    frames = [r for r in csv.DictReader(lines[start:end]) if r["Flags"] == "0"]
    if len(frames) < 2:
        raise ValueError("Not enough unflagged frames in " + str(path))
    measurements = {}
    for a, b in (("IntendedVsync", "Vsync"), ("Vsync", "HandleInputStart"),
                 ("HandleInputStart", "SyncQueued"), ("SyncQueued", "SyncStart"),
                 ("SyncStart", "IssueDrawCommandsStart"), ("IssueDrawCommandsStart", "SwapBuffers"),
                 ("SwapBuffers", "FrameCompleted"), ("IntendedVsync", "FrameCompleted")):
        ms = [(int(r[b]) - int(r[a])) / 1_000_000 for r in frames
              if 0 < int(r[a]) <= int(r[b]) < 2**63 - 1]
        if len(ms) < 2:
            continue
        measurements[a + "To" + b] = {
            "n": len(ms),
            "medianMs": round(statistics.median(ms), 3),
            "p95Ms": round(statistics.quantiles(ms, n=20, method="inclusive")[-1], 3),
        }
    return {"frames": len(frames), "intervals": measurements}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("frame_logs", nargs="+", type=Path)
    args = parser.parse_args()
    print(json.dumps({str(p): analyze(p) for p in args.frame_logs}, indent=2))
