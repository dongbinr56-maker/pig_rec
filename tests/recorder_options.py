# 합성 Recorder 산출물을 표준 CSV/JSON 판독기로 독립 검사한다.
# 프레임 번호/PTS/설정 null/이벤트 구간/정상 및 오류 종료가 영상 내용과 같은 의미를 갖는지 확인한다.
# 실제 카메라와 디스크 포화 없이 C++ fixture를 새 임시 폴더에서 실행한다.

"""Decode actual MKVs and verify logs, forward event ranges, clock jumps and failure finalization."""
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile


# 요청/관측/설정 성공을 각각 기대값으로 선언하여 알 수 없는 값을 기본 숫자로 채우는 회귀를 잡는다.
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
        "controls": [dict(key="camera.focus", name="초점", requested=7, observed=8,
                          set_ok=True, manual_supported=True, observed_auto=False)],
    }


def read_lines(path):
    return [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines()]


def check_settings(actual, expected):
    for key, value in expected.items():
        assert json.dumps(actual[key], sort_keys=True) == json.dumps(value, sort_keys=True), (key, actual[key])


def run(exe, root, mode):
    folder = root / mode
    folder.mkdir()
    subprocess.run([exe, mode, folder], check=True, timeout=30)
    session, = folder.glob("recording-*")
    return session


# 두 분할의 로컬 번호는 각각 0부터, 세션 번호는 연속이어야 한다.
# 불규칙 PTS와 역행 UTC, 샘플 재사용 QC의 나이를 각각 별도로 검증한다.
def check_frames(session):
    records = []
    for segment in range(2):
        stem = f"video-{segment}"
        rows = read_lines(session / (stem + ".frames.jsonl"))
        assert len(rows) == 2, f"{stem}: {len(rows)} JSON rows for two decoded frames"
        with (session / (stem + "_log.csv")).open(encoding="utf-8", newline="") as f:
            csv_rows = list(csv.DictReader(f))
        assert len(csv_rows) == len(rows)
        for local, (row, legacy) in enumerate(zip(rows, csv_rows)):
            n = len(records)
            assert (row["event"], row["frame"], row["file_frame"], row["video_file"]) == ("frame", n, local, stem + ".mkv")
            assert row["capture_unix_us"] == 1700000000000900 - n
            assert row['file_pts_sec'] == ([0, .019] if segment == 0 else [0, .23])[local]
            assert row['settings']['observation_policy'] == 'synchronous_driver_poll'
            assert row['settings_observation_age_at_write_us'] is None
            expected = settings()
            expected["requested"]["gain"] += n
            if segment:
                for key in ("observed", "set_ok"):
                    expected[key] = dict.fromkeys(expected[key])
                expected["poll_begin_unix_us"] = expected["poll_end_unix_us"] = None
            check_settings(row["settings"], expected)
            assert (int(legacy['frame']), int(legacy['file_frame']), legacy['video_file']) == (n, local, row['video_file'])
            assert legacy['rosc_elapsed_sec'] == '' and float(legacy['file_pts_sec']) == row['file_pts_sec']
            assert (int(legacy['gain']), int(legacy['qc_focus_loss']), int(legacy['qc_glare'])) == (32+n, 1, 0)
            assert legacy['qc_motion'] == '' and row['qc']['motion'] is None
            records.append(row)
    assert [r['elapsed_us'] - records[0]['elapsed_us'] for r in records] == [0, 19000, 1500000, 1730000]
    blackbox = read_lines(session / "blackbox.jsonl")
    assert [r for r in blackbox if r['event'] == 'frame'] == records
    assert blackbox[0]['event'] == 'recording_start'
    assert blackbox[0]['file_pts_mode'] == 'host_receipt_vfr'
    assert not (session / 'incomplete.marker').exists()
    assert [r['qc']['sampled_this_frame'] for r in records] == [True, False, True, False]
    assert [r['qc']['sample_age_us'] for r in records] == [0, 19000, 0, 230000]
    assert blackbox[-1]['event'] == 'recording_stop' and blackbox[-1]['frames'] == 4
    assert blackbox[-1]['clean'] is True
    assert len([r for r in blackbox if r['event'] == 'recording_stop']) == 1
    assert len([r for r in blackbox if r['event'] == 'segment_opened']) == 2
    assert len([r for r in blackbox if r['event'] == 'segment_closed']) == 2
    return records, blackbox


