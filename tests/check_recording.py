"""Exercise the Win32 recording UI on a private desktop and join actual MKV pixels to JSONL."""
import csv
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path


def invoke(exe, *args):
    r = subprocess.run([str(exe), *map(str, args)], capture_output=True, timeout=20)
    text = (r.stdout + r.stderr).decode('utf-8', errors='replace')
    if r.returncode:
        raise AssertionError(f'{args[0]} exit {r.returncode}: {text}')
    return text


def check(exe, base):
    dest = base / '시험 녹화'
    dest.mkdir(exist_ok=False)
    marker = dest / 'video-0.mkv'
    marker.write_bytes(b'existing file: do not replace')
    run = invoke(exe, '--session', dest)
    print(run.strip())
    accepted = int(re.search(r'ACCEPTED=(\d+)', run)[1])
    assert marker.read_bytes() == b'existing file: do not replace'
    startfile, = dest.glob('*/recording-start.json')
    start = json.loads(startfile.read_text(encoding='utf-8'))
    assert start['event'] == 'recording_start' and start['camera_backend'] == 'fixture'
    assert (start['width'], start['height'], start['writer_fps'], start['segment_seconds']) == (160,120,24,1)
    assert start['settings']['requested']['gain'] == 32 and start['settings']['observed']['gain'] == 35
    assert start['settings']['observed']['white_balance'] is None
    assert start['settings']['set_ok']['gain'] is True and start['ranges']
    folder = startfile.parent
    videos = sorted(folder.glob('video-*.mkv'), key=lambda p:int(p.stem.split('-')[1]))
    assert len(videos) >= 2
    assert len(list(folder.glob('*.frames.jsonl'))) == len(videos)
    all_rows = []
    for no, video in enumerate(videos):
        assert video.stem == f'video-{no}'
        rows = [json.loads(line) for line in video.with_suffix('.frames.jsonl').read_text(encoding='utf-8').splitlines()]
        pixels = [int(x) for x in re.findall(r'PIXEL=(\d+)', invoke(exe, '--decode', video))]
        with (folder/(video.stem+'_log.csv')).open(encoding='utf-8', newline='') as f:
            legacy = list(csv.DictReader(f))
        assert 0 < len(pixels) == len(rows) == len(legacy), (video.name,len(pixels),len(rows),len(legacy))
        for i, (row,pixel,old) in enumerate(zip(rows,pixels,legacy)):
            assert row['event']=='frame' and row['video_file']==video.name and row['file_frame']==i
            assert row['frame']==len(all_rows) and int(old['file_frame'])==i
            s = row['settings']; q = s['requested']; obs = s['observed']
            assert set(('exposure','gain','white_balance','auto_exposure','auto_wb','auto_focus')) <= q.keys()
            assert s['source']=='test_fixture' and s['set_ok']['gain'] is True
            assert obs['white_balance'] is None and obs['auto_wb'] is None
            assert obs['gain']==q['gain']+3 and obs['auto_focus']==q['auto_focus']
            assert abs(obs['focus']-pixel)<=2, (i,obs['focus'],pixel)
            assert 0 < row['capture_unix_us'] <= s['poll_begin_unix_us'] <= s['poll_end_unix_us']
            assert row['elapsed_us']>=0 and (not all_rows or row['elapsed_us']>=all_rows[-1]['elapsed_us'])
            all_rows.append(row)
    assert len(all_rows)==accepted
    changes = [(r['settings']['requested']['gain'], r['settings']['requested']['auto_focus']) for r in all_rows]
    assert changes[0]==(32,False) and changes[-1]==(62,True) and set(changes)=={(32,False),(62,True)}
    print(f'verified {accepted} delivered frames = {len(all_rows)} JSON objects = decoded video frames; {len(videos)} segments; settings change and nulls preserved')
    return folder


if __name__ == '__main__':
    exe = Path(sys.argv[1]).resolve()
    if len(sys.argv)>2:
        check(exe,Path(sys.argv[2]))   # caller supplies an empty artifact directory
    else:
        with tempfile.TemporaryDirectory(prefix='recording-ui-',dir=Path.cwd()) as d:
            check(exe,Path(d))
