# 14. Native 미리보기와 H.264 MKV 직접 저장

**상태: 소스·설치 정의·문서 변경. 사용자 지시에 따라 이번 변경은 빌드·설치·실행·시험·검증·앱 조작을 하지 않았다.** 실행 중인 앱, 사용자 녹화 자료, 이미 설치된 공용 도구와 의존성 파일을 건드리지 않는다. 아래는 구현 계약과 남은 확인 범위이며 성공한 실행 결과가 아니다.

## 변경 목적과 흐름

새 요청은 최신 JPEG의 native 비트맵 미리보기를 별도 스레드에서 최대 15FPS로 처리하고, 원해상도 저장 입력을 FFmpeg로 H.264 한 번 인코딩하여 최종 MKV에 직접 기록하는 것이다. 미리보기용 H.264 재인코딩, 저장 파일 재읽기, RTSP/go2rtc/WebRTC/WebView2 경로는 현재 구조에서 제외한다. 이전 공유 H.264/WebRTC 단계의 기록은 과거 이력이며 덮어쓰지 않는다.

```mermaid
flowchart LR
    C[카메라 / DirectShow 콜백] --> J[같은 소유 JPEG]
    J --> Q[저장 FIFO / 원해상도 입력]
    Q --> E[FFmpeg H.264 한 번 인코딩]
    E --> M[최종 MKV 직접 저장]
    J --> P[미리보기 최신 슬롯]
    P --> W[별도 스레드 / 축소 디코딩 / 최대 15FPS]
    W --> U[native 비트맵 표시]
```

최신 미리보기 슬롯에는 새 JPEG가 이전 후보를 대체한다. 미리보기 공급은 저장 write 완료를 기다리지 않도록 콜백에서 분기한다. 동일 카메라를 두 번 열거나 저장 프레임을 15FPS로 줄이지 않는다. 녹화 중 피킹은 끄며 미리보기 오버레이가 저장 영상에 들어가지 않는다. 별도 스레드는 드라이버·메모리·CPU/GPU의 모든 병목을 없애는 보장이 아니며 실제 처리율은 이번에 측정하지 않았다.

인코더 선택은 AMD AMF 사용 가능 시 우선하고 사용할 수 없으면 CPU libx264를 사용하는 정책이다. FFmpeg에 인코더 이름이 있다는 것만으로 장비 지원·목표 FPS가 보장되지는 않는다. 목표 비트레이트 100Mbps와 원해상도를 유지하며, 녹화 시작 기준 1시간 폴더 안에 30분 MKV 두 개를 두는 정책도 유지한다. 최종 MKV와 별도의 대용량 임시 원본을 만들거나 종료 후 전체 재인코딩을 하지 않는다.

## 파일·시간·호환 계약

| 항목 | 새 직접 MKV | 기존 직접 MP4 |
|---|---|---|
| 시작/결과 schema | 6 / 2 | 5 / 1 읽기 호환 |
| 파이프라인 | `direct_h264` | 기존 값 보존 |
| 컨테이너 | `container=matroska` | 기존 MP4 |
| 재생 시간 단위 | `output_timestamp_unit_us=1000` | 1µs |
| 최종 영상 예 | `hour-0001/video-000000.mkv` | 기존 `.mp4` 경로 유지 |
| 후처리 | `staging_video=false`, `post_stop_reencode=false` | 기존 직접 저장 계약 |

고정 FFmpeg 9.1의 MKV 재생 타임베이스는 1ms이다. `source_file_pts_us`는 원수신 간격의 마이크로초 시각, `file_pts_us`는 이를 최근접 ms로 반올림한 실제 재생 시각이다. 정확히 0.5ms인 경우 위로 올리는 `h264_mkv_pts_us` 정책을 사용한다. `elapsed_us`와 `capture_unix_us`는 원정밀도를 유지한다. 이벤트 포함 여부는 반올림된 재생 시간이 아닌 원호스트 수신 시각으로 결정하며 파일/프레임 매핑에 두 의미를 혼합하지 않는다.

`video_file`, `source_file`, `archive_file`은 새 직접 저장에서 같은 최종 MKV를 가리킨다. 기존 직접 MP4 및 schema 4 임시 원본/무손실 세션은 해당 시작 메타데이터로 분기하며 이번 설정 변경이 과거 영상을 변환하거나 덮어쓰지 않는다. PNG 내보내기는 손실 H.264의 디코딩 픽셀이며 압축 전 원본 픽셀을 복원했다는 뜻이 아니다.

