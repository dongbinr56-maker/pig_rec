# 08. 전원·촬영 종료 요약·미리보기 확대·도움말 QA

상태: **수정 후 전체 CTest 18/18 통과, 86.54초**, 마지막 문구·표시 수정의 **영향 회귀 2/2 통과, 53.74초**. [09번 작업 노트](../note/09-power-summary-preview-help.md)의 구현을 대상으로 한다. 요약 창의 내부 표식 숨김과 불완전한 누락 집계 문구를 수정한 뒤 `ui_workflow`·`session_summary`를 다시 확인했다. 실제 `install.cmd -NoLaunch`도 성공하여 루트 실행 파일을 갱신했고 환경 보고서 `ready=true`, 시작 진단 `ok=true`를 확인했다. 최신 소스 전달 결과는 [최종 결과 JSON](../../build/qa-operator/result.json)의 `source_delivery`와 [내보내기 로그](../../build/qa-operator/package.log)에 남긴다. 합성/주입 시험을 교수님 노트북의 실장비 검증으로 해석하지 않는다.

## 검사와 후속 조치

| 검사 | 결과 | 근거와 범위 |
|---|---|---|
| 전원 모듈 Release x64 빌드 | 통과 | MSVC 19.44.35228.0, `/W4 /WX /permissive- /utf-8` |
| 전원 상태·알림·절전 요청 주입 시험 | **55개 통과** | [결과 JSON](../../build/qa-power-status/result.json), [시험 소스](../../tests/power_status.cpp) |
| 설치 초기화 허용 목록 fixture | **42개 검사 통과** | [격리 fixture 로그](../../build/qa-power-status/setup-fixtures.log). 실제 프로젝트 초기화·설치·제품 실행 없음 |
| 첫 통합 CTest | **17/18 통과, 55.41초** | [첫 통합 로그](../../build/qa-operator/ctest.log). UI 도움말 창 닫기 fixture의 stage 40 시간 초과 |
| 수정 후 전체 CTest | **18/18 통과, 86.54초** | [두 번째 통합 로그](../../build/qa-operator/ctest-round2.log), [빌드 로그](../../build/qa-operator/build-round2.log) |
| UI 6개 시나리오 | 통과, **52.37초** | 같은 전체 CTest의 `ui_workflow`; 별도 실장비 촬영 아님 |
| 이미지 검토 | 통합 담당자 확인 | [두 번째 UI 이미지 자료](../../build/qa-operator/ui-evidence-round2): 기본·1060×720 최소 창·확대 녹화·도움말·전원·요약 |
| 마지막 문구/표시 변경의 영향 회귀 | **2/2 통과, 53.74초** | [최종 영향 회귀 로그](../../build/qa-operator/ctest-final.log): `ui_workflow` 52.31초, `session_summary` 1.43초 |
| 최종 정적 확인 | 통과 | 통합 담당자의 `git diff --check` 및 fixture Python AST 검사. CRLF 안내 외 오류 없음 |
| 루트 install.cmd -NoLaunch | **성공** | [설치 로그](../../build/qa-operator/install.log), [환경 보고서](../../build/qa-operator/environment.json) `ready=true`, [시작 진단](../../build/qa-operator/self-test.json) `ok=true` |
| 소스 전용 전달 자료 | 결과 파일에 기록 | [내보내기 로그](../../build/qa-operator/package.log), [최종 결과 JSON](../../build/qa-operator/result.json). SDK/EXE/DLL 동봉 없이 전달 |

독립 빌드의 첫 시도는 시험 코드의 unsigned optional 값과 signed 기대값 비교로 `/WX`에 실패했다. 기대값의 부호를 맞춘 뒤 재빌드하여 통과했다. 전원 정책을 완화해 통과시킨 것은 아니다. 실제 `GetSystemPowerStatus`나 `SetThreadExecutionState`는 호출하지 않고 함수와 스레드 ID를 주입했다. 루트 Release와 실행 중인 사용자 앱은 이 독립 시험에서 변경하지 않았다.

55개 시험은 배터리 없음/불명/조회 실패, 0%와 유효 범위, 알려진 AC 연결 분리와 관측 공백, 최초 배터리 상태에서 잘못된 분리 알림 방지, 20% 경고/25% 재준비, 조회 오류 반복 억제와 회복, 남은 시간 변화로 로그가 과도하게 늘지 않는 조건을 포함한다. 절전 방지는 같은 스레드 요청·해제, 반복 호출, 다른 스레드 거부, API 실패·재시도·소멸 시 해제, 콜백 예외를 확인했다.

