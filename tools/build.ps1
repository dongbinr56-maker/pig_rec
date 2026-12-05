# 빌드 스크립트
$ErrorActionPreference = "Stop"

Write-Host "=== Pig Rec 빌드 ===" -ForegroundColor Cyan

# 의존성 설치 (첫 실행 시)
if (-not (Test-Path "tools\install_deps.ps1")) {
    Write-Warn "tools\install_deps.ps1 이 없습니다. 먼저 의존성을 설치하세요."
}

# 빌드 디렉토리 생성
if (-not (Test-Path "build")) {
    New-Item -ItemType Directory -Path "build" | Out-Null
}

# CMake 구성
Push-Location "build"
cmake .. -G "Visual Studio 17 2022" -A x64 -DCMAKE_BUILD_TYPE=Release
if ($LASTEXITCODE -ne 0) {
    Write-Error "CMake 구성 실패"
    Pop-Location
    exit 1
}

# 빌드
cmake --build . --config Release
if ($LASTEXITCODE -ne 0) {
    Write-Error "빌드 실패"
    Pop-Location
    exit 1
}

Pop-Location
Write-Host "=== 빌드 완료: build\Release\PigRec.exe ===" -ForegroundColor Green