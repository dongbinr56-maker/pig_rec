# 13. 공유 H.264/WebRTC 시도와 철회

> 이력 문서다. 현재 구조는 [14번 native 미리보기·MKV](14-native-preview-and-mkv.md), 최신 준비 정책은 [15번](15-preflight-loss-advisory.md)을 따른다.

사용자는 저장과 미리보기의 병렬 처리를 위해 H.264 한 번 인코딩한 출력을 MP4와 비동기 RTSP로 나누고, go2rtc→WebRTC→앱 내부 WebView2로 표시하는 구조를 요청했다. 녹화 전에는 영상 파일 없이 대기 인코더를 쓰고, 녹화 중에는 저장 인코더의 출력 패킷을 분기하는 코드와 설치/CMake 연결을 작성했다.

go2rtc1.10.0과 WebView2 C++ SDK1.0.4370.26의 고정 다운로드·무결성 확인, 기존 Evergreen Runtime 재사용/누락 시 Microsoft 서명 설치 경로를 추가한 단계였다. 실제 영상·프레임 시간은 브라우저 재생 시각과 구분했다.

이후 사용자가 모든 시험·검증·앱 조작의 중단을 요청했다. viewer URL의 `/index.html`→`/` 보완은 빌드·실행하지 않았으며, RTSP가 영구 무수신일 때 EOF 마감 지연이 누적될 가능성도 미해결·미검증으로 남았다. 이 구조가 실제 미리보기/장시간 저장에서 검증 완료됐다고 기록하지 않는다.

사용자의 다음 지시에 따라 최신 JPEG native 미리보기와 H.264 MKV 직접 저장으로 방향을 바꿨다. 14번에서 WebRTC 필수 설치·링크·복사·시험 등록을 제외했고, [16번 정리](16-documentation-and-source-cleanup.md)에서 사용하지 않는 `web_preview`/`go2rtc_relay` 소스, 전용 시험과 dependency helper를 소스 관리 대상에서 제거했다. 이미 설치된 공용 런타임·프로젝트 다운로드 캐시·사용자 녹화 자료를 삭제한 작업은 아니다.
