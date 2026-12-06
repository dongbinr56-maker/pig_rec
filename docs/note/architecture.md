# 코드 구조와 인수인계 계약

현재 변경 계약은 **최신 JPEG의 별도 native 비트맵 미리보기(최대 15FPS)**와 **원해상도 H.264 한 번 인코딩 → MKV 직접 저장**이다. AMD AMF 사용 가능 시 우선하고 불가하면 CPU libx264를 사용한다. 기존 직접 MP4 및 schema 4 임시 MKV/무손실 세션은 호환 경로로 구분한다. 저장/미리보기는 [14번](14-native-preview-and-mkv.md), 준비 판정은 [15번](15-preflight-loss-advisory.md), 문서/미사용 파일 정리는 [16번](16-documentation-and-source-cleanup.md)이 기준이다. 사용자 요청으로 이번 변경은 빌드·설치·실행·시험하지 않았으며 아래 설명은 소스 변경 계약이지 검증 완료 결과가 아니다.

## 실행 경로

```mermaid
flowchart TD
    A[install.cmd] --> B[환경 검사 / 필요한 의존성 준비 / Release 빌드]
    B --> C[카메라 없는 시작 진단]
    C --> D[카메라 선택 / 수동 설정 / 미리보기]
    D --> E[동일 모드의 인코더와 처리 성능 시험 / 사용자 확인]
    E --> F[카메라 수신 / 시간과 이벤트 기록]
    F --> G[제한된 파이프 / FFmpeg 실시간 H264]
    G --> H[촬영 중 시간별 최종 MKV 작성]
    F --> P[최신 JPEG / 별도 native 미리보기 스레드 / 최대 15FPS]
    H --> I[인코더 입력 종료 / 남은 출력 마감 / 집계 요약]
    I --> J[요청 시 독립 기록 점검 또는 PNG 내보내기]
    K[이전 임시 MKV / 무손실 세션] --> L[기존 변환과 검증 / 복원 계약]
```

Archive/Restore 런처는 `tools/session.ps1`에서 환경을 준비한 뒤 `PigRec.exe --archive` 또는 `--restore`를 호출한다. 직접 저장 점검 또는 이전 변환 분기는 현재 UI 설정이 아닌 해당 세션의 `recording-start.json`으로 결정한다. 직접 저장 영상의 `--archive`는 재인코딩하지 않는다. `--self-test`는 실제 카메라를 열지 않고 새 H264와 이전 무손실 경로를 각각 검사한다. 일반 UI만 STA를 초기화하고 사용자 INI를 읽는다.

## 파일별 책임

