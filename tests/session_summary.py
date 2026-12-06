"""Independent JSONL fixtures prove honest counts, state provenance and safe summary replacement."""
# 구형 보관 경로는 표식 파일, 직접 저장 경로는 실제 MP4 구조를 검사한다. 요약은 디코딩하지 않는다.
import copy
import ctypes
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def json_text(value):
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"))


def save_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json_text(value) + "\n", encoding="utf-8")


def run(exe, path, expected=0, cancel_after=None):
    args = [str(exe), str(path)]
    if cancel_after is not None:
        args.append(str(cancel_after))
    result = subprocess.run(args, capture_output=True, timeout=30)
    assert result.returncode == expected, (result.returncode, result.stdout, result.stderr)
    return result


def output(path):
    return json.loads((path / "recording-summary.json").read_text(encoding="utf-8"))


def fixture(root, name, codec="H264", frames=3):
    path = root / name
    path.mkdir()
    start = dict(event="recording_start", schema_version=4 if codec == "H264" else 3,
                 codec=codec, start_unix_us=1_800_000_000_000_000)
    if codec == "H264":
        start["target_bitrate_mbps"] = 100
    source = "hour-0001/video-000000.mkv" if codec == "H264" else "video-0.mkv"
    archive = "hour-0001/video-000000.mp4" if codec == "H264" else "video-0.lossless.mp4"
    save_json(path / "recording-start.json", start)
    (path / source).parent.mkdir(parents=True, exist_ok=True)
    (path / source).write_bytes(b"fixture source, no decoding is expected")
    rows = [start, dict(event="event_registered", event_id=1)]
    for i in range(frames):
        row = dict(event="frame", frame=i, file_frame=i, video_file=source,
                   elapsed_us=i * 33333, capture_unix_us=start["start_unix_us"] - i)
        if codec == "H264":
            row.update(source_file=source, archive_file=archive)
        rows.append(row)
    rows += [dict(event="event_completed", event_id=1),
             dict(event="diagnostic", type="stop_requested", message="사용자가 중지했습니다."),
             dict(event="recording_stop", clean=True, frames=frames, elapsed_us=frames * 33333,
                  unix_us=start["start_unix_us"] - 9_000_000, reason="user_or_application_stop")]
    save_rows(path, rows)
    return path, rows, source, archive


def save_rows(path, rows):
    (path / "blackbox.jsonl").write_text("".join(json_text(row) + "\n" for row in rows), encoding="utf-8")


def manifest(path, source, archive, state="complete", frames=3, error="", pending=False):
    legacy = source == "video-0.mkv"
    session_name = "lossless-archive.json" if legacy else "h264-archive.json"
    suffix = ".lossless.json" if legacy else ".h264.json"
    per_file = Path(source).with_suffix(suffix)
    save_json(path / session_name, dict(schema_version=1, state=state, frames_verified=frames, error=error,
                                      segments=[per_file.as_posix()]))
    save_json(path / per_file, dict(schema_version=1, state="verified", source_file=source,
                                  archive_file=archive, frame_count=frames))
    (path / archive).write_bytes(b"fixture archive, no decode/hash verification is performed")
    if pending:
        (path / "archive-pending.marker").write_text("pending")


def original_hashes(path):
    return {item.relative_to(path).as_posix(): hashlib.sha256(item.read_bytes()).hexdigest()
            for item in path.rglob("*") if item.is_file() and not item.name.startswith("recording-summary.")}


