# 온라인 자동 설치 방식 전환 QA

> 과거 검증 상세 기록입니다. 본문의 현재·최종·최신 표현과 수치는 작성 당시 버전에 해당합니다. 새 MKV 저장/스레드 변경의 검증 결과가 아닙니다. [현재 미검증 변경](../12-current-unverified-changes.md)을 먼저 확인하세요. 코드 표기의 build/·dist/ 경로는 프로젝트 루트 기준입니다.

2026-12-06 · Windows 11 x64

## 변경한 실행 방식

`install.cmd`가 공통 진입점이다. 64비트 Windows PowerShell을 선택하여 `setup.ps1`을 실행하고 실제 종료 코드를 전달한다. 기존 `Start-PigRec.cmd`도 이 경로로 연결된다. 처음 전달하는 소스 폴더에는 외부 SDK·DLL·설치 프로그램을 포함하지 않는다.

필수 공용 도구는 설치 상태를 확인하고, 필요한 경우 Microsoft 서명을 확인한 공식 설치 파일로 준비한다. OpenCV 4.12.0과 FFmpeg 9.1은 고정 해시로 다운로드·검증하고 프로젝트의 `build/_deps`에 설치한다. 빌드와 무손실 저장·복원 진단을 통과해야 실행 준비 완료로 기록한다.

`tools/package.ps1`은 자체 소스·스크립트만 새 폴더에 복사한다. ZIP을 생성하지 않는다. build, 녹화 자료, 과거 배포본, 초기화 백업, 개인 설정, 실행 파일 및 라이브러리는 내보내지 않는다. `SOURCE-SHA256.json`은 전달한 소스 파일의 무결성 확인용이다.

## 검증 범위

런처·소스 폴더 내보내기 시험은 실제 cmd.exe/Windows PowerShell로 실행한다. 파일 경로에 한글·공백·& 문자가 있어도 인자를 전달하고 종료 코드를 유지하는지, 의존성이나 개인 파일이 포함되지 않는지 검사한다. 설치기 회귀 시험은 재부팅 필요·취소·실패·불완전 SDK·서명·보고서 상태를 확인한다.

실제 온라인 설치는 별도의 깨끗한 소스 복사본에서 시험하며 원래 프로젝트와 시스템 공용 도구는 보존한다. 이 PC에 이미 있는 VS/런타임을 제거하지 않는다. 따라서 신규 Windows에서 모든 시스템 도구를 처음 설치하는 경로는 별도 VM 검증 대상이다.

## 설치기·배포 회귀 검사

- 빌드된 실행 파일까지 포함한 환경 검사 38개, 새 bootstrap/report 검사 19개, 소스 배포·런처 검사 17개 통과.
- Windows PowerShell 5.1 구문 검사 통과.
- 설치되지 않은 공용 도구를 가정한 fixture에서 winget 없이 공식 bootstrapper 경로로 진입하고 정상 도구는 재설치하지 않는지 확인.
- 불완전 SDK, 오래된 CMake, 잘못된 Microsoft 서명, 손상된 소스, 설치 실패, 재부팅 필요 상태를 검사. 실패 후 이전 `ready:true`가 남지 않고 `-PrepareOnly`는 `dependencies_ready:true`, `ready:false`를 기록함을 확인.
- 공식 VC++ 런타임 설치 파일 25,635,768바이트, Build Tools bootstrapper 4,474,072바이트를 실제 다운로드하여 Microsoft Corporation의 유효한 서명을 확인. 설치 파일 자체는 실행하지 않음.
- 독립적인 읽기 전용 검토에서 설치 동작과 사용자 안내의 추가적인 중대 불일치 없음.

## 실제 설치 중 발견한 문제와 수정

첫 소스 복사본에서 OpenCV·FFmpeg 다운로드, Release 빌드, 회귀 검사 10개는 성공했으나 설치 환경 검사 2개가 실패했다. 설치 보고서는 `ready:false`, `status:failed`, `phase:build_tests`로 기록되었다.

1. 설치된 VS의 CMake와 CTest는 PE machine `0x014C`인 32비트 실행 파일이었다. 이름만으로 PowerShell을 호출하면 32비트 PowerShell이 선택되어 x64 플랫폼 검사에 실패했다. CTest와 하위 검사 프로세스가 Sysnative/System32의 64비트 PowerShell을 명시적으로 선택하도록 수정했다.
2. 중첩된 소스 폴더 아래 검사 자료를 다시 만들면서 복구 보고서 경로가 264자가 되었다. 실제 오류는 `Could not write separate recovery report`였고, 같은 한글·공백·& 경로에서 257자로 줄이면 프레임 3개 저장·복원 진단이 통과했다. 환경 검사의 기본 자료 위치를 짧은 TEMP 경로로 옮기고, 실패한 진단 파일을 보존하며 stderr 원인을 출력하도록 수정했다.