| 파일/그룹 | 책임 / 읽을 지점 |
|---|---|
| [main.cpp](../../src/main.cpp), [main.h](../../include/main.h) | CLI/GUI 분기, Unicode 명령행, 콘솔 취소, UI COM 수명 |
| [app.cpp](../../src/app.cpp), [app.h](../../include/app.h) | AppConfig, LocalAppData INI, 장비별 프로필, 새 H264/1800초 정책 전환, 실제 목표 비트레이트, 임시 파일 교체 |
| [ui.cpp](../../src/ui.cpp), [ui.h](../../src/ui.h) | MainWindow::Impl, 명령 큐/화면 상태, 준비·인코더 시험·확인·직접 저장·마감·종료 및 이전 세션 점검 |
| [power_status.cpp](../../src/power_status.cpp), [power_status.h](../../src/power_status.h) | Windows 전원 조회의 알려짐/불명 구분, 변화 이벤트·저전력 알림, 작업 스레드에 묶인 절전 방지 요청 |
| [control_help.cpp](../../src/control_help.cpp), [control_help.h](../../src/control_help.h) | 표준 수동 옵션·포커스 피킹 등의 한국어 설명과 미등록 항목의 정직한 대체 설명 |
| [session_summary.cpp](../../src/session_summary.cpp), [session_summary.h](../../src/session_summary.h) | 직접 저장은 작은 recording-result 집계/파일 상태로 요약, 이전 세션은 블랙박스·manifest 집계. 자동 영상 재검증 없음 |
| [camera.cpp](../../src/camera.cpp), [camera.h](../../src/camera.h) | 장치 열거, DirectShow 그래프/콜백, 입력 형식, 수동 옵션, 비동기 감시 |
| [options.h](../../src/options.h) | 요청값/조회값/성공 여부/수동 상태 및 관측 나이 계약 |
| [preview_timing.h](../../src/preview_timing.h) | 미리보기 게시 상한과 늦은 프레임 처리; 녹화 타임라인과 별개 |
| [recorder.cpp](../../src/recorder.cpp), [recorder.h](../../src/recorder.h) | 세션/시간 폴더/30분 버킷/프레임/이벤트, 원본과 최종 영상의 경로 연결, 저장 공간, 로그 마감 및 재시작 |
| [mjpeg_mkv.cpp](../../src/mjpeg_mkv.cpp), [mjpeg_mkv.h](../../src/mjpeg_mkv.h) | 제한된 MKV 작성/검사, 원본 JPEG 또는 BGR 바이트와 마이크로초 PTS |
| [json_record.h](../../src/json_record.h) | JSONL 처리에 쓰는 작은 파서/도우미; 임의 범용 JSON 라이브러리로 확대 해석하지 않음 |
| [realtime_h264.cpp](../../src/realtime_h264.cpp), [realtime_h264.h](../../src/realtime_h264.h) | 시간 정보가 있는 제한된 입력 파이프, 소유 FFmpeg의 실시간 인코딩, 제출/출력 집계와 시간 제한 마감 |
| [archive_dispatch.cpp](../../src/archive_dispatch.cpp), [archive_dispatch.h](../../src/archive_dispatch.h) | 세션 시작 파이프라인/코덱으로 직접 H264 컨테이너 점검 또는 이전 H264/무손실 후처리 선택 |
| [h264_archive.cpp](../../src/h264_archive.cpp), [h264_archive.h](../../src/h264_archive.h) | 이전 schema 4의 H264 변환·출력 디코딩/PTS/해시 검사·검증한 임시 원본 정리·재개 |
| [lossless_archive.cpp](../../src/lossless_archive.cpp), [lossless_archive.h](../../src/lossless_archive.h) | 이전 세션의 RGB 무손실 변환, 원본과 독립 해시/PTS 비교, 원본 보존 |
| [restore.cpp](../../src/restore.cpp), [restore.h](../../src/restore.h) | 빈 폴더 PNG/메타데이터 내보내기. 새 H264는 저장된 디코딩 픽셀, 이전 무손실은 원본 기준 픽셀과 대조 |
| [recovery.cpp](../../src/recovery.cpp) | Recorder::inspect_session: 수집 원본/로그 및 완료된 최종 영상의 무결성·디코딩·PTS 점검, 별도 보고서. 파일 수리나 덮어쓰기 아님 |
| [ffmpeg_process.cpp](../../src/ffmpeg_process.cpp), [ffmpeg_process.h](../../src/ffmpeg_process.h) | Windows 인자 인용, 소유 프로세스/Job Object, 취소 및 종료 결과 |
| [self_test.cpp](../../src/self_test.cpp), [self_test.h](../../src/self_test.h) | 새 직접 H264의 작은 저장/점검/PNG 내보내기와 별도 이전 저장 경로 호환 진단 |
| [setup.ps1](../../setup.ps1) | 환경 확인 → 준비 → 빌드 → 선택적 테스트 → 시작 진단 → 보고/실행 |
| [bootstrap.ps1](../../tools/bootstrap.ps1) | Microsoft 서명/설치 프로세스/재부팅, SDK·CMake 검사, 원자적 상태 보고 |
| [environment.ps1](../../tools/environment.ps1) | 프로젝트 잠금, 경로/PE/매니페스트/SDK 검증, 진단 프로세스 |
| [ffmpeg.ps1](../../tools/ffmpeg.ps1) | 고정 FFmpeg SDK 설치·교체·해시/실행 기능 검증 |
| [reset-environment.ps1](../../tools/reset-environment.ps1) | 지정 활성 빌드/SDK만 백업 이동, 실패 시 역순 복구 |
| [package.ps1](../../tools/package.ps1) | 허용된 자체 파일의 소스 폴더 내보내기; ZIP/바이너리 생성 없음 |
| [session.ps1](../../tools/session.ps1) | 세션/출력 폴더 선택과 Archive/Restore CLI 연결 |

UI 구현은 `src/ui.cpp`이며 `src/ui/CMakeLists.txt`가 연결한다. 미사용 NAS/storage CMake 뼈대는 정리했고 NAS 자동 업로드는 구현하지 않았다. 철회한 WebRTC 소스·helper·전용 시험, 미사용 YAML 기본 설정과 구 UI 검사도 현재 소스에서 정리했다. 기존 설치 파일/캐시나 실제 녹화 자료의 삭제와 구분한다.