설치 fixture는 Windows PowerShell 5.1에서 별도 TEMP 프로젝트를 만들었다. 새 `power_status_test`, `control_help_test`, `session_summary_test`의 실행 파일과 `.dir`, `pigrec_ui_support.lib`와 `.dir`가 활성 빌드에서 백업 이동되는지 확인했다. `build/qa-*` 아래 같은 이름의 EXE/LIB, 녹화·패키지·소스는 그대로 남아야 한다. 계획과 실제 백업 manifest의 목록 일치, 재실행, 동시 설치 잠금과 이동 실패 롤백도 기존 검사에 포함된다. 이 명령은 시험용 가짜 PE 파일만 사용하고 실제 프로젝트를 초기화하지 않았다.

전원 코드의 별도 읽기 전용 교차 검토에서도 255/배터리 없음 구분, 최초 Offline 처리, 관측 공백, 20/25 정책, 동일 스레드 요청과 실패 시 상태 보존을 대조했으며 추가 수정 필요 결함을 찾지 못했다. 코드 검토는 실장비 전원 시험을 대신하지 않는다.

## 첫 실패의 수정과 통합 확인

첫 UI 시험은 도움말 내용이 표시되었지만 시험 코드가 보낸 합성 `IDOK` 닫기 명령이 처리되지 않아 stage 40에서 기다리다 실패했다. [UI fixture](../../tests/ui_workflow.cpp)의 닫기 절차에 횟수를 제한한 `WM_CLOSE` 대체 경로를 추가하고 다시 검사했다. 제품 도움말의 내용을 제거하거나 시험 조건을 생략해 통과시키지 않았다. 첫 실패 로그를 유지하고 두 번째 실행을 별도 파일에 기록했다.

격리 빌드 `build/qa-operator/build`의 두 번째 전체 CTest는 18개가 모두 통과했다. `power_status` 0.01초, 표준 수동 옵션 17개의 설명 범위를 확인하는 `control_help` 0.02초, `session_summary` 1.59초, `ui_workflow` 52.37초를 포함한다. UI는 모의 전원 상태와 카메라를 사용하며, 기본·최소 크기·확대 녹화 화면, 도움말, 전원 알림·이력, 요약 열기/다시 열기를 검증했다. 통합 담당자는 저장된 이미지를 직접 확인했다.

[종료 요약 회귀](../../tests/session_summary.py)는 정상·취소·실패 후처리, 불완전한 블랙박스와 유효한 앞부분의 집계, 원본/최종 파일 연결, 동명 사용자 파일 보존을 검사한다. 추가 경계 조건은 `event` 필드 없는 JSON 행, 정상 종료 뒤 추가 행, 시작 문서와 블랙박스의 목표 비트레이트 불일치, 0바이트 최종 영상, 선언된 파일 크기 불일치, 선언된 디코딩 기준 해시 파일 또는 프레임 로그 누락, 알 수 없는 manifest 버전이다. 이런 문서/존재/크기 검사는 요약 모듈이 영상을 새로 디코딩·해시 검증한다는 뜻은 아니다.

전체 통과 뒤 읽기 편의를 위해 요약 창의 내부 소유 표식을 숨기고, 해석 불가 누락 기록이 있는 경우 일부 집계라는 문구를 보완했다. 이 두 변경은 기존 18/18 결과에 소급 포함하지 않고 영향 회귀를 별도로 실행하여 **2/2·53.74초 통과**했다. 통합 담당자는 [최종 기본 시나리오의 요약 이미지](../../build/qa-operator/ui-evidence-final/baseline/ui-summary.png)에서 내부 표식이 보이지 않는 것도 확인했다. 루트 `install.cmd -NoLaunch`의 종료 코드 0과 새 `build/Release/PigRec.exe`, 시작 진단의 H.264 3프레임 검증·PNG 내보내기·원본 정리 및 구형 무손실 3프레임 호환을 확인했다. 실제 카메라나 메인 화면은 실행하지 않았다. 소스 전용 전달 폴더는 내보내기 로그와 최종 결과 JSON으로 추적한다.

## 남은 현장 범위

실제 AC 분리/재연결, 배터리 잔량 변화, Windows 전원 상태 조회 실패, 수동 절전·덮개 닫기·배터리 소진은 이 주입 시험으로 검증하지 않았다. 절전 방지 요청 성공은 그러한 동작까지 차단한다는 보장이 아니다. 작업 스레드가 드라이버 호출에 오래 머무르면 약 1초 전원 관측도 지연될 수 있다.

종료 요약은 기존 로그와 파일 상태의 집계이며 새 영상 디코딩·해시 검증을 수행하지 않는다. 장비가 보고하지 않은 내부 프레임 누락은 판별하지 못한다. 실제 장시간 촬영·전원 차단·정전 후 보존은 이전 QA의 현장 검증 과제로 남는다. 이 문서가 링크하는 `build/` 근거는 로컬 자료이며 소스 전용 전달 폴더에 포함하지 않는다.
