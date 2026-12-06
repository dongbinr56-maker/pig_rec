# 04. install.cmd 온라인 소스 설치

원본: [QA_INSTALL_CMD.md](archive/QA_INSTALL_CMD.md), [실제 설치 결과 JSON](../../build/qa-install-cmd/online-install-result.json). 아래 결과는 당시 소스와 설치기 버전에 대한 기록이다. 현재 MKV 저장 변경을 설치·실행한 결과는 아니다. 소스 전달 폴더의 설치기는 실행 시 환경을 확인하고 필요한 파일을 내려받는다.

## 시험과 결과

| 검사 | 방법 | 결과 | 후속 조치 |
|---|---|---|---|
| 소스 폴더/런처 | 실제 cmd·WinPS, 한글·공백·`&`, 외부 작업 디렉터리, 종료 코드 검사 | 배포·런처 **17개 통과** | `install.cmd` 한 파일이 아니라 폴더 전체 전달 |
| 환경 검증 | 실행 파일 포함 검사, bootstrap/report 모형, WinPS 5.1 구문 | 환경 **38개**, bootstrap **19개**, 구문 통과 | 합계가 전체 기능 시험 수와 같다는 뜻은 아님 |
| 공식 설치 파일 | VC++/Build Tools 실제 다운로드·Microsoft 서명 확인 | 25,635,768 / 4,474,072바이트, 유효 서명 | 해당 공용 설치 파일을 실제 실행하지 않음 |
| 빈 프로젝트 SDK 첫 시도 | `교수님 노트북 & 설치` 복사본, 격리 프로필, TEMP에서 실행 | OpenCV/FFmpeg 다운로드·빌드 성공; 검사 2건 실패로 종료 1, `ready:false` | 첫 시도 전체 성공으로 기록하지 않기 |
| 수정 후 전체 검사 | 같은 복사본의 SDK 캐시 재사용, `-NoLaunch -WithTests` | **12/12·55.43초**, 종료 0, `ready:true`, 자체 진단 **3/3** | 마지막 기능 회귀 기록. 수정 후 재다운로드는 없었음 |
| 정상 재실행 | `-NoLaunch`, 전후 해시·수정 시각 대조 | 약 **11.02초**, 7개 구성요소 모두 재사용 | 정상 공용 도구 재설치 없음 |
| 의존성만 준비 | `-PrepareOnly -NoLaunch` | 종료 0, `dependencies_ready:true`, `ready:false` | 빌드/시작 진단 완료와 구분 |
| 기존 환경 보존 | 원 프로젝트·사용자 설정·PATH·VS/런타임 전후 대조 | 설정/PATH/공용 버전 유지, 원 프로젝트 활성 SDK/실행 파일 부재 유지 | 공용 도구를 제거한 새 OS 시험은 아님 |

첫 시도는 약 169.36초, 수정 후 전체 검증은 약 66.04초였다. 두 값을 하나의 새 설치 소요 시간으로 합치거나 교수님 노트북에 보장하지 않는다. JSON의 `cold_initial_log`는 최초 실패/다운로드, `first_log`는 수정 후 성공, `repeat_log`는 재실행 기록이다.

## 실제 설치에서 발견한 두 문제

| 검사 | 방법 | 결과 | 후속 조치 |
|---|---|---|---|
| 32비트 CTest의 PowerShell 선택 | 설치된 CMake/CTest PE와 자식 프로세스 확인 | CMake/CTest는 x86 `0x014C`; Sysnative/System32로 64비트 PowerShell 명시 후 통과 | OS/프로세스 아키텍처를 프로그램 이름만으로 추측하지 않기 |
| 깊은 검사 경로 | 같은 한글·공백·`&` 조건의 보고서 경로 비교 | **264자 실패**, **257자 성공**; 검사 기본 자료를 짧은 TEMP로 이동 | 이 두 사례가 보편적인 길이 경계라는 뜻은 아님. 앱 전체 긴 경로 지원은 미구현 |

경로 근거: [비교 JSON](../../build/qa-install-cmd/run-22cab1c3ee104a61ad01a03076d7ca42/path-length-comparison-fcb1455acca34d05b2b0b52a320493d6.json), [경계 재현 JSON](../../build/qa-install-cmd/run-22cab1c3ee104a61ad01a03076d7ca42/path-length-boundary-fcb1455acca34d05b2b0b52a320493d6.json).

## 전달본과 미검증 범위

[검증 당시 전달 결과](../../build/qa-install-cmd/delivery-result.json)는 **67개 파일·527,987바이트**, 외부 의존성/바이너리/압축/녹화 파일 0개, build 폴더 없음이었다. 이는 문서·주석 추가 전 `dist/PigRec-Online-Setup`의 스냅샷 수치이며 현재 소스의 파일 수/해시로 재사용하지 않는다.

새 Windows에서 VS/SDK/VC++가 모두 없는 경로는 모의 검사와 공식 설치 파일 서명 확인까지 수행했다. 실제 공용 도구 설치·제거, 교수님 노트북의 카메라 촬영은 이 시험 범위가 아니다. 검증은 `-NoLaunch`로 진행했다. 이후 사용자 직접 설치를 위해 [활성 환경을 다시 초기화](05-reset.md)했다.
