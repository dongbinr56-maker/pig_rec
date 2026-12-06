# install.cmd로 설치하고 실행하기

프로젝트 폴더 전체를 Windows 11 x64 노트북에 전달하고 `install.cmd`를 실행합니다. 최초 전달본은 소스·스크립트·문서이며 의존성/DLL/EXE를 동봉하지 않습니다. `install.cmd`만 따로 복사하면 동작하지 않습니다.

**최근 native 미리보기/MKV·준비 판정·미사용 파일 정리는 빌드·설치·실행·시험하지 않았습니다.** 아래는 이후 사용을 위한 절차이며 이번 작업에서 수행한 명령이 아닙니다. 현재 기능은 [README](README.md), 변경과 미검증 범위는 [16번 작업 노트](docs/note/16-documentation-and-source-cleanup.md)를 참고하세요.

## 설치 흐름과 요구 환경

1. Windows 11 x64, Media Foundation, VC++ x64 런타임을 확인합니다.
2. VS 2022 C++ 도구와 완전한 x64 Windows SDK, CMake3.21 이상을 확인합니다. 필요한 공용 도구는 공식 Microsoft 설치 파일의 서명을 확인한 뒤 설치합니다. winget은 필수가 아닙니다.
3. OpenCV4.12.0과 FFmpeg9.1 full shared를 고정 SHA-256·완료 목록으로 검증해 프로젝트 `build/_deps`에 준비합니다. 정상 캐시는 재사용합니다.
4. C++ Release를 빌드하고 필요한 런타임 파일을 `build/Release`에 배치합니다.
5. 작은 합성 영상의 저장·점검·PNG 내보내기와 이전 저장 방식 호환을 진단합니다. 이 단계까지 성공한 경우에만 `ready=true`를 기록하고 앱을 실행합니다.

인터넷 연결과 다운로드·빌드 시간이 필요합니다. 시스템 구성요소는 관리자 승인 또는 재부팅을 요구할 수 있으며 자동 재부팅하지 않습니다. Windows N의 미디어 기능, 제조사 카메라 드라이버, 카메라 권한과 조직 정책은 환경에 따라 추가 조치가 필요합니다. 최초 공용 개발 도구 설치를 포함해 모든 환경이 검증된 것은 아닙니다.

일반 설치·촬영에는 Python이 필요하지 않습니다. `-WithTests` 개발 옵션만 Python3를 요구합니다. 일부 구형 시험 기대값은 최신 동작에 맞춰 갱신해야 하므로 [시험 안내](tests/README.md)를 먼저 확인하세요. 고정 FFmpeg는 새 저장용 libx264/YUV420P와 이전 무손실 호환용 libx264rgb/BGR24를 확인합니다. 실제 AMD AMF 지원은 GPU와 드라이버에 따라 다르며 GPU 드라이버를 임의로 설치하지 않습니다.

현재 미리보기는 최신 JPEG를 별도 스레드에서 최대15FPS로 표시하는 native 방식입니다. go2rtc/WebView2 다운로드·공용 런타임 설치·SDK 링크·런타임 복사는 없으며 관련 미사용 소스/helper도 정리했습니다. 이미 설치된 공용 런타임·SDK 캐시를 자동 삭제하는 변경은 아닙니다.

## 명령과 보고서

`Start-PigRec.cmd`도 같은 설치 흐름으로 연결됩니다. PowerShell 실행 정책은 해당 프로세스에만 적용하며 시스템 정책을 영구 변경하지 않습니다.

```powershell
# 준비·빌드·시작 진단 후 앱 실행
.\install.cmd
# 앱 화면을 열지 않고 준비·빌드·시작 진단
.\install.cmd -NoLaunch
# 의존성 준비까지만: 실행 파일 진단은 하지 않음
.\install.cmd -PrepareOnly -NoLaunch
# 선택적 개발 회귀 시험까지 수행 (Python 3 필요)
.\install.cmd -NoLaunch -WithTests
```

