"""Independent decode/µs PTS checks for live H.264; failures use only owned synthetic child processes."""
# 작은 합성 영상만 검사한다. 실행 중인 사용자 녹화/변환 프로세스와 기존 데이터는 탐색하지 않는다.
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def execute(args, expected=0):
    result = subprocess.run([str(arg) for arg in args], capture_output=True, timeout=45)
    assert result.returncode == expected, (args, result.returncode, result.stdout, result.stderr)
    return result


def verify(ffmpeg, path, prefix=False, pts_path=None, size=(320, 240)):
    ffprobe = ffmpeg.with_name("ffprobe.exe")
    probe = execute([ffprobe, "-v", "error", "-select_streams", "v:0", "-show_frames",
                     "-show_entries", "stream=codec_name,width,height,time_base,pix_fmt,color_range,color_space:frame=pts,key_frame", "-of", "json", path])
    data = json.loads(probe.stdout)
    stream = data["streams"][0]
    assert stream["codec_name"] == "h264" and (stream["width"], stream["height"]) == size
    assert stream["time_base"] == "1/1000000" and stream["pix_fmt"] == "yuv420p", stream
    assert stream.get("color_range") == "tv", stream
    assert stream.get("color_space") == "smpte170m", stream
    expected_pts = [int(value) for value in (pts_path or path.with_suffix(".pts")).read_text().splitlines()]
    actual_pts = [int(frame["pts"]) for frame in data["frames"]]
    assert actual_pts == expected_pts[:len(actual_pts)], (actual_pts, expected_pts)
    if prefix:
        assert 30 <= len(actual_pts) <= len(expected_pts)
    else:
        assert len(actual_pts) == len(expected_pts)
    # ffprobe의 헤더 선언만 세지 않고 모든 프레임을 실제 디코딩한다.
    # 큰 선택적 하드웨어 시험은 프레임 해시로 디코딩하여 수 GiB stdout 축적을 피한다.
    color = path.stem.startswith("color_")
    decoded = execute([ffmpeg, "-v", "error", "-xerror", "-err_detect", "explode", "-i", path,
                       "-map", "0:v:0", "-an", "-fps_mode", "passthrough", "-f", "rawvideo" if color else "framehash", "-pix_fmt", "bgr24", "pipe:1"])
    if color:
        assert len(decoded.stdout) == len(actual_pts) * size[0] * size[1] * 3
    else:
        rows = [line for line in decoded.stdout.decode().splitlines() if line and not line.startswith("#")]
        assert len(rows) == len(actual_pts)
    # 최초 moov와 moof가 있어 정상 close 때만 읽을 수 있는 일반 MP4가 아님을 확인한다.
    payload = path.read_bytes()
    assert b"moov" in payload and b"moof" in payload
    if path.stem.startswith("live"):
        keyframes = [int(frame["pts"]) for frame in data["frames"] if frame.get("key_frame")]
        assert len(keyframes) >= 3 and max(b - a for a, b in zip(keyframes, keyframes[1:])) <= 1_100_000, keyframes
    if path.stem.startswith("color_"):
        # full-range 원본을 limited-range로 단순 재해석하면 흑/백/회색 값이 크게 달라져 실패한다.
        for x, y, expected in ((80, 60, (0, 0, 0)), (240, 60, (255, 255, 255)),
                               (40, 180, (32, 32, 32)), (120, 180, (128, 128, 128)),
                               (200, 180, (224, 224, 224)), (280, 180, (0, 0, 255))):
            pixel = decoded.stdout[(y * 320 + x) * 3:(y * 320 + x) * 3 + 3]
            assert all(abs(actual - wanted) <= 5 for actual, wanted in zip(pixel, expected)), (path, tuple(pixel), expected)


def main():
    exe, ffmpeg = (Path(arg).resolve(strict=True) for arg in sys.argv[1:3])
    with tempfile.TemporaryDirectory(prefix="pigrec-realtime-") as temporary:
        root = Path(temporary)
        for mode in ("jpeg", "raw", "single", "abort", "color_raw", "color_jpeg", "overwrite", "badpts", "stall", "early", "hangclose", "cancel", "mismatch", "truncated", "forged", "headeronly", "eofonly", "resume", "live"):
            folder = root / ("합성 & " + mode)
            folder.mkdir()
            execute([exe, mode, folder, ffmpeg])
            assert not list(folder.glob("*.mkv")), "Disk staging is prohibited in direct recording"
            if mode == "live":
                verify(ffmpeg, folder / "live.mp4")
                verify(ffmpeg, folder / "before-eof.mp4", prefix=True, pts_path=folder / "live.pts")
                state = json.loads((folder / "live-result.json").read_text())
                assert state["muxed_before_eof"] >= 30 and state["growths"] >= 2 and state["fragments"] >= 4, state
                assert state["max_memory_growth"] < 512 * 1024 * 1024, state
            elif mode in ("jpeg", "raw", "single", "abort", "color_raw", "color_jpeg"):
                verify(ffmpeg, folder / (mode + ".mp4"), prefix=mode == "abort")
                state = json.loads((folder / (mode + ".json")).read_text())
                assert state["output_bytes"] > 0 and state["input_bytes"] > 0
                if mode != "abort":
                    assert state["muxed_frames"] == state["submitted_frames"]
                    measured = json.loads(execute([exe, "inspect", folder / (mode + ".mp4"), ffmpeg]).stdout)
                    assert measured["muxed_frames"] == state["submitted_frames"]
            elif mode == "overwrite":
                assert (folder / "overwrite.mp4").read_text() == "user-owned"
            else:
                verify(ffmpeg, folder / "restart.mp4")
        # 큰 allocation 없이 실제 정상 파일의 박스 경계/오프셋을 변조한다. 검사는 payload를 읽지 않는다.
        valid = root / "합성 & raw" / "raw.mp4"
        payload = valid.read_bytes()
        for label, modified in (("truncated-tail", payload[:-1]), ("junk-tail", payload + b"bad"),
                                ("invalid-box-size", b"\0\0\0\x04" + payload[4:])):
            broken = root / (label + ".mp4")
            broken.write_bytes(modified)
            execute([exe, "inspect", broken, ffmpeg], expected=1)
        # 선택 시험만 하드웨어를 사용한다. 기본 CTest는 GPU가 없는 PC에서도 동일하게 실행된다.
        if os.environ.get("PIGREC_TEST_AMF") == "1":
            folder = root / "합성 & live-amf"
            folder.mkdir()
            execute([exe, "live-amf", folder, ffmpeg, "h264_amf", "quality", "3840", "2160", "180"])
            verify(ffmpeg, folder / "live-amf.mp4", size=(3840, 2160))
            verify(ffmpeg, folder / "before-eof.mp4", prefix=True, pts_path=folder / "live-amf.pts", size=(3840, 2160))
    print("PASS: direct H264 JPEG/BGR, exact PTS/color, completed on-disk fragments before EOF, bounded memory/growth watchdog, forged progress/truncated MP4 rejection and restart")


if __name__ == "__main__":
    main()