## 스레드와 소유권

아래 native 미리보기 분리와 MKV 직접 저장은 [14번 변경](14-native-preview-and-mkv.md)의 계약이다. [11번 작업](11-parallel-preview-and-mp4-commit.md)과 [10번 QA](../qa_note/10-parallel-preview-and-mp4-commit.md)의 MP4 표본/시험 결과는 이전 구현에만 해당하며 이번 변경을 검증하지 않는다.

| 실행 주체 | 소유/처리 | 교환 방식 |
|---|---|---|
| UI 스레드 | HWND/GDI, config, 사용자 입력, 확인 창, 실제 표시 FPS | `post()` 명령 큐, Shared 스냅샷; mutex 아래 복사 후 잠금 해제 |
| MainWindow 작업 스레드(MTA) | camera/recorder/active, 저장 큐 소비, 실시간 저장·인코더 마감·명시적 점검 I/O | UI 상태 게시; 취소/종료는 atomic 플래그. 미리보기 공급은 저장 write 완료를 기다리지 않음 |
| 미리보기 작업 스레드 | 최신 JPEG 축소 디코딩·resize·피킹·BGRA 생성, 최대 15FPS 게시 | 처리 중 한 장+최신 pending 한 장. CameraDevice/COM/Recorder 호출 없음. 세대 번호가 바뀐 결과는 게시하지 않음 |
| DirectShow 콜백 | 드라이버 버퍼 수신 시각과 소유 복사본 생성 | 같은 소유 JPEG를 저장 FIFO와 미리보기 최신 슬롯으로 분기. 저장 큐 초과는 원인 계수로 구분 |
| 촬영 옵션 감시 스레드(MTA) | 느린 드라이버 Get 호출 | 최근 완료된 스냅샷/조회 시각을 캐시; 녹화 루프는 캐시를 읽음 |
| FFmpeg 자식 프로세스 | 직접 수집의 디코딩·색 변환·인코딩, 요청한 점검/이전 변환 | 소유 핸들/Job Object, 제한된 파이프, 진행 집계·종료 코드 |

촬영 중 드라이버 Get를 매 프레임 동기로 되돌리면 실측 약 85ms 병목이 재발한다. 긴 드라이버/인코딩 작업은 UI 스레드와 Shared 잠금 밖에 두는 것이 원칙이다. 현재 `select_mode`의 수동 확인 실패 문구는 잠금 안에서 `camera.manual_error()`를 호출해 드라이버를 다시 조회하는 예외가 있다. UI의 INI 저장도 UI 스레드에서 수행하므로 모든 파일 I/O가 작업 스레드에 있다는 뜻은 아니다.

미리보기 잠금 순서는 `preview_mutex`→Shared `mutex`이며 역순 획득을 추가하지 않는다. 입력 Mat의 참조 수명은 작업이 소유하고 원본 픽셀을 수정하지 않는다. 모드·녹화 상태·피킹 변경 때 generation을 갱신해 처리 중인 이전 화면도 폐기한다. 종료는 수집 worker join 뒤 preview worker 종료/join 순서다. 새 변경은 DirectShow 콜백의 같은 소유 JPEG를 최신 미리보기 슬롯에 직접 분기하여 저장 write가 늦어져도 미리보기 공급이 그 완료를 기다리지 않도록 한다. 카메라를 두 번 열거나 저장 입력을 미리보기 FPS로 줄이는 구조가 아니다. 실제 지연 분리와 종료 수명은 이번 작업에서 검증하지 않았다.

감시 종료는 join으로 수명을 보장하지만 드라이버 호출 자체를 강제 취소하지 못하므로 드라이버가 멎으면 종료도 지연될 수 있다. 잠금 안의 재조회와 종료 지연은 코드에서 확인한 제한이며 실제 드라이버 무한 정지 시험을 한 것은 아니다. 저장 코덱 변경이 이 드라이버 수명 문제를 해결하는 것은 아니다.

## 원본과 미리보기 계약