def direct_summary_fixtures(exe, root, ffmpeg):
    path = root / "직접 경량 요약"
    path.mkdir()
    name = "hour-0001/video-000000.mp4"
    video = path / name
    video.parent.mkdir()
    subprocess.run([str(ffmpeg), "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=64x48:rate=25",
                    "-frames:v", "3", "-an", "-c:v", "libx264", "-bf", "0", "-pix_fmt", "yuv420p",
                    "-movflags", "+frag_keyframe+empty_moov+default_base_moof", str(video)], check=True, timeout=20)
    start = dict(event="recording_start", schema_version=5, recording_pipeline="direct_h264", codec="H264",
                 staging_video=False, post_stop_reencode=False, layout="hourly_v1", segment_seconds=1800,
                 group_seconds=3600, width=64, height=48, start_unix_us=1800000000000000, target_bitrate_mbps=100)
    save_json(path / "recording-start.json", start)
    state = dict(schema_version=1, recording_pipeline="direct_h264", codec="H264", state="finalized",
                 target_bitrate_mbps=100, encoder="libx264", start_unix_us=start["start_unix_us"], end_unix_us=start["start_unix_us"] + 120000,
                 elapsed_us=120000, frames_submitted=3, frames_encoded=3, frames_logged=3, events_registered=1, events_completed=1,
                 known_capture_dropped_frames=2, known_queue_overflow_frames=1, capture_gaps=1,
                 known_capture_loss_count_complete=True, stop_reason="direct test", error="", verification_state="encoder_counts_only",
                 files=[dict(video_file=name, frames_submitted=3, frames_encoded=3, finalized=True, bytes=video.stat().st_size,
                             playback_duration_us=120000, encoder="libx264")])
    save_json(path / "recording-result.json", state)
    box = path / "blackbox.jsonl"
    box.write_bytes(b"deliberately unreadable; automatic summary must use result counters")
    # 읽기 자체가 금지된 블랙박스에서도 종료 요약이 성공해야 한다. 크기/속도 추정으로 우회하지 않는다.
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateFileW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p,
                                  ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p]
    kernel.CreateFileW.restype = ctypes.c_void_p
    kernel.CloseHandle.argtypes = [ctypes.c_void_p]
    handle = kernel.CreateFileW(str(box), 0x80000000, 0, None, 3, 0x80, None)
    assert handle != ctypes.c_void_p(-1).value, ctypes.get_last_error()
    try:
        run(exe, path)
    finally:
        kernel.CloseHandle(handle)
    got = output(path)
    assert got["collection_complete"] and not got["log_valid"] and not got["summary_inspected_blackbox"]
    assert got["counts_scope"] == "recording_result_and_container_counts" and not got["summary_performed_video_verification"]
    assert got["recorded_frames"] == got["frames_muxed"] == got["frames_encoded"] == got["frames_submitted"] == 3
    assert got["postprocess_state"] == "not_required" and got["verification_state"] == "encoder_counts_only"
    assert got["declared_archive_verified_frames"] is None and got["files"][0]["archive_state"] == "finalized"
    assert got["known_capture_dropped_frames"] == 2 and got["known_queue_overflow_frames"] == 1
    assert "블랙박스 형식/순서: 정밀 검사 미수행" in (path / "recording-summary.txt").read_text(encoding="utf-8")
    for case in ("incomplete", "missing", "size", "counter", "start-time", "bitrate", "escape", "unknown-result", "truncated-container"):
        changed = root / ("direct-" + case)
        shutil.copytree(path, changed)
        result = copy.deepcopy(state)
        if case == "incomplete":
            result["state"] = "incomplete"; result["frames_encoded"] = 2
            result["files"][0].update(frames_encoded=2, finalized=False)
        elif case == "missing":
            (changed / name).unlink()
        elif case == "size":
            result["files"][0]["bytes"] += 1
        elif case == "counter":
            result["frames_encoded"] = 4
        elif case == "start-time":
            result["start_unix_us"] += 1
        elif case == "bitrate":
            result["target_bitrate_mbps"] = 200
        elif case == "escape":
            result["files"][0]["video_file"] = "../outside.mp4"
        elif case == "unknown-result":
            result["schema_version"] = 9
        elif case == "truncated-container":
            # 파일 크기와 정상 마감 메타데이터가 서로 맞아도 실제 MP4가 잘렸으면 거부한다.
            damaged = changed / name
            damaged.write_bytes(damaged.read_bytes()[:-100])
            result["files"][0]["bytes"] = damaged.stat().st_size
        save_json(changed / "recording-result.json", result)
        run(exe, changed)
        got = output(changed)
        assert not got["collection_complete"] and not got["summary_inspected_blackbox"] and not got["summary_performed_video_verification"], case
        assert got["declared_archive_verified_frames"] is None
        if case == "incomplete":
            assert got["frames_encoded"] == 2 and got["frames_submitted"] == 3 and got["postprocess_state"] == "incomplete"