이 변경은 설치 검사의 경로 문제를 해결한다. 프로그램 전체에 Windows 긴 경로 지원을 추가한 것은 아니므로 사용자가 선택한 매우 깊은 녹화 경로까지 검증한 것으로 해석하지 않는다. 원인 재현 결과는 `build/qa-install-cmd/run-22cab1c3ee104a61ad01a03076d7ca42/path-length-comparison-fcb1455acca34d05b2b0b52a320493d6.json`과 같은 폴더의 `path-length-boundary-fcb1455acca34d05b2b0b52a320493d6.json`에 보존했다.

## 최종 결과

`교수님 노트북 & 설치`라는 별도 소스 폴더와 격리된 사용자 환경에서 실제 `install.cmd`를 실행했다. 실행 당시 작업 디렉터리는 프로젝트 밖의 시스템 TEMP였다.

| 검사 | 결과 |
|---|---|
| 처음 SDK가 없는 소스 폴더 | OpenCV·FFmpeg 실제 온라인 다운로드·해시 검증·Release 빌드 성공. 이후 발견한 검사 문제 2건은 위 수정으로 해결 |
| 수정 후 `install.cmd -NoLaunch -WithTests` | 종료 코드 0, `ready:true`; 전체 12/12 통과, CTest 55.43초 |
| 시작 진단 | 3프레임 디코딩 및 H.264 무손실 복원 검증 통과 |
| 다시 `install.cmd -NoLaunch` | 종료 코드 0, 약 11.02초; 7개 환경 구성요소 모두 재사용 |
| 다운로드/SDK 캐시 | 재실행 전후 아카이브·무결성 목록의 SHA-256과 수정 시각 동일; 수정 후 재다운로드 없음 |
| `-PrepareOnly -NoLaunch` | 종료 코드 0, `dependencies_ready:true`, `ready:false` |
| 원래 프로젝트 | 활성 OpenCV/FFmpeg SDK, CMakeCache, Release 실행 파일이 없는 초기화 상태 유지 |
| 사용자·공용 환경 | 사용자 config.ini, 시스템/사용자 PATH, VC++ 런타임 버전, VS 버전 유지 |

초기 다운로드·빌드·실패 검사를 포함한 첫 시도는 약 169.36초, 수정 후 캐시를 재사용한 전체 검증은 약 66.04초였다. 이 수치는 해당 PC의 측정값이며 교수님 노트북의 설치 시간을 보장하지 않는다. 공용 VS/런타임을 제거한 새 OS에서의 전체 설치는 실제 검증하지 않았으며, 해당 분기는 모의 검사와 실제 공식 설치 파일 서명 확인까지 검증했다.

결과 근거는 [online-install-result.json](../../../build/qa-install-cmd/online-install-result.json), 최초 실패·다운로드 기록은 같은 파일의 `cold_initial_log`, 최종 성공 기록은 `first_log`, 재실행 기록은 `repeat_log`에 있다. 설치 검증은 `-NoLaunch`로 수행했다. 카메라 하드웨어 및 교수님 노트북에서의 실촬영은 이번 검증 범위에 포함하지 않았다.

## 최종 전달 폴더

[dist/PigRec-Online-Setup](../../../dist/PigRec-Online-Setup) 전체를 복사하고 내부 `install.cmd`를 실행한다. 최종 폴더는 설치를 실행하지 않은 원본 상태로 보존했다.

- 파일 67개, 527,987바이트(약 0.5MB).
- 외부 의존성, 실행 파일, DLL, 라이브러리, 압축 파일, 녹화 자료 0개. build 폴더 없음.
- 모든 파일이 현재 프로젝트 소스와 일치하고 `SOURCE-SHA256.json` 검증 통과.
- 소스 목록 해시: `5DA694B771F353297CDD6E16AB3A5A3831B99085D12FB78699C3622E48C79A79`.
- 근거: [delivery-result.json](../../../build/qa-install-cmd/delivery-result.json).

기존 ZIP 배포본·백업·녹화 자료는 보존했으며 새 기본 배포 방식은 위 소스 전용 폴더이다.