- 직접 저장의 MJPG 수집은 JPEG 패킷 FIFO를 FFmpeg 입력으로 전달한다. 임시 수집 영상을 디스크에 만들지 않고 FFmpeg가 원해상도 디코딩·색 변환·H.264 압축을 한 번 수행하여 최종 MKV에 직접 쓴다. 미리보기는 최신 JPEG를 별도 작업 스레드에서 축소 디코딩하고 최대 15FPS로 native 비트맵을 게시한다. WebRTC/RTSP/go2rtc/WebView2 및 저장 파일 재읽기를 사용하지 않는다. 이전 임시 MKV 세션은 기존 후처리 계약을 유지한다.
- 미리보기에서 의도적으로 건너뛴 프레임과 큐 초과/잘못된 버퍼/디코딩 실패를 구분한다.
- NV12/YUY2/UYVY/RGB32/RGB24는 입력 피치·상하 방향을 검증해 BGR24로 변환한다. YUV에 RGB bottom-up 규칙을 적용하지 않는다.
- 피킹은 축소 화면 에지에만 합성한다. 저장 원본에 초록 오버레이가 들어가면 안 된다.
- 녹화/용량 시험 시작 직전 오래된 대기 프레임을 비워 새 세션의 시작 이전 시각이 유입되지 않게 한다.
- 일반 시작 창은 최대화하고 `미리보기 확대`는 설정 패널을 접어 표시 영역만 넓힌다. 캡처 해상도·저장 크기·프레임을 변경하지 않으며 녹화 중지·이벤트 입력·전원 표시는 유지한다.
- 수동 옵션과 포커스 피킹의 `?`는 호버 툴팁/클릭 설명이다. 설명 조회는 드라이버 호출이나 설정 적용을 하지 않는다. 값의 단위·증가 방향을 모든 장비에 공통으로 단정하지 않는다.

native MJPG 직접 저장 worker는 QC용 추가 JPEG 디코딩을 하지 않는다. `qc_policy=not_measured_native_mjpg_direct`와 QC JSON null/CSV 빈칸은 미측정이며0점이나 정상 판정이 아니다. 피킹은 미리보기에서 유지하고 raw/기존 세션 QC는 해당 경로를 유지한다.

## 전원 관측과 절전 방지

작업 스레드에서 `Monitor::poll()`을 약 1초 주기로 호출하고 인코더 대기/마감 및 이전 후처리 진행 콜백에서도 같은 경로로 확인한다. 자체 감시 스레드를 만들지는 않으므로 느린 드라이버 호출 등으로 작업 스레드가 정지하면 관측도 지연될 수 있다. `GetSystemPowerStatus` 실패·AC 255·배터리 잔량 255는 불명 상태다. `BatteryFlag=255`를 먼저 구분하고, 128인 배터리 없음에는 잔량·충전·남은 시간을 표시하지 않는다. 조회 실패 시 과거 잔량을 현재 정상값으로 재사용하지 않는다.

알려진 AC 연결에서 배터리로 바뀌면 `power_ac_disconnected`를 알린다. 처음부터 배터리인 상태를 연결 분리라고 만들지 않는다. 조회 불명 구간 이후 변화를 확인하면 `observation_gap=true`로 관측 공백을 표시하며 실제 분리 시각을 추정하지 않는다. 배터리 사용 중 잔량 20% 이하는 한 번 알리고, 25% 이상 또는 AC 연결/배터리 없음에서 경고를 재준비한다. 알림은 비차단 화면 메시지이며 자동 녹화 중지 조건이 아니다.

`KeepAwakeGuard`는 새 녹화 시작부터 인코더·파일 마감까지(이전 세션은 후처리 종료까지) 같은 작업 스레드에서 `ES_CONTINUOUS | ES_SYSTEM_REQUIRED`를 요청하고 `ES_CONTINUOUS`로 해제한다. 복사/이동을 금지하고 다른 스레드 요청·API 실패를 상태로 남긴다. 기본 요청은 디스플레이 유지나 전원 계획 변경을 포함하지 않는다. `active=true`는 Windows가 마지막 스레드 요청을 받아들였다는 뜻이며 수동 절전·덮개 동작·배터리 소진·정전을 막는다는 보장이 아니다.

세션이 열려 있는 동안 `power-events.jsonl`에 `event`, `observed_unix_us`, 구조화된 `data`를 추가한다. 녹화 중에는 같은 이벤트를 `recorder.log_event()`로 블랙박스에도 남기고, 블랙박스 마감 후의 상태 변화는 별도 전원 이력에 이어 쓴다. 기록 실패는 화면 알림으로 전달한다. 전원 관측 시각은 호스트 관측 시각이며 영상 센서 시각이 아니다. [09번 작업 노트](09-power-summary-preview-help.md)에 사용자 흐름과 변경 이유를 정리했다.

