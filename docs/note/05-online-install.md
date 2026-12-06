# 05. install.cmd 온라인 설치 방식

> 이력 문서: 구현·수치·검증은 이 단계 당시 기준이다. 현재 계약과 미검증 상태는 [구조 설명](architecture.md), [최신 정리](16-documentation-and-source-cleanup.md)를 따른다.

시점: 2026-12-06. 사용자가 SDK/DLL을 포함한 압축 배포 대신 처음에는 소스만 전달하고 설치기가 환경을 준비하는 방식을 선택했다.

## 변경 사항

`install.cmd`를 공통 진입점으로 만들었다. 네이티브 64비트 Windows PowerShell을 선택하고 `setup.ps1`의 종료 코드를 전달한다. 기존 `Start-PigRec.cmd`는 같은 흐름의 호환 런처다.

설치기는 Windows 11 x64/미디어 기능, VC++ 런타임, VS 2022 C++ 도구, 같은 버전의 완전한 x64 Windows SDK, CMake 3.21 이상을 검사한다. 누락된 공용 도구는 Microsoft 공식 설치 파일의 서명을 확인해 설치한다. winget을 필수로 두지 않으며 재부팅 필요 상태를 준비 완료로 표시하지 않는다.

OpenCV 4.12.0/FFmpeg 9.1은 고정 해시로 다운로드하고 프로젝트 `build/_deps`에 준비한다. 정상 캐시는 재사용한다. 소스 폴더의 매니페스트와 출력 바이너리를 검증하고 Release 빌드 및 무손실 저장·복원 진단을 통과해야 `ready:true`다. 이 변경 후 `-PrepareOnly`는 `dependencies_ready:true`, `ready:false`를 기록한다.

`tools/package.ps1`의 기본 출력은 ZIP이 아닌 소스·스크립트 전용 폴더로 바뀌었다. 당시 전달본 `dist/PigRec-Online-Setup`은 67개 파일/527,987바이트였으며 SDK·바이너리·녹화 자료가 없었다. `install.cmd`만 떼어 전달하지 않고 프로젝트 폴더 전체를 전달한다.

## 설치 중 발견한 문제와 수정

한글·공백·& 경로의 깨끗한 복사본에서 실제 다운로드/빌드는 성공했지만 검사 2개가 실패했다. 설치된 CMake/CTest가 32비트여서 PowerShell 검사도 32비트로 실행된 문제, 깊은 진단 폴더의 보고서 경로가 264자가 된 문제였다.

CTest와 하위 검사에 64비트 PowerShell 경로를 명시했고 테스트 자료를 짧은 TEMP 경로로 옮겼다. 실패 진단을 보존하고 원인을 출력하도록 보강했다. 다시 실행하여 12/12 검사, 3프레임 무손실 자체 진단, 캐시 재사용과 보고서 상태를 확인했다. 프로그램 전체의 긴 경로 지원을 구현한 것은 아니다.

처음부터 시스템 공용 도구가 없는 Windows VM을 실제 설치한 시험은 수행하지 않았다. 해당 분기는 모의 검사 및 공식 설치 파일 다운로드/서명 확인 범위다.

[QA 결과와 근거](../qa_note/04-online-installer.md), [당시 상세 보고서](../qa_note/archive/QA_INSTALL_CMD.md), [사용 안내](../../INSTALL_GUIDE.md).
