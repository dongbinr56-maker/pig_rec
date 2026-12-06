"""Verify actual direct MP4 paths, no staging, fixed bucket/event and completion counters."""
import json, subprocess, sys, tempfile
from pathlib import Path

def read(path): return json.loads(path.read_text(encoding='utf-8'))
exe, ffmpeg = map(lambda s: Path(s).resolve(), sys.argv[1:])
with tempfile.TemporaryDirectory(prefix='pigrec-direct-') as temp:
    for mode in ('six_hours','boundaries','jpeg','empty','partial-open','bad-frame','loss-components','loss-missing','loss-overflow'):
        root=Path(temp)/mode;root.mkdir()
        proc=subprocess.run([str(exe),mode,str(root),str(ffmpeg)],capture_output=True,text=True,encoding='utf-8',errors='replace',timeout=100)
        assert proc.returncode==0,(mode,proc.stdout,proc.stderr)
        session,=root.glob('recording-*')
        start=read(session/'recording-start.json');result=read(session/'recording-result.json')
        assert start['schema_version']==5 and start['recording_pipeline']=='direct_h264'
        assert not start['staging_video'] and not start['post_stop_reencode']
        if mode in ('partial-open','bad-frame'):
            assert result['state']=='incomplete' and result['error'] and (session/'incomplete.marker').exists()
            assert result['frames_submitted']==result['frames_encoded']==result['frames_muxed']==result['frames_logged']==3
            assert not result['known_capture_loss_count_complete']
            assert not read(session/'recording-summary.json')['collection_complete']
            video=session/'hour-0001/video-000000.mp4'
            decoded=subprocess.run([str(ffmpeg.with_name('ffprobe.exe')),'-v','error','-count_frames','-select_streams','v:0',
                                    '-show_entries','stream=nb_read_frames','-of','json',str(video)],capture_output=True,check=True,timeout=20)
            assert int(json.loads(decoded.stdout)['streams'][0]['nb_read_frames'])==3
            if mode=='partial-open':
                assert len(result['files'])==2 and result['files'][1]['frames_encoded']==0 and not result['files'][1]['finalized']
                closed=[json.loads(line) for line in (session/'blackbox.jsonl').read_text(encoding='utf-8').splitlines() if 'segment_closed' in line]
                assert closed[-1]['frames']==0 and closed[-1]['encoder_reported_frames']==0
            print('PASS direct failure',mode,'preserved frames',result['frames_encoded'])
            continue
        assert result['state']=='finalized' and result['verification_state']=='encoder_and_container_counts'
        assert result['frames_submitted']==result['frames_encoded']==result['frames_muxed']==result['frames_logged']
        assert result['known_capture_dropped_frames']==2 and result['known_queue_overflow_frames']==2
        assert result['known_capture_loss_count_complete']==(not mode.startswith('loss-'))
        assert result['stop_reason']=='direct fixture stop'
        assert not list(session.rglob('*.mkv')) and not (session/'h264-archive.json').exists()
        rows=[json.loads(line) for line in (session/'blackbox.jsonl').read_text(encoding='utf-8').splitlines()]
        frames=[row for row in rows if row['event']=='frame'];assert len(frames)==result['frames_encoded']
        for row in frames:
            assert row['video_file']==row['source_file']==row['archive_file'] and row['video_file'].endswith('.mp4')
            assert (session/row['video_file']).is_file()
        for file in result['files']:
            assert file['finalized'] and file['frames_submitted']==file['frames_encoded']==file['frames_muxed']
            assert file['bytes']==(session/file['video_file']).stat().st_size>0
        if mode=='six_hours': assert len(result['files'])==12 and len(list(session.glob('hour-*')))==6
        if mode in ('boundaries','jpeg'):
            spans=[row for row in rows if row['event']=='event_segment']
            assert len(spans)==2 and [s['matched_frames'] for s in spans]==[2,2]
        assert result['events_registered']==result['events_completed']==(1 if mode in ('boundaries','jpeg') else 0)
        print('PASS direct',mode,'frames',len(frames))