## 시간·프레임·옵션의 의미

| 값 | 의미 |
|---|---|
| `CameraMode.frame_interval` | DirectShow 100ns 단위의 명목 간격. 소수 FPS를 정수로 반올림해 복원하지 않음 |
| `CameraReceipt.steady` | 호스트 콜백 수신의 단조 시각. 저장 프레임의 FrameTime에 전달하여 경과시간/PTS 계산 |
| `FrameTime.steady` | 작업의 단조 시각. 프레임은 콜백 수신, 이벤트/세션 시작은 `FrameTime::now()` 시각 |
| `SettingsSnapshot.poll_end_steady` | 최근 완료된 옵션 조회의 단조 시각. 현재 시각과 비교해 관측 나이 계산 |
| `unix_us` / `capture_unix_us` | 호스트 UTC 마이크로초. 센서 노출 시각이 아니며 OS 시계 보정으로 역행 가능 |
| `frame` | 세션 전체의 0 기준 저장 프레임 번호 |
| `file_frame` | 분할 파일 안의 0 기준 저장 프레임 번호 |
| `elapsed_us` | 세션 시작 기준 단조 경과시간 |
| `file_pts_us` / `source_file_pts_us` / `file_origin_elapsed_us` | 새 MKV의 재생 PTS(최근접 1ms 반올림), 원수신 간격(µs), 세션 내 파일 원점. 기존 MP4는 1µs 재생 단위 |
| `segment_index` / `hour_index` | 새 H264의 시작 기준 30분/1시간 버킷 인덱스. 로그는 0부터, 표시 폴더 `hour-0001`은 1부터 |
| `planned_begin_elapsed_us` / `planned_end_elapsed_us_exclusive` | 30분 버킷의 계획된 반열린 구간. 첫 프레임이 늦게 와도 경계를 그 프레임 시각으로 미루지 않음 |
| 설정 스냅샷 | 요청값·Set 성공·관측값·자동/수동/불명·조회 시각과 나이. 센서별 매 노출 메타데이터 아님 |
| QC | native MJPG 직접 저장은 미측정(null/CSV 빈칸). raw/기존 경로는 축소 표본 값/시각/나이를 유지하며 매 원본 프레임의 새 측정이 아님 |

이벤트는 UI 등록 시각부터 미래 유효 시간이다. 새 MKV 재생 시각을 1ms로 반올림해도 이벤트 포함 여부는 원호스트 수신 시각으로 결정하고 `elapsed_us`/`capture_unix_us`의 원정밀도를 유지한다. 선택 FPS×초를 확정 프레임 개수로 쓰지 않고 실제 저장 프레임을 `[시작, 끝)` 구간에 매핑한다. 분할·입력 공백·조기 종료를 반영하고 파일별 프레임 번호와 PTS를 남긴다. 직접 저장의 `video_file`/`source_file`/`archive_file`은 모두 같은 최종 MKV의 세션 상대 경로다. 이전 직접 MP4는 기존 상대 경로를 유지한다. 이전 schema 4는 삭제된 원래 수집 파일 식별자와 최종 MP4 경로를 구분한다. 구간 끝의 포함/제외 의미와 0 기준 번호를 변경하면 분석 스크립트도 함께 검증해야 한다.

## 세션 파일과 마감

새 `recording-start.json`은 schema 6, 결과는 schema 2이며 `recording_pipeline=direct_h264`, `container=matroska`, `output_timestamp_unit_us=1000`, `staging_video=false`, `post_stop_reencode=false`를 기록한다. 고정 FFmpeg 9.1의 MKV 재생 시간 단위는 1ms이다. `file_pts_us`는 원수신 간격 `source_file_pts_us`를 최근접 ms로 반올림한 재생 시각이며 원호스트 시간은 별도로 보존한다. 기존 직접 MP4(schema 5/result 1, 1µs 단위)는 읽기 호환 경로에 남는다. `layout=hourly_v1`, `segment_seconds=1800`, `group_seconds=3600` 정책은 유지한다. 세션 시작의 단조 시각 기준이며 벽시계 정각이 아니다. 프레임이 없는 버킷은 생략하고 조기 종료 파일은 짧다.