def main():
    exe, ffmpeg = (Path(value).resolve(strict=True) for value in sys.argv[1:3])
    with tempfile.TemporaryDirectory(prefix="pigrec-summary-") as temporary:
        root = Path(temporary)
        direct_summary_fixtures(exe, root, ffmpeg)
        path, rows, source, archive = fixture(root, "정상 녹화 & 요약")
        before = original_hashes(path)
        (path / "archive-pending.marker").write_text("pending")
        run(exe, path)
        summary = output(path)
        assert summary["collection_complete"] and summary["log_valid"]
        assert summary["recorded_frames"] == summary["declared_stop_frames"] == 3
        assert summary["registered_events"] == summary["completed_events"] == 1
        assert summary["stop_reason"] == "사용자가 중지했습니다."
        assert summary["elapsed_us"] == 99999 and summary["end_unix_us"] < summary["start_unix_us"]
        assert summary["postprocess_state"] == "pending" and summary["target_bitrate_mbps"] == 100
        assert not summary["device_loss_known"] and not summary["summary_performed_video_verification"]
        assert summary["files"][0]["source_exists"] and not summary["files"][0]["archive_exists"]
        assert summary["files"][0]["archive_file"] == archive
        assert all(original_hashes(path)[name] == value for name, value in before.items())
        # 성공한 기존 요약은 갱신 가능하지만 사용자가 만든 같은 이름의 파일은 덮어쓰면 안 된다.
        first_generation = summary["generation_id"]
        manifest(path, source, archive)
        (path / source).unlink()
        (path / "archive-pending.marker").unlink()
        run(exe, path)
        summary = output(path)
        assert summary["generation_id"] != first_generation and summary["postprocess_state"] == "complete"
        assert summary["declared_archive_verified_frames"] == 3 and summary["files"][0]["archive_exists"]
        assert not summary["files"][0]["source_exists"]
        text = (path / "recording-summary.txt").read_text(encoding="utf-8")
        assert summary["generation_id"] in text and "새로 수행하지 않았습니다" in text and source in text and archive in text
        for state in ("finalizing", "failed", "cancelled"):
            p, _, s, a = fixture(root, state)
            manifest(p, s, a, "pending" if state == "cancelled" else state,
                     error="H.264 finalization cancelled; source staging preserved" if state == "cancelled" else "test error", pending=True)
            run(exe, p)
            assert output(p)["postprocess_state"] == state
        partial, _, s, a = fixture(root, "partial-cleanup")
        manifest(partial, s, a, "finalizing", frames=1, pending=True)
        run(exe, partial)
        assert output(partial)["postprocess_state"] == "finalizing"
        assert output(partial)["files"][0]["archive_state"] == "inconsistent"
        inconsistent, _, s, a = fixture(root, "complete-but-missing")
        manifest(inconsistent, s, a)
        (inconsistent / a).unlink()
        run(exe, inconsistent)
        assert output(inconsistent)["postprocess_state"] == "inconsistent"
        # 전체 영상 해시 검증 없이도 크기 변경과 문서가 명시한 필수 부속 파일 누락은 알 수 있다.
        for case in ("zero-video", "changed-video-size", "missing-reference", "missing-frame-log", "unknown-manifest-version"):
            p, _, s, a = fixture(root, case)
            manifest(p, s, a)
            document = p / Path(s).with_suffix(".h264.json")
            metadata = json.loads(document.read_text(encoding="utf-8"))
            if case == "zero-video":
                (p / a).write_bytes(b"")
            elif case == "changed-video-size":
                metadata["archive_bytes"] = (p / a).stat().st_size + 1
            elif case == "missing-reference":
                metadata["reference_file"] = Path(s).with_suffix(".decoded.sha256").as_posix()
            elif case == "missing-frame-log":
                metadata["source_frames_jsonl_sha256"] = "0" * 64
            else:
                metadata["schema_version"] = 99
            save_json(document, metadata)
            run(exe, p)
            assert output(p)["postprocess_state"] == "inconsistent", (case, output(p))
        for codec in ("MJPG", "H264_LOSSLESS"):
            p, _, s, a = fixture(root, codec, codec)
            if codec == "H264_LOSSLESS":
                manifest(p, s, a)
            run(exe, p)
            got = output(p)
            assert got["postprocess_state"] == ("complete" if codec == "H264_LOSSLESS" else "not_applicable")
            assert got["files"][0]["source_exists"]
        # 95% 정책/실제 오류가 일반 사용자 종료 요청보다 우선해야 한다.
        for name, reason, clean in (("policy", "Automatic stop: 95%", True), ("io-error", "Disk write failed", False)):
            p, items, _, _ = fixture(root, name)
            items[-1].update(reason=reason, clean=clean)
            save_rows(p, items)
            if not clean:
                (p / "incomplete.marker").write_text("incomplete")
            run(exe, p)
            assert output(p)["stop_reason"] == reason and output(p)["collection_complete"] is clean
        drops, items, _, _ = fixture(root, "known-losses")
        items[1:1] = [
            dict(event="diagnostic", type="capture_dropped", message="2 dropped; lifetime queue_overflows=999 invalid_buffers=50 decode_failures=30 copy_failures=4"),
            dict(event="diagnostic", type="capture_dropped", message="3 dropped"),
            dict(event="diagnostic", type="preview_skipped", message="90000"),
            dict(event="diagnostic", type="capture_gap", message="input gap"),
        ]
        save_rows(drops, items); run(exe, drops)
        got = output(drops)
        assert got["known_capture_dropped_frames"] == 5 and got["known_queue_overflow_frames"] is None
        assert got["capture_gaps"] == 1 and not got["preview_skips_counted_as_recording_loss"]
        structured, items, _, _ = fixture(root, "structured-losses")
        message = dict(dropped_frames_delta=5, queue_overflows_delta=2, invalid_buffers_delta=1, decode_failures_delta=1, copy_failures_delta=1)
        items.insert(1, dict(event="diagnostic", type="capture_dropped_v2", message=json_text(message)))
        save_rows(structured, items); run(exe, structured)
        assert output(structured)["known_capture_dropped_frames"] == 5 and output(structured)["known_queue_overflow_frames"] == 2
        bad_drop, items, _, _ = fixture(root, "invalid-drop-prefix")
        items.insert(1, dict(event="diagnostic", type="capture_dropped", message="prefix 999 dropped"))
        save_rows(bad_drop, items); run(exe, bad_drop)
        assert output(bad_drop)["known_capture_dropped_frames"] == 0 and not output(bad_drop)["known_capture_loss_count_complete"]
        for case in ("crash", "corrupt-tail", "bad-count", "unsafe-path", "event-after-stop", "missing-event", "start-disagreement", "backwards-elapsed"):
            p, items, _, _ = fixture(root, case)
            if case == "crash":
                items = items[:-3]; (p / "incomplete.marker").write_text("incomplete")
            elif case == "bad-count":
                items[-1]["frames"] = 99
            elif case == "unsafe-path":
                items[2]["video_file"] = "../outside.mkv"
            elif case == "event-after-stop":
                items.append(dict(event="event_registered", event_id=2))
            elif case == "missing-event":
                items.insert(1, dict(message="This is valid JSON but is not a valid blackbox record"))
            elif case == "start-disagreement":
                start = copy.deepcopy(items[0]); start["target_bitrate_mbps"] = 101
                save_json(p / "recording-start.json", start)
            elif case == "backwards-elapsed":
                items[3]["elapsed_us"] = -1
            save_rows(p, items)
            if case == "corrupt-tail":
                with (p / "blackbox.jsonl").open("ab") as stream:
                    stream.write(b'{"event":')
            run(exe, p)
            got = output(p)
            assert not got["collection_complete"], (case, got)
            if case != "crash":
                assert not got["log_valid"]
            if case == "corrupt-tail":
                assert got["recorded_frames"] == 3 and got["counts_scope"] == "valid_blackbox_prefix"
            if case == "missing-event":
                assert any("블랙박스 행 2:" in warning for warning in got["warnings"])
        for filename in ("recording-summary.json", "recording-summary.txt"):
            p, _, _, _ = fixture(root, "user-file-" + filename)
            (p / filename).write_text("사용자 원본", encoding="utf-8")
            run(exe, p, expected=1)
            assert (p / filename).read_text(encoding="utf-8") == "사용자 원본"
            assert not list(p.glob("*.tmp"))
        cancelled, _, _, _ = fixture(root, "cancelled-summary", frames=200)
        run(exe, cancelled)
        kept = {name: (cancelled / name).read_bytes() for name in ("recording-summary.json", "recording-summary.txt")}
        run(exe, cancelled, expected=3, cancel_after=30)
        assert all((cancelled / name).read_bytes() == value for name, value in kept.items())
        assert not list(cancelled.glob("*.tmp"))
        large, _, _, _ = fixture(root, "streaming", frames=20000)
        run(exe, large)
        assert output(large)["recorded_frames"] == 20000 and len(output(large)["files"]) == 1
    print("PASS: summary counts/state provenance, UTC reversal, loss semantics, partial/corrupt sessions, legacy, safe atomic refresh and cancellation")


if __name__ == "__main__":
    main()
