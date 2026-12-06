"""Verify aligned hourly layout, independent packet PTS, events and read-only inspection."""
# 프레임 수를 명목 FPS로 추정하지 않고 합성 도착 시각/실제 패킷/CSV/JSONL을 함께 대조한다.
import csv
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from recorder_resilience import packets

HALF = 1_800_000_000


def lines(path):
    return [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines()]


def invoke(exe, mode, folder):
    subprocess.run([str(exe), mode, str(folder)], check=True, timeout=30)


def inspect(exe, session):
    before = {p.relative_to(session).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
              for p in session.rglob("*") if p.is_file() and not p.name.startswith("recovery-report-")}
    reports = set(session.glob("recovery-report-*.json"))
    invoke(exe, "inspect", session)
    report, = set(session.glob("recovery-report-*.json")) - reports
    after = {p.relative_to(session).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
             for p in session.rglob("*") if p.is_file() and not p.name.startswith("recovery-report-")}
    assert before == after, "Inspection changed an original file"
    return json.loads(report.read_text(encoding="utf-8"))


def verify(session, offsets):
    box = lines(session / "blackbox.jsonl")
    start = json.loads((session / "recording-start.json").read_text(encoding="utf-8"))
    assert start == box[0]
    assert (start["schema_version"], start["layout"], start["segment_seconds"], start["group_seconds"]) == (4, "hourly_v1", 1800, 3600)
    assert start["pixel_lossless"] is False and start["target_bitrate_mbps"] == 100
    assert start["retain_sources"] is False and start["source_retention"] == "delete_after_verified_h264"
    frames = [row for row in box if row["event"] == "frame"]
    assert [row["elapsed_us"] for row in frames] == offsets
    assert [row["frame"] for row in frames] == list(range(len(offsets)))
    assert [row["capture_unix_us"] for row in frames] == [start["start_unix_us"] - value for value in offsets]
    buckets = sorted({value // HALF for value in offsets})
    names = [f"hour-{bucket // 2 + 1:04d}/video-{bucket:06d}.mkv" for bucket in buckets]
    assert sorted(p.relative_to(session).as_posix() for p in session.rglob("*.mkv")) == names
    assert sorted(p.name for p in session.iterdir() if p.is_dir()) == sorted({name.split("/")[0] for name in names})
    assert [row["video_file"] for row in box if row["event"] == "segment_opened"] == names
    assert [row["video_file"] for row in box if row["event"] == "segment_closed"] == names
    for bucket, name in zip(buckets, names):
        video = session / name
        records = lines(video.with_suffix(".frames.jsonl"))
        expected = [row for row in frames if row["segment_index"] == bucket]
        assert records == expected
        local_offsets = [value for value in offsets if value // HALF == bucket]
        local_pts = [value - local_offsets[0] for value in local_offsets]
        assert [row["file_frame"] for row in records] == list(range(len(records)))
        assert [row["file_pts_us"] for row in records] == local_pts
        assert [pts for pts, _ in packets(video)[0]] == local_pts
        with (video.parent / (video.stem + "_log.csv")).open(encoding="utf-8", newline="") as stream:
            csv_rows = list(csv.DictReader(stream))
        assert len(csv_rows) == len(records)
        for local, (row, legacy) in enumerate(zip(records, csv_rows)):
            assert row["source_file"] == row["video_file"] == name
            assert row["archive_file"] == name[:-4] + ".mp4"
            assert row["hour_index"] == bucket // 2
            assert row["planned_begin_elapsed_us"] == bucket * HALF
            assert row["planned_end_elapsed_us_exclusive"] == (bucket + 1) * HALF
            assert row["file_origin_elapsed_us"] == local_offsets[0]
            assert (legacy["video_file"], int(legacy["file_frame"]), int(legacy["frame"])) == (name, local, row["frame"])
    assert box[-1]["event"] == "recording_stop" and box[-1]["clean"] is True
    assert box[-1]["frames"] == len(offsets)
    assert len([row for row in box if row["event"] == "recording_stop"]) == 1
    return frames, box


def main():
    exe = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="pigrec-hourly-") as directory:
        root = Path(directory)
        scenarios = {
            "six_hours": [value for bucket in range(12) for value in (bucket * HALF + (17000 if bucket else 0), (bucket + 1) * HALF - 1)],
            "boundaries": [0, 1790000000, 1799999999, 1800000000, 1819999999, 1820000000,
                           3590000000, 3599999999, 3600000000, 3619999999, 3620000000, 3630000000],
            "gaps": [7200017000, 10799999999, 19800025000, 21000000000],
            "terminal_boundary": [21599999999, 21600000000],
            "mjpg": [0, HALF, 2 * HALF], "empty": [], "policy": [],
        }
        sessions = {}
        for mode, offsets in scenarios.items():
            folder = root / mode
            folder.mkdir()
            invoke(exe, mode, folder)
            session, = folder.glob("recording-*")
            sessions[mode] = session
            frames, box = verify(session, offsets)
            if mode == "six_hours":
                assert len(list(session.glob("hour-*"))) == 6 and len(list(session.rglob("*.mkv"))) == 12
            if mode == "mjpg":
                original = (folder / "original.jpg").read_bytes()
                assert all(payload == original for path in session.rglob("*.mkv") for _, payload in packets(path)[0])
            if mode == "boundaries":
                assert [row["event_ids"] for row in frames] == [[], [1], [1], [1], [1], [], [2], [2], [2], [2], [3], [3]]
                spans = [row for row in box if row["event"] == "event_segment"]
                assert [(row["event_id"], row["video_file"], row["first_frame"], row["last_frame_inclusive"], row["matched_frames"]) for row in spans] == [
                    (1, "hour-0001/video-000000.mkv", 1, 2, 2), (1, "hour-0001/video-000001.mkv", 0, 1, 2),
                    (2, "hour-0001/video-000001.mkv", 3, 4, 2), (2, "hour-0002/video-000002.mkv", 0, 1, 2),
                    (3, "hour-0002/video-000002.mkv", 2, 3, 2)]
                assert all(row["source_file"] == row["video_file"] and row["archive_file"] == row["video_file"][:-4] + ".mp4" for row in spans)
                done = {row["event_id"]: row for row in box if row["event"] == "event_completed"}
                assert [done[i]["matched_frames"] for i in (1, 2, 3)] == [4, 4, 2]
                assert [done[i]["truncated_by_stop"] for i in (1, 2, 3)] == [False, False, True]
        for mode in ("invalid_bitrate", "out_of_order"):
            folder = root / mode
            folder.mkdir()
            invoke(exe, mode, folder)
        # 폴더 이름의 숫자와 영상 구간이 맞지 않는 파일/외부 경로를 재귀 탐색으로 승인하면 안 된다.
        for case in ("wrong-folder", "bad-mapping", "missing-source", "unrelated-folder"):
            copy = root / case
            shutil.copytree(sessions["boundaries"], copy)
            if case == "wrong-folder":
                shutil.copy2(copy / "hour-0001/video-000000.mkv", copy / "hour-0002/video-000000.mkv")
            elif case == "bad-mapping":
                path = copy / "blackbox.jsonl"
                path.write_bytes(path.read_bytes().replace(b'"archive_file":"hour-0001/video-000000.mp4"', b'"archive_file":"../outside.mp4"', 1))
            elif case == "missing-source":
                (copy / "hour-0001/video-000000.mkv").unlink()
            else:
                (copy / "unrelated").mkdir()
                (copy / "unrelated/not-a-recording.mkv").write_bytes(b"unrelated data")
            report = inspect(exe, copy)
            assert report["video_valid"] is (case == "unrelated-folder"), (case, report)
            if case == "missing-source":
                assert report["source_unavailable"] and "retention" in report["summary"]
    print("PASS: aligned 6-hour/12-file layout, exact half-hour/hour edges, gaps, events, UTC reversal, raw/JPEG, lazy empty stop and safe recovery")


if __name__ == "__main__":
    main()
