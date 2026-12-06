# 원시 BGR 바이트에서 독립 기준 해시를 만들어 복원 검증 자체가 잘못 성공하는지 시험한다.
# 홀수 크기/불규칙 마이크로초 PTS/역행 UTC/한글·공백·& 경로와 이벤트 보존을 함께 확인한다.
# 기준 누락·픽셀 변조·시간 변경·로그 변조·영상 손상·미완료 세션은 모두 성공을 거부해야 한다.

"""Independent byte-reference fixtures; production restoration needs no Python."""
import hashlib
import json
import random
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def run(args, expected=0):
    result=subprocess.run([str(x) for x in args],capture_output=True,text=True,encoding='utf-8',errors='replace',timeout=30)
    assert result.returncode==expected, (args,result.returncode,result.stdout,result.stderr)
    return result


def json_line(row):
    return json.dumps(row,ensure_ascii=False,separators=(',',':'))+'\n'


# 기준 SHA256은 인코딩 전 난수 BGR에서 계산한다. 검증 대상 H.264에서 기준을 다시 만들지 않는다.
def fixture(root, ffmpeg):
    source=root/'원본 session & spaces';source.mkdir()
    width,height=97,65
    raw=random.Random(413).randbytes(width*height*3*3)
    reference=root/'reference pixels.bgr';reference.write_bytes(raw)
    pts=[0,12345,333334]
    archive=source/'video-0.lossless.mp4'
    run([ffmpeg,'-v','error','-y','-f','rawvideo','-pixel_format','bgr24','-video_size',f'{width}x{height}','-framerate','30','-i',reference,
         '-vf',"settb=expr=1/1000000,setpts='if(eq(N,0),0,if(eq(N,1),12345,333334))'",'-c:v','libx264rgb','-pix_fmt','bgr24','-qp','0','-preset','ultrafast','-tune','zerolatency','-bf','0','-fps_mode','passthrough','-enc_time_base','1:1000000','-video_track_timescale','1000000',archive])
    records=[];hashes=[]
    # UTC는 의도적으로 역행시킨다. 수신 PTS와 별도 필드로 원문 보존되어야 한다.
    utc=[1800000000000000,1800000000012345,1799999999333334]
    for i,timestamp in enumerate(pts):
        records.append({'event':'frame','frame':i,'file_frame':i,'video_file':'video-0.mkv','capture_unix_us':utc[i],'elapsed_us':123000+timestamp,'file_pts_us':timestamp,'event_ids':[] if i==0 else [7],'settings':{'source':'fixture\\camera "name"','observed_auto':False}})
        hashes.append(hashlib.sha256(raw[i*width*height*3:(i+1)*width*height*3]).hexdigest())
    frame_text=''.join(map(json_line,records));(source/'video-0.frames.jsonl').write_text(frame_text,encoding='utf-8',newline='')
    event={'event':'event_registered','event_id':7,'title':'ROCS1','description':'돼지 심정지 발생 "quoted"','duration_seconds':.4,'registered_unix_us':utc[1]}
    blackbox=[{'event':'recording_start','width':width,'height':height},records[0],event,records[1],records[2],{'event':'event_completed','event_id':7},{'event':'recording_stop','frames':3,'clean':True}]
    (source/'blackbox.jsonl').write_text(''.join(map(json_line,blackbox)),encoding='utf-8',newline='')
    header=f'#format: frame checksums\n#version: 2\n#hash: SHA256\n#tb 0: 1/1000000\n#codec_id 0: rawvideo\n#dimensions 0: {width}x{height}\n'
    (source/'video-0.reference.sha256').write_text(header+''.join(f'0, {p}, {p}, 33333, {width*height*3}, {h}\n' for p,h in zip(pts,hashes)),encoding='ascii',newline='')
    manifest={'schema_version':1,'state':'verified','source_file':'video-0.mkv','archive_file':archive.name,'reference_file':'video-0.reference.sha256','restored_hash_file':'video-0.restored.sha256','reference_pixel_format':'bgr24','width':width,'height':height,'frame_count':3,'ffmpeg_version':'independent regression fixture','encoder':'libx264rgb','qp':0,'time_base':'1/1000000','source_preserved':False,'source_frames_jsonl_sha256':hashlib.sha256(frame_text.encode()).hexdigest()}
    (source/'video-0.lossless.json').write_text(json_line(manifest),encoding='utf-8',newline='')
    (source/'lossless-archive.json').write_text(json_line({'schema_version':1,'state':'complete','segments':['video-0.lossless.json']}),encoding='utf-8',newline='')
    return source,records,hashes,event


