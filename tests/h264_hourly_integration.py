"""Camera-free end-to-end check: synthetic elapsed time -> 12 MP4s -> ffprobe PTS."""
# 6시간을 실제 기다리지 않는다. 24개 합성 프레임을 경계 양쪽에 배치하고 최종 파일까지 검증한다.
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile


def read_rows(path):
    return [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines()]


def run(application, fixture, probe, destination):
    destination.mkdir(parents=True, exist_ok=True)
    assert not list(destination.glob("recording-*")), "Use a new QA output folder"
    subprocess.run([str(fixture), "six_hours", str(destination)], check=True, timeout=30)
    session, = destination.glob("recording-*")
    subprocess.run([str(application), "--archive", str(session)], check=True, timeout=100)
    state = json.loads((session / "h264-archive.json").read_text(encoding="utf-8"))
    assert state["state"] == "complete" and state["source_cleanup_complete"] is True
    assert state["frames_verified"] == 24 and state["target_bitrate_mbps"] == 100
    assert len(list(session.glob("hour-*"))) == 6
    assert len(list(session.rglob("*.mp4"))) == 12
    assert not list(session.rglob("*.mkv")) and not list(session.rglob("*.partial"))
    assert not (session / "archive-pending.marker").exists()
    # 원본이 삭제된 최종 세션도 기록 점검에서 정상으로 판정해야 한다.
    subprocess.run([str(fixture), "inspect", str(session), str(probe)], check=True, timeout=30)
    report, = session.glob("recovery-report-*.json")
    inspected = json.loads(report.read_text(encoding="utf-8"))
    assert inspected["video_valid"] and not inspected["source_unavailable"], inspected
    assert inspected["logged_frames"] == inspected["recovered_frames"] == 24, inspected
    frames = [row for row in read_rows(session / "blackbox.jsonl") if row["event"] == "frame"]
    output = []
    for bucket in range(12):
        relative = f"hour-{bucket // 2 + 1:04d}/video-{bucket:06d}.mp4"
        video = session / relative
        records = [row for row in frames if row["archive_file"] == relative]
        data = json.loads(subprocess.check_output([
            str(probe), "-v", "error", "-select_streams", "v:0",
            "-show_entries", "stream=codec_name,width,height,time_base:frame=pts",
            "-show_frames", "-of", "json", str(video)], timeout=10))
        stream, = data["streams"]
        assert stream["codec_name"] == "h264" and stream["time_base"] == "1/1000000"
        assert [row["pts"] for row in data["frames"]] == [row["file_pts_us"] for row in records]
        assert len(records) == 2
        manifest = json.loads(video.with_suffix(".h264.json").read_text(encoding="utf-8"))
        assert manifest["source_removed"] is True and manifest["pixel_lossless"] is False
        assert manifest["preset"] == "slow" and manifest["target_bitrate_mbps"] == 100
        assert hashlib.sha256(video.read_bytes()).hexdigest() == manifest["archive_sha256"]
        output.append({"file": relative, "frames": len(records), "pts_us": [row["pts"] for row in data["frames"]]})
    summary = {"ok": True, "synthetic_elapsed_hours": 6, "real_six_hour_capture": False,
               "folders": 6, "videos": 12, "frames": 24, "staging_videos_remaining": 0,
               "final_archive_inspection": inspected["video_valid"], "outputs": output}
    (destination / "integration-result.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    print("PASS: synthetic 6-hour timeline -> 6 folders / 12 verified H264 MP4 files / 24 frames; no staging MKV remains")


if __name__ == "__main__":
    application, fixture, probe = [Path(value).resolve(strict=True) for value in sys.argv[1:4]]
    if len(sys.argv) > 4:
        run(application, fixture, probe, Path(sys.argv[4]).resolve())
    else:
        with tempfile.TemporaryDirectory(prefix="pigrec-six-hour-") as directory:
            run(application, fixture, probe, Path(directory))
