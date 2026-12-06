# 테스트 안내와 현재 갱신 범위

이 폴더에는 합성 입력, 모의 카메라·운영체제 API, 임시 녹화 파일을 사용하는 회귀 시험이 있습니다. 시험 등록은 [루트 CMake](../CMakeLists.txt), [카메라 CMake](../src/camera/CMakeLists.txt), [녹화 CMake](../src/recorder/CMakeLists.txt)를 참고하세요. Python은 일부 시험의 실행·산출물 판독 도구이며 제품 사용에 필요한 의존성은 아닙니다.

**현재 변경에 대한 빌드·실행·테스트는 수행하지 않았습니다.** 아래 역할 설명은 소스에 작성된 검사 목적이며 현재 소스의 통과 결과가 아닙니다. 사용자 요청에 따라 이번에는 문서만 작성했습니다.

## 주요 역할

같은 이름의 `.cpp`와 `.py`가 있으면 C++이 시험 입력·산출물을 만들고 Python이 실행 및 독립 판독을 담당하는 경우가 많습니다.

| 파일 묶음 | 주요 검사 목적 |
| --- | --- |
| `camera_options.cpp` | 수동 요청·관측·미확인 값, 네이티브 콜백 큐·입력 변환, 이전 OpenCV API의 계약. 실제 장비 드라이버나 장시간 성능을 보장하는 시험은 아닙니다. |
| `config_roundtrip.cpp`, `preview_timing.cpp` | 한글 경로·소수 FPS·장비별 옵션의 INI 왕복과 구형 설정 전환, 합성 단조 시각을 사용한 미리보기 주기 계산. |
| `recorder_options.*`, `recorder_resilience.*` | 영상·JSONL·CSV의 프레임/시각/옵션/이벤트 대응, 공간 부족과 쓰기 실패, 강제 종료 후 남은 구간, 기존 MJPG MKV의 원문 바이트 보존. |
| `hourly_recording.*`, `h264_hourly_integration.py` | 합성 시간축으로 30분 분할·1시간 폴더·빈 구간·경계 이벤트를 검사합니다. 6시간 시간축을 만들어도 실제 6시간 연속 촬영 시험은 아닙니다. |
| `realtime_h264.*`, `direct_recording.*` | 실시간 인코더 입력/출력 집계, 파일 마감과 진행 중 저장, 시각·색 정보, 실패·취소·재시작, 직접 저장 세션의 파일·이벤트 연결. 현재 일부 기대값은 아래와 같이 이전 MP4 경로에 묶여 있습니다. |
| `direct_recording_compat.*`, `session_summary.*` | 이전 직접 MP4 세션의 점검·재인코딩 없는 처리·PNG 내보내기, 요약의 집계 출처·불완전/손상 상태·구형 세션 호환. |
| `h264_archive.*`, `lossless_archive.*`, `restore_session.*` | 이전 임시 원본 후처리, 손실/무손실 기준 구분, 검증 후 원본 정리, 재개·취소·손상 거부, PNG와 시각·이벤트 메타데이터 보존. 무손실 픽셀 일치 기준은 해당 구형 무손실 계약에만 적용합니다. |
| `ui_workflow.*` | 모의 카메라를 이용한 옵션 복원·잠금, 미리보기, 이벤트, 스크롤·도움말·확대·요약, 전원 알림, 준비 취소·종료 흐름. 실제 카메라를 사용하는 UI 검증을 대신하지 않습니다. |
| `power_status.cpp`, `control_help.cpp` | 주입한 전원 상태/절전 요청과 알림 전이, 표준 옵션 도움말의 누락 및 단위·효과를 단정하지 않는 설명. |
| `preflight_diagnostics.*` | 준비 결과 JSON의 저장, 로그 크기 제한, 문자열 이스케이프, 파일 충돌·저장 실패 처리. 준비 성능을 판정하는 UI 정책 자체와는 별도입니다. |
| `setup-parse.ps1`, `online-delivery.ps1` | 설치 스크립트 구문·인코딩, 소스 전용 내보내기, 가짜 setup을 이용한 런처 인수·경로·종료 코드 전달. |
| `setup-environment.ps1`, `bootstrap-environment.ps1` | 구성요소·해시·보고서 상태·재사용·롤백·설치 종료 코드의 모의 경계. 전달된 제품 실행 파일의 자체 진단을 실행하는 경우도 있으며, 새 Windows 환경의 실제 최초 설치 성공을 대신하지 않습니다. |

## 현재 제품 계약과 어긋난 기대값