| 새 세션 파일 예 | 역할 |
|---|---|
| `hour-0001/video-000000.mkv`, `video-000001.mkv` | 촬영 중 작성하는 첫 시간의 H.264 두 분할 |
| `hour-0002/video-000002.mkv` | 두 번째 시간 첫 분할. 시간/분할 인덱스는 시작부터 누적 |
| `hour-N/video-N.frames.jsonl`, `video-N_log.csv` | 해당 프레임 시각·촬영 옵션 기록 |
| `blackbox.jsonl` | 시작·프레임·이벤트·진단·종료의 상세 기록 |
| `recording-result.json` | 마감 결과·제출/인코더/파일 샘플 수·파일 목록; 새 `encoder_and_container_counts`, 전역/파일별 `frames_muxed` |
| `power-events.jsonl` | 전원 변화·조회 결과·절전 방지 요청/해제 |
| `recording-summary.json`, `recording-summary.txt` | 작은 종료 결과로 만든 기계/사용자용 요약 |

새 직접 저장의 MKV는 최종 H.264 파일이다. 별도 임시 원본 MKV, `h264-archive.json`, 분할 `.h264.json`/`.decoded.sha256`, `archive-pending.marker`를 정상 종료에 자동 생성하지 않는다. 이전 schema 4 H264 및 `H264_LOSSLESS` 세션의 파일·검증·원본 정책은 유지하며 새 설정이 과거 자료를 변경하지 않는다.

`RealtimeH264Writer`는 단일 저장 작업 스레드에서 호출한다. 첫 PTS 0 이후 엄격히 증가하는 수신 시각을 제한된 파이프로 전달한다. `write` 성공은 완전한 입력 패킷 전달이며 파일의 영구 저장 보장이 아니다. 새 경로는 FFmpeg가 H.264를 1ms 시간 단위의 Matroska/MKV 컨테이너로 직접 출력하고 실제 파일 범위의 블록 수를 인코더 집계와 대조하도록 변경한다. 기존 MP4는 이전 fragment/mdat 검사 경로로 구분한다. `muxed_frames`와 마감 결과는 컨테이너의 구조·수량 확인이며 독립 payload 디코딩이나 정전 내구성 검증이 아니다. 입력 EOF 뒤 정상 종료·진행 상태·제출/인코더/파일 집계 일치·완전한 EOF 구조가 마감 계약이다. 실패한 결과는 `incomplete`로 남기고 영상·진단 파일을 삭제하지 않는다. `inspect_direct_h264_file`의 MKV 분기는 한 H.264 track/no-lacing/AVC 설정, Block EOF 경계와 증가하는 PTS를 검사하고 완성된 유한 길이 Cluster의 블록만 센다. final은 확정 Segment 길이와 EOF 일치를 요구한다. 1초/16MiB Cluster 분할은 큰 단일 프레임의 절대 메모리 상한이 아니다. CRC·프레임 로그 대조·fsync는 이 구조 검사의 범위 밖이다. MKV의 블록/시간 단위 처리와 기존 MP4 호환을 포함해 이번 변경은 실행 확인하지 않았다.

`incomplete.marker`는 정상 마감을 확인하지 못했음을 뜻한다. 별도 점검은 자료를 검사하고 보고서를 쓰며 원본을 수리하지 않는다. 95%/할당량 정책에 따른 정상 중지와 실제 I/O 실패를 구분한다. 주기 검사 사이의 외부 쓰기를 원자적으로 막지는 못한다.

## 종료 요약과 별도 검증

새 직접 저장 요약은 작은 `recording-result.json`과 파일 컨테이너 구조를 읽어 `counts_scope=recording_result_and_container_counts`를 남긴다. 새 결과의 `verification_state=encoder_and_container_counts`와 이전 `encoder_counts_only`를 구분하고, 이전 MP4 결과도 `finalized` 파일의 실제 mdat/EOF/샘플 수를 검사하는 계약을 유지하며, MKV는 별도 블록 구조 검사로 확장한다. 과거의 잘린 정상 마감 주장을 그대로 받아들이지 않는다. `summary_inspected_blackbox=false`, `summary_performed_video_verification=false`이며 `declared_archive_verified_frames`는 null이다. `collection_complete`는 인코더·컨테이너 집계/표식의 일관성 확인이고 독립 영상 디코딩·해시 검증은 아니다. 전체 블랙박스나 payload 디코딩을 자동 종료에 붙이지 않는다.

이전 세션 요약은 기존 블랙박스/manifest 집계를 유지한다. 장비가 알리지 않은 내부 누락은 추정하지 않으며 미리보기 생략을 녹화 손실에 합산하지 않는다. 요약 생성 성공은 영상 정상 판정이 아니다. JSON과 TXT는 각각 임시 파일 후 교체되므로 동일 생성 ID로 짝을 확인한다. 읽기 전용 창에서는 소유권/생성 표식을 숨기되 파일에는 유지한다.

