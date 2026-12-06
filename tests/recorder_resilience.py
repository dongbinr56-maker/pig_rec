# 제품 MKV 판독기를 재사용하지 않고 EBML을 읽어 JPEG 원문 바이트와 마이크로초 PTS를 확인한다.
# 손상 시험은 임시 복사본에만 수행하며 점검 전후 원본 파일 해시가 같아야 한다.
# 프로세스 강제 종료의 보존 범위를 검증하는 시험으로 전원 차단 시험과는 다르다.

"""Independent EBML parsing proves native JPEG bytes and actual timestamps survive muxing."""
from pathlib import Path
import csv
import hashlib
import json
import shutil
import struct
import subprocess
import sys
import tempfile


# 시험 산출물의 EBML 요소 경계를 독립 계산한다. 자식 요소가 부모 경계를 넘으면 실패한다.
def elements(data, begin=0, end=None):
    end = len(data) if end is None else end
    while begin < end:
        start = begin
        n = 1
        while not data[begin] & (0x80 >> (n - 1)):
            n += 1
        tag = int.from_bytes(data[begin:begin+n], 'big')
        begin += n
        n = 1
        while not data[begin] & (0x80 >> (n - 1)):
            n += 1
        size = int.from_bytes(data[begin:begin+n], 'big') & ((1 << (7*n))-1)
        begin += n
        finish = end if size == (1 << (7*n))-1 else begin+size
        assert finish <= end
        yield tag, begin, finish, start
        begin = finish


# TimecodeScale/Duration/SimpleBlock을 직접 읽어 시간축과 native JPEG payload를 대조한다.
def packets(path):
    data = path.read_bytes()
    segment, = [(a,b) for tag,a,b,_ in elements(data) if tag == 0x18538067]
    found = []
    duration = None
    for tag,a,b,_ in elements(data,*segment):
        if tag == 0x1549a966:
            for sub,c,d,_ in elements(data,a,b):
                if sub == 0x2ad7b1:
                    assert int.from_bytes(data[c:d], 'big') == 1000  # nanoseconds/tick
                if sub == 0x4489:
                    duration, = struct.unpack('>d', data[c:d])
        if tag == 0x1f43b675:
            timestamp = None
            for sub,c,d,_ in elements(data,a,b):
                if sub == 0xe7:
                    timestamp = int.from_bytes(data[c:d], 'big')
                if sub == 0xa3:
                    assert data[c:c+4] == bytes([0x81,0,0,0x80])
                    found.append((timestamp, data[c+4:d]))
    return found,duration


def lines(path):
    return [json.loads(x) for x in path.read_text(encoding='utf-8').splitlines()]


# 새 보고서 하나만 추가되어야 한다. 영상/로그/표시 파일의 바이트가 바뀌면 읽기 전용 점검 위반이다.
def inspect(exe, session):
    original = {p.name: hashlib.sha256(p.read_bytes()).digest() for p in session.iterdir() if not p.name.startswith('recovery-report-')}
    before = set(session.glob('recovery-report-*.json'))
    subprocess.run([exe,'inspect',session],check=True,timeout=30)
    report, = set(session.glob('recovery-report-*.json'))-before
    assert original == {p.name: hashlib.sha256(p.read_bytes()).digest() for p in session.iterdir() if not p.name.startswith('recovery-report-')}
    return json.loads(report.read_text(encoding='utf-8'))