# PNG 자체를 다시 읽은 픽셀 해시까지 일치해야 하며 원본/이벤트 메타데이터도 유지되어야 한다.
def check(exe, ffmpeg, root):
    root.mkdir(parents=True,exist_ok=True)
    run([exe,'--process-tests',ffmpeg,root/'process tests'])
    source,records,hashes,event=fixture(root,ffmpeg)
    before={p.name:hashlib.sha256(p.read_bytes()).hexdigest() for p in source.iterdir()}
    output=root/'restored PNG & 한글';output.mkdir()  # folder picker returns an existing empty folder.
    run([exe,source,output,ffmpeg])
    report=json.loads((output/'restore-report.json').read_text());assert report['verified'] and report['verified_frames']==3
    assert not (output/'restore-incomplete.marker').exists()
    mapping=[json.loads(line) for line in (output/'frames.jsonl').read_text().splitlines()]
    for expected,actual,digest in zip(records,mapping,hashes):
        assert actual['reference_sha256']==actual['decoded_sha256']==actual['png_sha256']==digest
        assert actual['capture_unix_us']==expected['capture_unix_us']
        assert actual['file_pts_us']==expected['file_pts_us']
        assert actual['elapsed_us']==expected['elapsed_us']
        assert actual['event_ids']==expected['event_ids']
        assert (output/actual['png_file']).is_file()
    copied_events=[json.loads(line) for line in (output/'events.jsonl').read_text(encoding='utf-8').splitlines()]
    assert copied_events[0]==event
    assert (output/'metadata'/'blackbox.jsonl').read_bytes()==(source/'blackbox.jsonl').read_bytes()
    assert all(hashlib.sha256((source/name).read_bytes()).hexdigest()==digest for name,digest in before.items())
    print('PASS: exact BGR PNG bytes, irregular microsecond PTS, original UTC reversal and event metadata; originals unchanged')

    # PNG를 만들지 않는 검사 경로도 검증은 수행한다. 기존 출력 덮어쓰기와 원본 내부 출력은 거부한다.
    verify=root/'verify only';run([exe,source,verify,ffmpeg,'--verify-only'])
    assert json.loads((verify/'restore-report.json').read_text())['verified']
    assert not list(verify.rglob('*.png'))
    run([exe,source,output,ffmpeg],1) # never overwrite prior exports.
    run([exe,source,source/'nested output',ffmpeg],1)
    low=root/'low space';run([exe,source,low,ffmpeg,'--low-space'],1)
    assert not json.loads((low/'restore-report.json').read_text())['verified']
    cancelled=root/'cancelled';run([exe,source,cancelled,ffmpeg,'--cancel'],3)
    assert not cancelled.exists()
    print('PASS: verify-only, no-overwrite/source protection, 95% storage stop and cancellation')

    # 손상은 복사본에서만 만든다. 일부 결과가 생겨도 verified=false와 미완료 표시를 유지해야 한다.
    for case in ('missing-reference','wrong-hash','wrong-pts','metadata-mismatch','truncated-video','incomplete-session'):
        damaged=root/case;shutil.copytree(source,damaged)
        if case=='missing-reference':(damaged/'video-0.reference.sha256').unlink()
        elif case=='wrong-hash':
            path=damaged/'video-0.reference.sha256';path.write_text(path.read_text().replace(hashes[0],'0'*64))
        elif case=='wrong-pts':
            path=damaged/'video-0.reference.sha256';path.write_text(path.read_text().replace('0, 12345, 12345,','0, 12346, 12346,'))
        elif case=='metadata-mismatch':
            path=damaged/'video-0.frames.jsonl';path.write_text(path.read_text(encoding='utf-8').replace('"event_ids":[7]','"event_ids":[8]'),encoding='utf-8')
        elif case=='truncated-video':
            path=damaged/'video-0.lossless.mp4';data=path.read_bytes();path.write_bytes(data[:len(data)//2])
        else:(damaged/'incomplete.marker').write_text('incomplete')
        target=root/(case+' output');run([exe,damaged,target,ffmpeg],1)
        assert not json.loads((target/'restore-report.json').read_text())['verified'],case
        assert (target/'restore-incomplete.marker').exists(),case
    print('PASS: missing reference, wrong pixel hash/PTS, changed event metadata, truncated video and incomplete session never verify')


if __name__=='__main__':
    executable=Path(sys.argv[1]).resolve();ffmpeg=Path(sys.argv[2]).resolve()
    if len(sys.argv)>3:check(executable,ffmpeg,Path(sys.argv[3]).resolve())
    else:
        with tempfile.TemporaryDirectory(prefix='pigrec-restore-') as directory:check(executable,ffmpeg,Path(directory))