저수준 파일 검사는 기존 [realtime_h264.cpp](../../src/realtime_h264.cpp)/[realtime_h264.h](../../src/realtime_h264.h) 안에 MKV 구조 분기를 추가하는 방식이다. 별도 scanner 라이브러리나 Python 런타임은 추가하지 않는다. `inspect_direct_h264_file(path, final)`은 `DirectH264Inspection`의 블록 수/조각 수/파일 바이트/완성 범위/완성 여부를 반환한다. 한 H.264 track, no-lacing, AVC 설정, Block의 실제 EOF 경계와 엄격히 증가하는 PTS를 검사하고 완성된 유한 길이 Cluster의 블록만 센다. 최종 검사에서는 확정된 Segment 길이가 EOF와 같고 전체 구조가 완성되어야 한다. 1초/16MiB Cluster 분할은 출력 분할 기준이며 큰 단일 프레임의 절대 메모리 상한은 아니다. 파일 블록 수와 인코더 집계 대조는 payload 디코딩·CRC·프레임 로그 대조·fsync/정전 내구성 보장이 아니다. 기존 MP4 구조 검사는 읽기 호환으로 남긴다. 마감/요약/점검/PNG 경로의 실제 호환 결과는 이번에 확인하지 않았다.

## 설치와 빌드 정의 변경

[setup.ps1](../../setup.ps1)은 OpenCV 4.12.0과 FFmpeg 9.1의 기존 고정 다운로드·무결성 검사를 유지한다. `tools/build.ps1`은 이 setup으로 위임하므로 별도 설치 경로가 없다. Windows 11 x64, VC++ 런타임, VS C++ 빌드 도구, Windows SDK, CMake 준비 정책은 그대로다. 일반 설치에 Python은 필요하지 않고 `-WithTests` 개발 경로에서만 요구한다.

현재 자동 설치에서 go2rtc/WebView2 helper 호출·다운로드·공용 WebView2 Runtime 설치를 제거했다. [루트 CMake](../../CMakeLists.txt)와 [UI CMake](../../src/ui/CMakeLists.txt)에서도 해당 SDK 필수 검사·include/link·실행 폴더 복사를 제외했다. 이 단계에서는 WebRTC 전용 `realtime_preview`, `web_preview_smoke`, `preview_dependencies` 시험 등록을 제외하고 기존 파일을 보존했다. 이후 [16번 정리](16-documentation-and-source-cleanup.md)에서 미사용 소스/helper·전용 시험을 소스 관리 대상에서 제거했다. 설치 fixture도 필수 의존성이 아닌 상태에 맞춰 코드만 수정했으며 실행하지 않았다.

기존에 설치된 프로젝트 SDK, 공용 WebView2 Runtime, 다운로드 캐시, 과거 배포본을 삭제하지 않았다. 당시 남겨 둔 관련 helper/source는 자동 설치에서 호출하지 않았으며 이후16번에서 정리했다. 소스만 전달하고 의존성은 사용자가 `install.cmd`를 실행할 때 준비하는 배포 정책은 유지한다. 이번 작업에서는 `install.cmd`, 빌드 래퍼, 초기화, 앱 또는 시험을 실행하지 않았다.

현재 준비 단계의 누락·FPS·지연 차단 정책은 [15번 변경](15-preflight-loss-advisory.md)을 따른다. native MJPG 직접 저장 worker의 QC 추가 JPEG 디코딩도 제거했으며 `qc_policy=not_measured_native_mjpg_direct`, QC JSON null/CSV 빈칸으로 미측정을 남긴다. 피킹은 미리보기에서 유지하고 raw/기존 세션 QC는 유지한다.

## 확인하지 않은 범위

- 변경된 C++/CMake/설치 스크립트의 실제 구성·컴파일·실행 결과.
- native 미리보기의 최대 15FPS, 저장 write 지연과 분리, 종료 시 스레드 수명.
- AMD AMF 성공/실패와 CPU 대체, 해당 노트북의 4K30 처리율·메모리·장시간 안정성.
- MKV 블록 집계·완전한 EOF 판정·1ms 반올림·이벤트 경계·요약·PNG 내보내기.
- 기존 직접 MP4 및 임시 원본/무손실 세션의 읽기 호환 회귀와 새 환경 자동 설치.

과거 MP4/AMF 표본과 CTest 통과는 해당 시점의 구현에 대한 기록이며 이번 변경의 증거로 재사용하지 않는다. 컨테이너 변경만으로 이전 메모리/잘림 문제가 모두 해결됐다고 선언하지 않는다. 취소된 실제 녹화 복구·재변환도 이번 범위에 포함하지 않는다.
