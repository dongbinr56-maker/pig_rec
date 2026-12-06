# 격리 데스크톱 C++ 하네스의 출력과 실제 영상/로그를 함께 검사한다.
# 완료 마커, 프레임 수, 옵션 관측 나이와 이벤트를 대조하므로 출력 문구만으로 통과하지 않는다.
import json, subprocess, tempfile, sys, re, os
from pathlib import Path

# 시나리오별 stdout/stderr를 남겨 실패 지점과 생성 자료를 함께 확인한다.
def check(exe, root, scenario='baseline'):
    result=subprocess.run([str(exe),str(root),scenario],timeout=45,capture_output=True,text=True,encoding='utf-8',errors='replace')
    (root/'fixture-stdout.txt').write_text(result.stdout,encoding='utf-8')
    (root/'fixture-stderr.txt').write_text(result.stderr,encoding='utf-8')
    assert result.returncode==0, f'{scenario}: exit {result.returncode}\n{result.stdout}\n{result.stderr}'
    assert 'MODE_PROFILE_OK:' in result.stdout
    assert (root/'preferences.ini').exists()
    if scenario in ('preflight-drop','preflight-slow','preflight-backlog'):
        label=scenario.removeprefix('preflight-').upper()
        assert f'PREFLIGHT_{label}_BLOCKED=1' in result.stdout and 'DECODED=0' in result.stdout
        assert not list(root.glob('recording-*')) and not list(root.glob('.pigrec-estimate-*'))
        reports=list((root/'preflight-diagnostics').glob('*.json'))
        assert len(reports)==1
        diagnostic=json.loads(reports[0].read_text(encoding='utf-8'))
        assert diagnostic['success'] is False and diagnostic['media_preserved'] is False
        candidate=diagnostic['candidates'][0]
        assert candidate['encoder']=='libx264' and candidate['state']=='failed' and candidate['stage']=='paced'
        assert candidate['encoder_logs'], 'Encoder stderr tails must survive temporary folder cleanup'
        metrics=candidate['metrics']
        if scenario=='preflight-drop':
            assert metrics['capture_dropped']==1 and metrics['queue_overflows']==1
        elif scenario=='preflight-slow':
            assert metrics['input_fps']<diagnostic['required_fps']*.95
            assert metrics['capture_dropped']==0
        else:
            assert metrics['max_receipt_age_ms']>metrics['receipt_age_limit_ms']
        text=(root/'preflight-error.txt').read_text(encoding='utf-8')
        assert candidate['error'] in text and str(reports[0]) in text
        assert 'DIAGNOSTICS_UI_OK=1' in result.stdout and (root/'preflight-error.png').stat().st_size>1000
        print(f'PASS: {scenario} blocks recording and preserves full readonly diagnostics plus bounded stderr evidence')
        return
    if scenario=='low-headroom':
        assert 'LOW_HEADROOM_PACED_PASS=1' in result.stdout and 'DECODED=0' in result.stdout
        assert 'PREFLIGHT_CANCEL_STATUS_OK=1' in result.stdout
        assert '녹화 준비를 취소했습니다. 설정을 확인한 뒤 다시 준비하세요.' in (root/'cancel-status.txt').read_text(encoding='utf-8')
        assert not list(root.glob('recording-*')) and not list(root.glob('.pigrec-estimate-*'))
        reports=list((root/'preflight-diagnostics').glob('*.json'));assert len(reports)==1
        diagnostic=json.loads(reports[0].read_text(encoding='utf-8'));assert diagnostic['success'] is True
        candidate=diagnostic['candidates'][0];metrics=candidate['metrics']
        assert candidate['state']=='passed' and candidate['stage']=='complete'
        assert metrics['capacity_fps']<diagnostic['required_fps'] and metrics['capacity_headroom']==0
        assert metrics['capture_dropped']==metrics['queue_overflows']==0
        assert metrics['live_muxed_frames_before_stop']>0 and metrics['input_fps']>=diagnostic['required_fps']*.95
        assert metrics['frames_encoded_after_stop']==metrics['frames_muxed_after_stop']==metrics['paced_frames']
        assert '처리 여유 적음' in (root/'headroom-prompt.txt').read_text(encoding='utf-8')
        assert (root/'headroom-warning.png').stat().st_size>1000
        print('PASS: burst below requested FPS reaches full paced pass and explicitly warns about limited headroom')
        return
    if scenario=='low-fps':
        assert 'LOW_FPS_PREFLIGHT_OK=1' in result.stdout
        assert 'PREFLIGHT_CANCEL_STATUS_OK=1' in result.stdout
        assert 'LOW_FPS_COLLECTED=2' in result.stdout and 'DECODED=0' in result.stdout
        assert not list(root.glob('recording-*')) and not list(root.glob('.pigrec-estimate-*'))
        print('PASS: 1 FPS camera reaches preflight confirmation with two paced samples; cancellation starts no recording')
        return
    if scenario=='close-preflight':
        assert 'CLOSE_PREFLIGHT_OK=1' in result.stdout
        assert not list(root.glob('recording-*'))
        assert not list(root.glob('.pigrec-estimate-*'))
        print('PASS: close before consuming completed preflight suppresses start prompt/recording and removes temporary sample')
        return
    if scenario=='rapid-switch':
        assert all(f'{item}=1' in result.stdout for item in ('RAPID_MODE_OK','INDEPENDENT_PROFILE_OK','RAPID_DEVICE_OK','RAPID_CLOSE_PROFILES_OK'))
        assert not list(root.glob('recording-*'))
        print('PASS: immediate slider/mode/device changes preserve independent profiles and queued close persists both devices')
        return
    if scenario=='unknown-start':
        assert 'UNKNOWN_START_BLOCKED=1' in result.stdout
        assert not list(root.glob('recording-*'))
        print('PASS: unknown manual readback blocks both recording button and queued preflight command')
        return
    assert int(re.search(r'PREFLIGHT_NOTICES=(\d+)',result.stdout)[1])>=15
    assert float(re.search(r'MAX_GAP_MS=([\d.]+)',result.stdout)[1])<800
    assert all(f'{item}=1' in result.stdout for item in ('HELP_IDLE_OK','EXPAND_IDLE_OK','HELP_RECORDING_OK','EXPAND_RECORDING_OK','SUMMARY_UI_OK','MINIMUM_LAYOUT_OK'))
    assert 'DIRECT_H264_DURING_CAPTURE=1' in result.stdout
    session,=root.glob('recording-*')
    recording=json.loads((session/'recording-result.json').read_text(encoding='utf-8'))
    assert recording['state']=='finalized' and recording['recording_pipeline']=='direct_h264', recording
    assert recording['verification_state']=='encoder_and_container_counts' and recording['encoder']=='libx264', recording
    assert not (session/'archive-pending.marker').exists()
    assert not (session/'h264-archive.json').exists()
    assert not list(session.rglob('*.decoded.sha256')) and not list(session.rglob('*.h264.json'))
    rows=[json.loads(x) for x in (session/'blackbox.jsonl').read_text(encoding='utf-8').splitlines()]
    frames=[x for x in rows if x.get('event')=='frame']
    assert len(frames)>30
    assert recording['frames_submitted']==recording['frames_encoded']==recording['frames_muxed']==len(frames)
    # 짧은 UI 시험은 30분 경계를 넘지 않는다. 긴 시간 분할 경계는 Recorder 회귀에서 가상 시각으로 검증한다.
    videos=list(session.rglob('video-*.mp4'))
    assert videos and not list(session.rglob('*.mkv'))
    assert not list(session.rglob('*.partial'))
    assert len(videos)==len(recording['files'])
    names={path.relative_to(session).as_posix() for path in videos}
    assert all(path.parent.parent==session and re.fullmatch(r'hour-\d{4,}',path.parent.name) for path in videos)
    assert sum(item['frames_submitted'] for item in recording['files'])==len(frames)
    for item in recording['files']:
        assert item['video_file'] in names and item['finalized'] is True and item['encoder']=='libx264', item
        assert item['frames_submitted']==item['frames_encoded']==item['frames_muxed']>0 and item['playback_duration_us']>0, item
        assert (session/item['video_file']).stat().st_size==item['bytes']>0, item
        assert (session/item['video_file']).with_suffix('.frames.jsonl').exists()
    start=next(item for item in rows if item.get('event')=='recording_start')
    assert start['schema_version']==5 and start['codec']=='H264' and start['pixel_lossless'] is False
    assert start['segment_seconds']==1800 and start['group_seconds']==3600 and start['target_bitrate_mbps']==100
    assert start['recording_pipeline']=='direct_h264' and start['staging_video'] is False and start['post_stop_reencode'] is False
    assert all(item['video_file']==item['source_file']==item['archive_file'] and item['archive_file'] in names for item in frames)
    preflight=[json.loads(row['message']) for row in rows if row.get('event')=='diagnostic' and row.get('type')=='preflight_result']
    assert len(preflight)==1 and preflight[0]['capture_dropped']==preflight[0]['queue_overflows']==0
    assert preflight[0]['live_muxed_frames_before_stop']>0 and preflight[0]['manual_telemetry'] and preflight[0]['preview_parallel']
    assert preflight[0]['capacity_gate']=='advisory' and preflight[0]['decision_basis']=='paced_full_pipeline'
    assert preflight[0]['ending_queue_depth']<=preflight[0]['queue_limit']
    assert preflight[0]['ending_receipt_age_ms']<=preflight[0]['receipt_age_limit_ms']
    assert preflight[0]['pending_muxed_frames']<=preflight[0]['pending_muxed_limit']
    assert preflight[0]['frames_encoded_after_stop']==preflight[0]['frames_muxed_after_stop']==preflight[0]['paced_frames']
    costs=[json.loads(row['message']) for row in rows if row.get('event')=='diagnostic' and row.get('type')=='pipeline_cost']
    assert costs and all(row['timing_scope']=='wall_clock_calls_not_gpu_time' and row['preview_pending_limit']==1 for row in costs)
    assert all(row[key]>=0 for row in costs for key in ('capture_wait_ms','settings_snapshot_ms','write_total_ms','video_write_ms','qc_ms','log_write_ms','preview_work_ms'))
    if scenario=='slow-preview':
        assert 'SLOW_PREVIEW_EXERCISED=1' in result.stdout
        assert sum(row['preview_replaced'] for row in costs)>0
        assert sum(row['frames_written'] for row in costs)>2*sum(row['preview_processed'] for row in costs)
        measured=(len(frames)-1)*1e6/(frames[-1]['elapsed_us']-frames[0]['elapsed_us'])
        assert measured>20, measured
    assert int(re.search(r"DECODED=(\d+)",result.stdout)[1])==len(frames)
    assert all(x['settings']['requested']['gain']==57 for x in frames)
    assert all(x['settings']['controls'][0]['observed_auto'] is False for x in frames)
    assert all(x['settings']['observation_policy']=='async_latest_completed_driver_poll' for x in frames)
    assert all(x['settings_observation_age_clock']=='monotonic' and 0<=x['settings_observation_age_at_write_us']<1000000 for x in frames)
    events=[x for x in rows if x.get('event')=='event_registered']
    assert len(events)==1, [x.get('event') for x in rows]
    spans=[item for item in rows if item.get('event')=='event_segment']
    assert spans and all(item['archive_file'] in names and item['matched_frames']>0 for item in spans)
    assert all(item['video_file']==item['source_file']==item['archive_file'] for item in spans)
    # 툴팁 연결/실제 클릭, 확대 상태, 읽기 전용 요약창을 모두 격리 데스크톱에서 캡처했다.
    for image in ('ui-preview.png','ui-minimum.png','ui-expanded.png','ui-help.png','ui-help-recording.png','ui-expanded-recording.png','ui-summary.png'):
        assert (root/image).stat().st_size>1000, image
    summary_text=(session/'recording-summary.txt').read_text(encoding='utf-8')
    summary_ui=(root/'summary-ui.txt').read_text(encoding='utf-8')
    # 파일의 소유권/생성 세대 표식은 유지하되 사용자용 창에는 노출하지 않는다.
    assert '# generated_by=' in summary_text and '요약 생성 ID:' in summary_text
    visible_summary='\n'.join(line for line in summary_text.splitlines()
                              if not line.startswith(('# generated_by=','요약 생성 ID:'))).strip()
    assert visible_summary in summary_ui.replace('\r\n','\n')
    assert '# generated_by=' not in summary_ui and '요약 생성 ID:' not in summary_ui
    assert '블랙박스' in summary_ui and 'recording-summary.json' in summary_ui and all(name in summary_ui for name in names)
    summary=json.loads((session/'recording-summary.json').read_text(encoding='utf-8'))
    assert summary['codec']=='H264' and summary['target_bitrate_mbps']==100
    assert summary['recorded_frames']==summary['frames_submitted']==summary['frames_encoded']==summary['frames_muxed']==len(frames)
    assert summary['registered_events']==len(events)==1 and summary['completed_events']==1
    assert summary['collection_complete'] is True and summary['recording_pipeline']=='direct_h264'
    assert summary['counts_scope']=='recording_result_and_container_counts' and summary['summary_performed_video_verification'] is False
    assert summary['summary_inspected_blackbox'] is False and summary['verification_state']=='encoder_and_container_counts'
    assert summary['device_loss_known'] is False and summary['preview_skips_counted_as_recording_loss'] is False
    assert summary['incomplete_marker'] is False and summary['archive_pending_marker'] is False
    assert summary['postprocess_state']=='not_required' and summary['declared_archive_verified_frames'] is None
    assert len(summary['files'])==len(videos) and sum(item['recorded_frames'] for item in summary['files'])==len(frames)
    assert {item['archive_file'] for item in summary['files']}==names
    assert all(item['source_exists'] is True and item['archive_exists'] is True and item['archive_state']=='finalized' for item in summary['files'])
    power=[row for row in rows if row.get('event')=='diagnostic' and row.get('type','').startswith('power_')]
    power_data=[(row['type'],json.loads(row['message'])) for row in power]
    assert any(kind=='power_status_at_start' and data['ac']=='online' and data['battery_percent']==80 for kind,data in power_data)
    asleep=[data for kind,data in power_data if kind=='power_sleep_prevention_requested']
    assert asleep and all(data['active'] is (scenario!='power-failure') for data in asleep), asleep
    power_history=[json.loads(line) for line in (session/'power-events.jsonl').read_text(encoding='utf-8').splitlines()]
    assert any(row['event']=='power_sleep_prevention_released' for row in power_history)
    if scenario=='baseline':
        assert 'POWER_BATTERY_ALERT=1' in result.stdout and 'POWER_RESTORED_ACK_OK=1' in result.stdout
        for expected in ('power_ac_disconnected','power_battery_low','power_ac_connected'):
            assert any(kind==expected for kind,_ in power_data), power_data
        low=next(data for kind,data in power_data if kind=='power_battery_low')
        assert low['status']['ac']=='offline' and low['status']['battery_percent']==18 and low['alert'] is True
        assert (root/'ui-power-alert.png').stat().st_size>1000
    if scenario=='power-failure':
        assert 'POWER_FAILURE_VISIBLE=1' in result.stdout
        assert all(data['active'] is False and data['last_operation_ok'] is False for data in asleep)
        assert (root/'ui-power-failure.png').stat().st_size>1000
    if scenario=='unknown-during':
        assert 'UNKNOWN_DURING_STOPPED=1' in result.stdout
        assert any(x.get('event')=='diagnostic' and x.get('type')=='stop_requested' and '수동 설정 확인' in x.get('message','') for x in rows),rows[-8:]
        print('PASS: unknown manual readback during recording stops before accepting an unverified frame')
    else:
        print(f'PASS {scenario}: help/tooltips, expanded preview, fake power alerts, readonly summary, recording lock and direct H264 independently decoded by QA')

# 정상, 시작 전/녹화 중 수동 상태 불명, 빠른 전환, 용량 시험 중 종료 경합을 분리한다.
def run_all(exe, root):
    for scenario in ('baseline','unknown-start','unknown-during','rapid-switch','close-preflight','power-failure','low-fps','slow-preview','preflight-drop','low-headroom','preflight-slow','preflight-backlog'):
        directory=root/scenario
        directory.mkdir(parents=True,exist_ok=True)
        check(exe,directory,scenario)

if __name__=='__main__':
    exe=Path(sys.argv[1]).resolve()
    persistent=sys.argv[2] if len(sys.argv)>2 else os.environ.get('PIGREC_UI_QA_OUTPUT')
    if persistent:
        root=Path(persistent);root.mkdir(parents=True,exist_ok=True);run_all(exe,root)
    else:
        with tempfile.TemporaryDirectory(prefix='pigrec-ui-') as d:run_all(exe,Path(d))