현재 제품은 native MJPG 수신 콜백에서 녹화 FIFO와 최신 미리보기 슬롯으로 분기합니다. 미리보기 JPEG 디코딩은 별도 스레드에서 최대 15 FPS로 진행하고, 녹화는 FFmpeg로 원본 해상도의 H.264를 MKV에 직접 저장합니다. 준비 단계의 누락·낮은 FPS·대기열·처리 지연은 참고 수치입니다. 수동 설정 미확인, 기록할 입력 부재, 쓰기·마감 실패 등의 오류는 계속 시작을 막습니다.

| 대상 | 남아 있는 이전 기대값 | 필요한 정리 |
| --- | --- | --- |
| [ui_workflow.cpp](ui_workflow.cpp), [ui_workflow.py](ui_workflow.py) | `.mp4` 존재와 `.mkv` 부재, 요약의 `.mp4` 문자열, MP4만 재디코딩하는 탐색. | 새 직접 MKV 산출물 검사로 갱신하고 구형 MP4 호환 검사와 구분해야 합니다. |
| [ui_workflow.cpp](ui_workflow.cpp) | 미리보기 실측 `preview >= 20`을 요구합니다. | 최대 15 FPS 정책에 맞는 상한·표시 동작 검사로 바꿔야 합니다. 실제 장비 성능의 하한을 임의로 보장해서는 안 됩니다. |
| [ui_workflow.cpp](ui_workflow.cpp), [ui_workflow.py](ui_workflow.py) | `preflight-drop`, `preflight-slow`, `preflight-backlog`에서 준비 실패·차단을 기대합니다. `decision_basis`도 `paced_full_pipeline`을 요구합니다. | 참고 수치가 보존되며 이 사유만으로 시작을 차단하지 않는지 확인해야 합니다. 현재 기준은 `file_finalization_and_manual_settings`입니다. 수동 상태·파일 오류 차단 검사는 유지해야 합니다. |
| [ui_workflow.cpp](ui_workflow.cpp), [ui_workflow.py](ui_workflow.py) | `처리 여유 적음` 문구, 준비 누락 0, 종료 전 파일 프레임 존재 및 큐·지연 한계 이내를 이전 정책으로 기대합니다. | 현재 안내 문구와 참고 정책에 맞춰 검사 의미를 구분해야 합니다. 파일 마감 후 집계 일치까지 참고값으로 바꾸는 것은 아닙니다. |
| [direct_recording.cpp](direct_recording.cpp), [direct_recording.py](direct_recording.py), [h264_hourly_integration.py](h264_hourly_integration.py) | 직접 저장 파일명이 MP4이고 MKV가 전혀 없어야 한다고 가정합니다. | MKV 직접 저장과 폴더·분할·이벤트·집계 계약을 함께 검사하도록 갱신해야 합니다. |
| [realtime_h264.cpp](realtime_h264.cpp), [realtime_h264.py](realtime_h264.py) | MP4 `moov`/`moof`, `inspect_fragmented_mp4`, MP4 조각·손상 오류를 새 인코더 출력에도 사용합니다. | MKV 구조·완성 프레임·진행 중 파일 증가 검사를 추가하고, 이전 MP4 판독기용 손상 회귀는 별도로 유지해야 합니다. 확장자만 일괄 변경해서는 해결되지 않습니다. |
| [ui_workflow.cpp](ui_workflow.cpp), [camera_options.cpp](camera_options.cpp) | UI 모형의 `set_mjpg_preview_sink`는 `false`를 반환하는 호환 구현입니다. | 모의 UI 통과를 새 native 콜백 분기의 검증으로 간주할 수 없습니다. 실제 소유 JPEG 공유·최신 슬롯·세대 전환·종료 수명의 회귀와 사용자 장비 확인이 필요합니다. |

원본 테스트 기대값은 이번 문서 작업에서 변경하지 않았습니다. 먼저 새 제품 경로의 기대값을 갱신한 뒤, 사용자가 실행을 허용하는 시점에 별도 출력 폴더에서 빌드·회귀 시험·실제 장비 확인이 필요합니다. 일부 시험은 FFmpeg, 모의 UI, 제품 자체 진단을 실행하므로 단순 문서 검사와는 다릅니다. 과거 통과 기록을 현재 MKV/15 FPS/참고 정책의 통과 결과로 인용하지 마세요.

## 구형 시험을 남겨 둔 이유

기존 MP4, MJPG MKV, 임시 원본 후처리, `H264_LOSSLESS` 세션은 여전히 점검·요약·내보내기 호환 대상입니다. [direct_recording_compat.*](direct_recording_compat.cpp), [session_summary.*](session_summary.cpp), 보관·복원 시험의 구형 입력은 이 자료를 잘못 해석하거나 손상시키는 회귀를 찾는 데 필요합니다. 새 녹화 형식이 MKV라는 이유만으로 모두 삭제하거나 모든 MP4 기대값을 MKV로 치환하지 않았습니다.
