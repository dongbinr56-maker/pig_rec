"""Verify a built recorder_options.cpp fixture; no camera, existing sessions or third-party modules."""
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def settings():
    return {
        "requested": dict(exposure=-6, gain=32, white_balance=4600,
                          auto_exposure=False, auto_wb=False, auto_focus=True),
        "observed": dict(exposure=-8, gain=None, white_balance=None, focus=None,
                         auto_exposure=False, auto_wb=None, auto_focus=None),
        "set_ok": dict(exposure=False, gain=None, white_balance=None, focus=True),
        "source": '테스트\x01\r\n"\\',
        "poll_begin_unix_us": 1700000000000001, "poll_end_unix_us": 1700000000000002,
        "hardware_per_frame_telemetry": False,
    }


def check_settings(actual, expected):
    for key, value in expected.items():
        # Unlike Python's ==, this distinguishes false vs 0 and true vs 1.
        assert json.dumps(actual[key], sort_keys=True) == json.dumps(value, sort_keys=True), (key, actual[key])


def main():
    exe = Path(sys.argv[1]).resolve(strict=True)
    scratch = sys.argv[2] if len(sys.argv) > 2 else None
    with tempfile.TemporaryDirectory(prefix="pigrec-synthetic-", dir=scratch) as tmp:
        root = Path(tmp) / "start"
        root.mkdir()
        subprocess.run([exe, "start", root], check=True)
        sessions = list(root.glob("recording-*"))
        assert len(sessions) == 1, f"expected one new recording-* session, found {len(sessions)}"
        start = json.loads((sessions[0] / "recording-start.json").read_text(encoding="utf-8"))
        assert start["event"] == "recording_start" and start["camera_backend"] == 'test-"backend"'
        assert (start["writer_fps"], start["width"], start["height"], start["segment_seconds"]) == (25, 64, 48, 1)
        assert start["rosc_time_input"] == 'raw\t"ROSC"\\\n입력'
        assert start["ranges"]["exposure"] == dict(min=-12, max=-3, step=3, driver_reported=True)
        assert start["ranges"]["gain"] == dict(min=0, max=255, step=1, driver_reported=False)
        check_settings(start["settings"], settings())
        root = Path(tmp) / "frames"
        root.mkdir()
        subprocess.run([exe, "frames", root], check=True)
        session, = root.glob("recording-*")
        records = []
        for segment in range(2):
            stem = f"video-{segment}"
            lines = (session / (stem + ".frames.jsonl")).read_text(encoding="utf-8").splitlines()
            assert len(lines) == 2, f"{stem}: {len(lines)} JSONL rows for two decoded frames"
            with (session / (stem + "_log.csv")).open(encoding="utf-8", newline="") as f:
                csv_rows = list(csv.DictReader(f))
            assert len(csv_rows) == len(lines)
            for local, (line, legacy) in enumerate(zip(lines, csv_rows)):
                row = json.loads(line)
                n = len(records)
                assert (row["event"], row["frame"], row["file_frame"], row["video_file"]) == ("frame", n, local, stem + ".mkv")
                assert row["capture_unix_us"] == 1700000000000900 - n
                expected = settings()
                expected["requested"]["gain"] += n
                if segment:
                    for key in ("observed", "set_ok"):
                        expected[key] = dict.fromkeys(expected[key])
                    expected["poll_begin_unix_us"] = expected["poll_end_unix_us"] = None
                check_settings(row["settings"], expected)
                assert (int(legacy['frame']), int(legacy['file_frame']), legacy['video_file']) == (n, local, row['video_file'])
                assert legacy['rosc_elapsed_sec'] == '' and float(legacy['file_pts_sec']) == local / 25
                assert (int(legacy['gain']), int(legacy['qc_focus_loss']), int(legacy['qc_glare'])) == (32+n, 1, local)
                records.append(row)
        assert [r['elapsed_us'] - records[0]['elapsed_us'] for r in records] == [0, 19000, 1500000, 1730000]
    print("PASS: start manifest; decoded frames, JSONL and legacy CSV agree across rotation")


if __name__ == "__main__":
    main()