명시적 기록 점검과 직접 세션의 `--archive`는 저장 H.264 영상의 디코딩 프레임 수·크기·시각과 프레임 로그를 비교한다. 재인코딩하지 않는다. `Restore`는 저장 H.264 영상을 빈/새 출력 폴더에 PNG와 메타데이터로 내보내며 `pixel_lossless=false`, `original_pixels_reconstructed=false`를 유지한다. 압축 전 픽셀이나 센서 RAW를 복구하는 기능이 아니다.

## 인코더·품질·이전 호환

새 저장의 후보 정책은 AMD AMF 우선, 사용 불가 시 CPU libx264이다. 새 정책에는 NVENC/QSV를 포함하지 않는다. 선택한 모드에서 실제로 처리할 수 있는지 확인해야 한다. 인코더 목록 등록만으로 하드웨어 지원을 판단하지 않는다. 후보마다 지원되는 preset/옵션을 사용하고 촬영 전 시험과 본 녹화 설정이 같아야 한다. 낮은 처리 성능을 숨기거나 촬영 중 조용히 다른 인코더로 바꾸지 않는다. 새 CPU 후보는 veryfast이며 이전 종료 후 slow 변환과 목적이 다르다.

사전 준비는 표본 인코딩과 실제 수신 경로의 파일 생성·마감을 확인하고 측정값을 남긴다. [15번 변경](15-preflight-loss-advisory.md) 이후 프레임 누락·큐 초과·낮은 입력/쓰기 FPS·프레임 나이·대기열·지연은 참고 진단이다. 손실0, 입력률95%, 선택 FPS×기간의 수신 개수를 필수로 요구하지 않으며 이 수치만으로 시작을 막지 않는다. 실제 파일 생성·인코더/컨테이너 마감 실패와 수동 설정 오류는 계속 차단한다. 기존 확인창은 실제 관측 누락 수를 표시하고 추가 확인창은 만들지 않는다. 이 정책의 실행 결과는 확인하지 않았다. 녹화FPS는 `frames_muxed` 증가율로 컨테이너 출력 단위에 따라 변동하며 영구 저장 보장이 아니다. `pipeline_cost`는 벽시계 호출 시간이고 GPU 실행 시간과 구분한다.

`preflight_diagnostics.h`는 성공/실패 모두 별도 JSON에 후보/단계/수치를 보존한다. 후보별64개 수치·전체8개 로그의 끝4096바이트·한 파일512KiB를 제한하고 영상/전체블랙박스는 복사하지 않는다. 임시 후보 폴더 삭제 전에 로그를 수집하고 `CREATE_NEW`/원자 게시로 기존 보고서를 보존한다. 저장 실패는 촬영 판정을 바꾸지 않고 UI에 별도로 알린다. 누적 보고서 개수의 자동 삭제 정책은 없다.

목표/최대 비트레이트 100Mbps, 버퍼 목표 200Mbit의 손실 압축이다. 실제 평균 용량·장면별 화질은 보장하지 않는다. 입력 해상도는 유지하며 홀수 해상도는 명시적으로 거부한다. scale 필터의 BT.601 제한 범위 YUV 4:2:0 변환과 tv/SMPTE170M 표시를 일치시키며 AMF VUI 누락은 h264_metadata의 video_full_range_flag=0/matrix_coefficients=6으로 보완한다. 입력에 없는 primaries/TRC는 만들지 않는다. 필터 스레드4·AMF async_depth4를 사용하고 수신 마이크로초 PTS를 전달한다. 입력 파이프 제한은 내부 mux 버퍼의 상한이 아니었다. 기존 MP4의 조각 분할 보완과 새 MKV의 파일 진행 감시는 구분해야 하며, 컨테이너를 바꾼 것만으로 모든 하드웨어의 메모리/장시간 누락이 해결됐다고 주장하지 않는다.

과거 schema 4는 `h264_archive`의 `libx264 slow` 변환·독립 디코딩/PTS/해시 검증 후 해당 임시 MKV 정리 계약을 유지한다. 저장된 손실 영상의 디코딩 해시는 압축 전 픽셀 해시가 아니다. 과거 RGB 무손실은 `libx264rgb QP 0`, 독립 BGR24 해시와 PTS 비교, 원본 보존을 유지한다. 새로운 직접 저장을 위해 이미 실행 중인 이전 변환이나 원본을 종료·교체하지 않는다.