def main():
    exe=Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix='pigrec-packets-') as temp:
        root=Path(temp)
        for mode in ['native','csv_failure','json_failure','blackbox_failure','crash']:
            folder=root/mode;folder.mkdir()
            proc=subprocess.run([exe,mode,folder],timeout=30)
            assert proc.returncode == (77 if mode=='crash' else 0),(mode,proc.returncode)
        session,=(root/'native').glob('recording-*')
        frames,duration=packets(session/'video-0.mkv')
        assert [t for t,_ in frames]==[0,33333,333333,1000000,3000000]
        assert duration == 3033333
        source=(root/'native'/'original.jpg').read_bytes()
        assert all(packet==source for _,packet in frames), 'native packets were modified/re-encoded'
        rows=lines(session/'video-0.frames.jsonl')
        assert all(not r['jpeg_encoded_by_app'] for r in rows)
        # 비동기 설정은 마지막 관측값과 관측 나이를 명시해야 하며 하드웨어의 매 프레임 직접 측정으로 보이면 안 된다.
        assert all(r['settings']['observation_policy']=='async_latest_completed_driver_poll' for r in rows)
        assert all(r['settings']['observation_error']=='' for r in rows)
        assert all(r['settings_observation_age_clock']=='monotonic' and r['settings_observation_age_at_write_us']>=25000 for r in rows)
        assert all(max(r['qc']['analysis_width'],r['qc']['analysis_height'])<=640 for r in rows)
        assert [r['qc']['sampled_this_frame'] for r in rows]==[True,False,False,True,True]
        # native 제어를 요청한 적이 없으면 JSON은 null, 호환 CSV는 빈칸이어야 한다.
        assert all(all(v is None for v in r['settings']['requested'].values()) for r in rows)
        with (session/'video-0_log.csv').open(encoding='utf-8',newline='') as stream:
            assert all(all(row[key]=='' for key in ['exposure','gain','white_balance','auto_exposure','auto_wb']) for row in csv.DictReader(stream))
        spans=[r for r in lines(session/'blackbox.jsonl') if r['event']=='event_segment']
        assert len(spans)==1 and spans[0]['playback_last_frame_sec']==1 and spans[0]['playback_end_sec_exclusive']==1.5
        # 정상 stop이 없어 incomplete여도 완전한 19개 프레임과 로그의 일치는 별도로 확인할 수 있다.
        crash,=(root/'crash').glob('recording-*')
        report=inspect(exe,crash)
        assert report['incomplete'] and report['video_valid'] and report['logged_frames']==report['recovered_frames']==19,report
        assert len(packets(crash/'video-0.mkv')[0])==19
        # Remove bytes only in a caller-owned copy; recover the complete prefix and preserve the corrupt original.
        corrupt=root/'truncated';shutil.copytree(crash,corrupt)
        video=corrupt/'video-0.mkv';video.write_bytes(video.read_bytes()[:-40])
        report=inspect(exe,corrupt)
        assert report['incomplete'] and not report['video_valid'] and report['recovered_frames']==18,report
        # 형식이 깨진 로그, 단 1마이크로초의 PTS 불일치, 다른 트랙 코덱/시간축을 모두 일관성 실패로 검출해야 한다.
        badlog=root/'malformed';shutil.copytree(session,badlog)
        with (badlog/'blackbox.jsonl').open('ab') as out:out.write(b'{"event":')
        report=inspect(exe,badlog)
        assert not report['video_valid'] and any('Invalid blackbox' in x for x in report['issues'])
        badpts=root/'wrong-pts';shutil.copytree(session,badpts)
        path=badpts/'video-0.frames.jsonl';text=path.read_text(encoding='utf-8');path.write_text(text.replace('"file_pts_us":33333,','"file_pts_us":33334,'),encoding='utf-8')
        assert not inspect(exe,badpts)['video_valid']
        altered=root/'blackbox-value';shutil.copytree(session,altered)
        path=altered/'blackbox.jsonl';text=path.read_text(encoding='utf-8');path.write_text(text.replace('"file_pts_us":33333,','"file_pts_us":33334,'),encoding='utf-8')
        assert not inspect(exe,altered)['video_valid']
        wrongtrack=root/'track-codec';shutil.copytree(session,wrongtrack)
        path=wrongtrack/'video-0.mkv';data=path.read_bytes();assert b'V_MJPEG' in data
        path.write_bytes(data.replace(b'V_MJPEG',b'V_XXXXX',1))
        assert not inspect(exe,wrongtrack)['video_valid']
        wrongscale=root/'time-scale';shutil.copytree(session,wrongscale)
        path=wrongscale/'video-0.mkv';data=path.read_bytes();assert bytes.fromhex('2ad7b18203e8') in data
        path.write_bytes(data.replace(bytes.fromhex('2ad7b18203e8'),bytes.fromhex('2ad7b18203e9'),1))
        assert not inspect(exe,wrongscale)['video_valid']
    print('PASS: native byte preservation, VFR/decoder timestamps, sampled QC, null settings, event gap, restart faults, crash prefix and read-only recovery')

if __name__=='__main__':main()
