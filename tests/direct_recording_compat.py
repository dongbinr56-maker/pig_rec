"""Independent MP4 fixture proves direct-session inspection/export without reencoding or old manifests."""
import copy
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def save(path, value):
    path.write_text(json.dumps(value, ensure_ascii=False, separators=(",", ":")) + "\n", encoding="utf-8")


def rows(path, values):
    path.write_text("".join(json.dumps(row, ensure_ascii=False, separators=(",", ":")) + "\n" for row in values), encoding="utf-8")


def run(exe, action, session, ffmpeg, output=None, good=True):
    args = [str(exe), action, str(session), str(ffmpeg)]
    if output is not None:
        args.append(str(output))
    result = subprocess.run(args, capture_output=True, timeout=30)
    assert (result.returncode == 0) == good, (action, session.name, result.returncode, result.stdout, result.stderr)
    return result


def main():
    exe, ffmpeg = (Path(arg).resolve(strict=True) for arg in sys.argv[1:3])
    with tempfile.TemporaryDirectory(prefix="pigrec-direct-compat-") as directory:
        root = Path(directory)
        session = root / "직접 녹화 & 검증"
        hour = session / "hour-0001"
        hour.mkdir(parents=True)
        video = hour / "video-000000.mp4"
        subprocess.run([str(ffmpeg), "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=64x48:rate=25",
                        "-frames:v", "3", "-an", "-c:v", "libx264", "-preset", "fast", "-bf", "0",
                        "-pix_fmt", "yuv420p", "-video_track_timescale", "1000000",
                        "-movflags", "+frag_keyframe+empty_moov+default_base_moof", str(video)], check=True, timeout=20)
        name = video.relative_to(session).as_posix()
        start = dict(event="recording_start", schema_version=5, recording_pipeline="direct_h264", codec="H264",
                     staging_video=False, post_stop_reencode=False, layout="hourly_v1", segment_seconds=1800,
                     group_seconds=3600, width=64, height=48, start_unix_us=1800000000000000, target_bitrate_mbps=100)
        frame_rows = [dict(event="frame", frame=i, file_frame=i, video_file=name, source_file=name, archive_file=name,
                           elapsed_us=i * 40000, file_pts_us=i * 40000, capture_unix_us=start["start_unix_us"] + i * 40000,
                           event_ids=[1] if i else [], settings={}) for i in range(3)]
        log = [start, dict(event="event_registered", event_id=1)] + frame_rows + [
            dict(event="event_segment", event_id=1, video_file=name, source_file=name, archive_file=name,
                 first_frame=1, last_frame_inclusive=2), dict(event="event_completed", event_id=1),
            dict(event="recording_stop", clean=True, frames=3, elapsed_us=120000)]
        result = dict(schema_version=1, recording_pipeline="direct_h264", codec="H264", state="finalized",
                      target_bitrate_mbps=100, encoder="libx264", start_unix_us=start["start_unix_us"], end_unix_us=start["start_unix_us"] + 120000,
                      elapsed_us=120000, frames_submitted=3, frames_encoded=3, frames_logged=3, events_registered=1, events_completed=1,
                      known_capture_dropped_frames=0, known_queue_overflow_frames=0, capture_gaps=0,
                      known_capture_loss_count_complete=True, stop_reason="fixture", error="", verification_state="encoder_counts_only",
                      files=[dict(video_file=name, frames_submitted=3, frames_encoded=3, finalized=True, bytes=video.stat().st_size,
                                  playback_duration_us=120000, encoder="libx264")])
        save(session / "recording-start.json", start); save(session / "recording-result.json", result)
        rows(session / "blackbox.jsonl", log); rows(video.with_suffix(".frames.jsonl"), frame_rows)
        csv = video.with_name(video.stem + "_log.csv")
        csv.write_text("frame,session_elapsed_sec,rosc_elapsed_sec,video_file,file_frame,file_pts_sec,fixture\n" +
                       "".join(f"{i},{i*.04:.6f},,{name},{i},{i*.04:.6f},yes\n" for i in range(3)), encoding="utf-8")
        digest = hashlib.sha256(video.read_bytes()).hexdigest(); stamp = video.stat().st_mtime_ns
        for action in ("verify", "inspect", "archive", "cancel"):
            run(exe, action, session, ffmpeg)
        assert hashlib.sha256(video.read_bytes()).hexdigest() == digest and video.stat().st_mtime_ns == stamp
        assert not list(session.rglob("*.mkv")) and not (session / "h264-archive.json").exists()
        exported = root / "PNG 결과 & 시간"
        run(exe, "restore", session, ffmpeg, exported)
        report = json.loads((exported / "restore-report.json").read_text(encoding="utf-8"))
        assert report["verified"] and report["verified_frames"] == 3 and not report["pixel_lossless"]
        assert not report["original_pixels_reconstructed"] and not report["historical_pixel_hash_verified"] and not report["video_reencoded"]
        mapping = [json.loads(line) for line in (exported / "frames.jsonl").read_text(encoding="utf-8").splitlines()]
        assert [row["file_pts_us"] for row in mapping] == [0, 40000, 80000]
        assert [row["event_ids"] for row in mapping] == [[], [1], [1]]
        assert all(row["archive_file"] == name and row["png_sha256"] == row["decoded_sha256"] for row in mapping)
        assert len(list(exported.rglob("*.png"))) == 3 and not (exported / "restore-incomplete.marker").exists()
        run(exe, "restore", session, ffmpeg, exported, good=False)
        for case in ("size", "truncated", "timestamp", "blackbox", "event-range", "schema", "pending", "count", "escape"):
            changed = root / case; shutil.copytree(session, changed)
            changed_video = changed / name
            state = copy.deepcopy(result); changed_rows = copy.deepcopy(frame_rows); changed_log = copy.deepcopy(log)
            if case == "size":
                state["files"][0]["bytes"] += 1
            elif case == "truncated":
                changed_video.write_bytes(changed_video.read_bytes()[:40]); state["files"][0]["bytes"] = 40
            elif case == "timestamp":
                changed_rows[1]["file_pts_us"] += 1
            elif case == "blackbox":
                changed_log[2]["settings"] = {"changed": True}
            elif case == "event-range":
                changed_log[-3]["last_frame_inclusive"] = 50
            elif case == "schema":
                bad = dict(start, schema_version=4); save(changed / "recording-start.json", bad)
            elif case == "pending":
                state["state"] = "incomplete"; state["files"][0]["finalized"] = False
            elif case == "count":
                state["frames_encoded"] = 2
            elif case == "escape":
                state["files"][0]["video_file"] = "../outside.mp4"
            save(changed / "recording-result.json", state); rows(changed / "blackbox.jsonl", changed_log)
            rows(changed_video.with_suffix(".frames.jsonl"), changed_rows)
            run(exe, "verify", changed, ffmpeg, good=False)
        assert hashlib.sha256(video.read_bytes()).hexdigest() == digest and video.stat().st_mtime_ns == stamp
    print("PASS: direct MP4 verification/inspect/archive-without-reencoding, lossy PNG/PTS/events, corruption/incomplete/cancel/output guards")


if __name__ == "__main__":
    main()
