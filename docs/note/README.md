# 시간순 작업 노트

순서는 대화와 검증 기록을 기준으로 한다. 초기 요구사항/미리보기/스크롤 제보의 정확한 일시는 기록되어 있지 않다. 그 이후의 날짜는 원본 QA 문서와 결과 파일을 따른다.

| 순서 | 시점 | 내용 |
|---|---|---|
| 01 | 초기, 정확한 일시 미기록 | [목적·사용 순서·요구사항 확정](01-requirements.md) |
| 02 | 초기 구현 이후 ~ 2026-12-05 | [낮은 FPS·스크롤 제보와 전체 QA](02-initial-ui-and-audit.md) |
| 03 | 2026-12-05~06 | [반복 개선·원본 패킷 저장·실장비 검증](03-qa-flywheel.md) |
| 04 | 2026-12-06 | [H.264 RGB 무손실·복원·첫 초기화 시험](04-h264-lossless.md) |
| 05 | 2026-12-06 | [ZIP에서 install.cmd 온라인 설치로 전환](05-online-install.md) |
| 06 | 2026-12-06 | [사용자 직접 설치 시험을 위한 환경 초기화](06-manual-install-reset.md) |
| 07 | 2026-12-06 | [문서·QA 노트·코드 주석 인수인계 정리](07-handover-documentation.md) |
| 08 | 2026-12-06 | [손실 H.264 100Mbps·1시간 폴더·30분 영상·검증 후 원본 정리](08-h264-bitrate-and-hourly-layout.md) |
| 09 | 08번 저장 정책 확정 이후 | [전원 상태·촬영 종료 요약·미리보기 확대·옵션 도움말](09-power-summary-preview-help.md) |
| 10 | 사용자 약 5시간 촬영·변환 지연 제보 이후 | [촬영 중 H.264 직접 저장과 경량 마감](10-realtime-h264.md) |
| 11 | 직접 촬영 누락 제보·정상 중지 후 | [AMF 파일 잘림·미리보기 병렬화·파일 샘플 기준 저장 확인](11-parallel-preview-and-mp4-commit.md) |
| 12 | 녹화 준비 실패 화면 제보 이후 | [처리 여유 안내·실제 수신 판정·실패 상세와 진단 보관](12-preflight-decision-and-diagnostics.md) |
| 13 | 12번 이후, 이후 방향 변경 | [공유 H.264/WebRTC 시도와 철회](13-shared-h264-webrtc.md) |
| 14 | native 미리보기·MKV 직접 저장 요청 이후 | [최신 JPEG 최대15FPS·원해상도 H.264 MKV·설치 의존성 정리](14-native-preview-and-mkv.md) |
| 15 | 프레임 누락으로 녹화 시작을 막지 말라는 요청 이후 | [준비 단계의 누락·처리 성능을 참고 진단으로 변경](15-preflight-loss-advisory.md) |
| 16 | 최신 설명·불필요 내용·GitHub 정리 요청 이후 | [문서·주석과 미사용 소스 정리](16-documentation-and-source-cleanup.md) |

현재 저장/미리보기는 [14번](14-native-preview-and-mkv.md), 준비 판정은 [15번](15-preflight-loss-advisory.md), 최신 문서/소스 정리는 [16번](16-documentation-and-source-cleanup.md)을 따른다. **이 변경들은 미빌드·미실행·미시험이다.** 최신 JPEG native 미리보기 최대15FPS, 원해상도 H.264 MKV100Mbps, AMF/CPU,1시간/30분 정책을 유지한다. 누락·FPS·지연은 참고 진단이며 실제 파일 생성·마감/수동 설정 오류는 차단한다.

과거 노트의 현재/최종/통과는 그 단계의 상태다. MP4·무손실·후처리 정책과 QA 수치를 당시 기록으로 보존하고 현재 제품 계약으로 혼합하지 않는다. 새 MKV의1ms 재생 시각과 원수신µs, native MJPG QC 미측정, 기존 자료 호환은 [구조 설명](architecture.md)에 정리한다.

검사 결과·실패·한계는 [QA 목차](../qa_note/README.md), 현재 미검증 범위는 [최신 QA 상태](../qa_note/12-current-unverified-changes.md)를 읽는다. 문서의 로컬 `build/...` 근거는 Git/소스 전달본에 포함되지 않으며 이번 정리에서 새 검사를 실행하지 않았다.