## 설치/운영 변경 시 주의

소스 설치는 자기 프로젝트의 `build/_deps`만 사용한다. 전역 FFmpeg나 과거 백업 SDK를 자동 탐색하지 않는다. 공용 VS/런타임은 검사 후 재사용한다. 고정 FFmpeg 9.1에서 새 경로용 `libx264/yuv420p`와 이전 호환용 `libx264rgb/bgr24`를 모두 검사한다. `-WithTests`만 Python을 요구한다. `-PrepareOnly` 성공은 실행 준비 완료가 아니다.

현재 설치/CMake 경로는 go2rtc/WebView2의 다운로드·공용 런타임 설치·SDK 요구·링크·실행 폴더 복사를 하지 않는다. 철회한 관련 소스/helper·전용 시험은 정리했다. 이미 설치된 공용 런타임·SDK 캐시·사용자 자료는 삭제하지 않는다. `tools/build.ps1`은 이 `setup.ps1`을 호출하는 별칭이다. 삭제 후 남은 CMake 대상과 설치 경로를 빌드·시험하지 않았으므로 통과했다고 주장하지 않는다.

소스 배포에는 `docs` 아래 Markdown과 루트 QA 문서를 포함하지만, 문서에서 연결하는 로컬 `build/...` 증거·녹화물·패키지·SDK는 포함하지 않는다. 따라서 전달본에서 과거 로컬 증거 링크를 열 수 없을 수 있다. 이는 본문에 기록한 당시 결과와 원본 작업 폴더의 증거를 구분하기 위한 것이며, 새 설치의 성공 증거를 대신하지 않는다.

시작 진단은 실제 카메라 없이 새 직접 H.264 저장·점검·PNG 내보내기와 이전 손실/무손실 경로를 구분해 검사한다. `ok=true`와 각 경로의 작은 합성 프레임 수를 확인한다. 이전 `h264_sources_removed`는 임시 원본 정리 계약이므로 새 직접 저장의 완료 조건으로 재사용하지 않는다. 결과 schema는 구현을 확인한다. [09번 QA](../qa_note/09-realtime-h264.md)는 당시 직접 MP4 경로의 기록이며 이번 MKV 진단의 실행 결과가 아니다.

새 INI 로드는 과거 코덱/분할 값을 `H264`/1800초로 전환한다. `TargetBitrateMbps`는 실제 인코더 값이며 1~1000의 정수만 허용하고, 누락·비정수·범위 오류는 기본값 100으로 복구한다. 과거 `EstimatedBitrateMbps`는 호환 입출력만 유지하며 새 인코더 설정이나 용량 예측의 입력으로 사용하지 않는다.

INI에 저장하는 수동 프로필 값은 Set 명령이 성공한 요청값이며 실제 관측값과 구분한다. 촬영 가능 여부는 별도의 수동 읽기 검증이 결정한다. `save_config`는 확인한 생성/키 쓰기/교체 실패를 전달하지만 마지막 INI 캐시 flush 호출의 반환값은 확인하지 않는다. 이는 기존 구현의 제한이며 코덱 전환으로 해소되는 조건이 아니다.

초기화는 활성 항목을 백업 이동한다. SDK 하위 폴더만 지우고 옆의 다운로드 아카이브를 남기면 네트워크 다운로드 대신 재추출한다. 사용자가 최초 설치를 시험하는 동안 `install.cmd`, Archive/Restore, 빌드 래퍼를 실행하면 환경이 다시 준비되므로 그 상태를 바꾸지 않는다.

## 검증의 출발점

**이번 변경에 대해 빌드·실행·시험·앱 조작을 수행하지 않았다.** 현재 미검증 범위는 [최신 QA 상태](../qa_note/12-current-unverified-changes.md)에 정리하고 과거 CTest 목록과 역할은 [QA 목차](../qa_note/README.md)를 따르며 현재 소스의 통과 증거로 대체하지 않는다. 변경한 계약에 대응하는 검사를 선택하고, 하드웨어 없이 통과한 결과를 대상 카메라/노트북 장기 검증으로 확장하지 않는다. 24시간 촬영, 새 Windows에서 공용 도구 설치, 실제 USB/디스크 분리·정전은 남은 현장 검증이다. 매우 긴 파일 경로도 프로그램 전역에서 해결된 상태가 아니다.