def main():
    exe = Path(sys.argv[1]).resolve(strict=True)
    scratch = sys.argv[2] if len(sys.argv) > 2 else None
    with tempfile.TemporaryDirectory(prefix="pigrec-synthetic-", dir=scratch) as tmp:
        root = Path(tmp)
        session = run(exe, root, "start")
        start = json.loads((session / "recording-start.json").read_text(encoding="utf-8"))
        assert start["event"] == "recording_start" and start["camera_backend"] == 'test-"backend"'
        assert (start["writer_fps"], start["width"], start["height"], start["segment_seconds"]) == (25, 64, 48, 1)
        assert start["rosc_time_input"] == 'raw\t"ROSC"\\\n입력'
        assert start["ranges"]["exposure"] == dict(min=-12, max=-3, step=3, driver_reported=True)
        assert start["ranges"]["gain"] == dict(min=0, max=255, step=1, driver_reported=False)
        check_settings(start["settings"], settings())
        check_frames(run(exe, root, "frames"))
        records, blackbox = check_frames(run(exe, root, "events"))
        # 이벤트는 등록 시각부터의 반열린 구간이다. 끝 시각과 정확히 같은 프레임은 제외된다.
        # 명목 FPS로 계산한 40장은 안내값이며 실제 포함된 프레임은 수신 시간으로 판정한 3장이다.
        registrations = [r for r in blackbox if r['event'] == 'event_registered']
        assert len(registrations) == 3 and registrations[0]['title'] == 'ROCS1'
        assert registrations[0]['description'] == '돼지 심정지 발생'
        assert registrations[0]['nominal_frame_count'] == 40
        assert [r['event_ids'] for r in records] == [[1, 2, 3], [1, 2, 3], [1, 2], [2]]
        spans = [r for r in blackbox if r['event'] == 'event_segment' and r['event_id'] == 1]
        assert [(s['video_file'], s['first_frame'], s['last_frame_inclusive'], s['matched_frames']) for s in spans] == [
            ('video-0.mkv', 0, 1, 2), ('video-1.mkv', 0, 0, 1)]
        assert [(s['playback_begin_sec'], s['playback_end_sec_exclusive']) for s in spans] == [(0, .059), (0, .1)]
        completed = {r['event_id']: r for r in blackbox if r['event'] == 'event_completed'}
        assert completed[1]['matched_frames'] == 3 and completed[1]['truncated_by_stop'] is False
        assert completed[2]['matched_frames'] == 4 and completed[2]['truncated_by_stop'] is True
        assert completed[1]['segment_count'] == completed[2]['segment_count'] == 2
        assert completed[3]['matched_frames'] == 2 and completed[3]['truncated_by_stop'] is False
        assert completed[3]['segment_count'] == 1
        assert any(r['event'] == 'diagnostic' and r['type'] == 'capture_gap' for r in blackbox)
        # 실패한 첫 프레임도 이벤트 완료/오류/종료 로그를 남기되 저장 프레임을 만들어 내면 안 된다.
        failure = read_lines(run(exe, root, "invalid") / "blackbox.jsonl")
        assert any(r['event'] == 'error' for r in failure)
        assert failure[-1]['event'] == 'recording_stop' and failure[-1]['clean'] is False
        assert failure[-1]['frames'] == 0
        done, = (r for r in failure if r['event'] == 'event_completed')
        assert done['matched_frames'] == 0 and done['truncated_by_stop'] is True
        # 95%/할당량 정책 중지는 clean=true, 조회 실패는 clean=false여야 한다.
        # 카메라가 멈춰 프레임이 0개인 경우에도 정리 로직과 중복 방지가 작동해야 한다.
        for mode, reason in [('storage_limit', '95%'), ('storage_quota', 'quota'), ('storage_query', 'Cannot query')]:
            storage = read_lines(run(exe, root, mode) / "blackbox.jsonl")
            stopped = storage[-1]
            assert stopped['event'] == 'recording_stop' and stopped['clean'] is (mode != 'storage_query')
            assert stopped['frames'] == 0 and reason in stopped['reason'], stopped
            assert len([r for r in storage if r['event'] == 'segment_closed']) == 1
            if mode == 'storage_query':
                assert any(r['event'] == 'error' and reason in r['message'] for r in storage)
            else:
                assert any(r['event'] == 'automatic_stop' and reason in r['reason'] for r in storage)
                assert not any(r['event'] == 'error' for r in storage)
            interrupted, = (r for r in storage if r['event'] == 'event_completed')
            assert interrupted['matched_frames'] == 0 and interrupted['truncated_by_stop'] is True
            if mode == 'storage_limit':
                readings = [r['used_percent'] for r in storage if r['event'] == 'storage_status']
                assert readings == [0, 94.99, 95], readings
    print("PASS: video/CSV/JSONL identity, session blackbox, event boundaries, clock jumps, 95%/quota/query stops without frames")


if __name__ == "__main__":
    main()