설치 상태는 `%LOCALAPPDATA%/PigRec/environment.json`, 상세 로그는 같은 폴더의 `setup-*.log`입니다. 보고서는 시도한 프로젝트·실패 단계·원인·재부팅 요구를 구분합니다. `-PrepareOnly` 성공은 `dependencies_ready=true`, `ready=false`이며 실행 파일이 준비됐다는 뜻은 아닙니다. 기존 `ready=true`도 당시 설치 시도의 결과로, 이후 변경된 소스나 실제 장시간 촬영의 증거가 아닙니다.

사용자 설정은 `%LOCALAPPDATA%/PigRec/config.ini`입니다. 손상된 SDK/다운로드는 설치기가 고정 목록·해시로 판단해 재준비하며 전역 PATH의 FFmpeg나 과거 QA 복사본을 현재 SDK 대신 자동 사용하지 않습니다. 실패 후에는 로그의 원인을 확인하고, 재부팅이 필요했다면 재부팅한 뒤 같은 런처를 다시 실행합니다.

## 촬영 준비와 기존 자료

현재 정책은 원해상도 H.264100Mbps의 최종 MKV 직접 저장이며 AMD AMF 우선·불가 시 CPU libx264를 사용합니다. 1시간 폴더/30분 파일이고 별도 임시 수집 영상을 쌓거나 종료 후 재인코딩하지 않습니다. 준비 단계의 누락·큐 초과·낮은 FPS·지연·대기열은 참고값이며 시작 차단 조건이 아닙니다. 목표 FPS×기간 개수도 필수가 아닙니다. 실제 파일 생성·마감 실패와 수동 설정 오류는 계속 차단하고 기존 확인창에 관측 누락 수를 표시합니다.

MKV 재생 시각 `file_pts_us`는 원수신 `source_file_pts_us`를 최근접1ms로 반올림하며, 이벤트 포함 여부는 원호스트 수신 시각을 유지합니다. native MJPG 직접 저장의 QC는 추가 JPEG 디코딩을 하지 않아 `qc_policy=not_measured_native_mjpg_direct`, JSON null/CSV 빈칸으로 남깁니다. 피킹은 미리보기에서, raw/기존 세션 QC는 해당 경로에서 유지합니다.

`Archive-PigRec.cmd`는 직접 저장 자료를 점검하거나 이전 임시 원본 세션의 변환을 재개합니다. `Restore-PigRec.cmd`는 빈 폴더로 PNG·메타데이터를 내보냅니다. 이 런처도 환경을 준비할 수 있으므로 의존성이 없는 상태를 유지하려는 동안에는 실행하지 않습니다. 손실 H.264에서 사라진 픽셀은 복원하지 못합니다. 실행 중인 앱/변환/녹화 자료를 임의로 중단하거나 교체하지 마세요.

## 소스 전달과 프로젝트 초기화

개발자가 전달 폴더를 만들 때 사용하는 명령입니다. 자체 소스·스크립트·문서와 `SOURCE-SHA256.json`을 새 `dist/PigRec-Online-Setup-*` 폴더에 내보내며 ZIP·SDK·바이너리·녹화 자료를 포함하지 않습니다.

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\tools\package.ps1
```

프로젝트 전용 설치 결과를 초기화하려면 실행 중인 앱/빌드를 정상 종료한 뒤 `Reset-PigRec-Environment.cmd`를 사용합니다. 지정된 활성 SDK·빌드 캐시를 `.pigrec-reset-backups`로 이동하고 녹화·QA·설정·공용 도구를 보존합니다. 백업은 자동 삭제하지 않습니다. 이번 정리에서는 초기화·패키지 생성·설치·앱 실행을 수행하지 않았습니다.

과거 설치 시험·MP4/AMF 측정은 [QA 이력](docs/qa_note/README.md)에 있습니다. 작은 시작 진단과 과거 통과 수치를 현재 MKV 경로의 컴파일·하드웨어 성능·장시간 저장 검증으로 해석하지 않습니다.
