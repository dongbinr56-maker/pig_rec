# 의존성 설치 스크립트 (Windows PowerShell)
# 관리자 권한으로 실행 필요 시 UAC 프롬프트가 뜹니다.

$ErrorActionPreference = "Stop"

Write-Host "=== Pig Rec 의존성 설치 ===" -ForegroundColor Cyan

# 1. CMake (빌드 도구)
if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
    Write-Host "CMake 설치 중..." -ForegroundColor Yellow
    winget install Kitware.CMake --accept-package-agreements --accept-source-agreements
} else {
    Write-Host "CMake 이미 설치됨" -ForegroundColor Green
}

# 2. OpenCV (카메라 캡처, 비디오 인코딩)
if (-not (Test-Path "C:\opencv")) {
    Write-Host "OpenCV 설치 중 (choco)..." -ForegroundColor Yellow
    choco install opencv -y
} else {
    Write-Host "OpenCV 이미 설치됨" -ForegroundColor Green
}

# 3. FFmpeg (선택: 고품질 인코딩 필요 시)
if (-not (Get-Command ffmpeg -ErrorAction SilentlyContinue)) {
    Write-Host "FFmpeg 설치 중..." -ForegroundColor Yellow
    winget install FFmpeg --accept-package-agreements --accept-source-agreements
} else {
    Write-Host "FFmpeg 이미 설치됨" -ForegroundColor Green
}

# 4. Visual Studio Build Tools (C++ 컴파일러)
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    Write-Host "Visual Studio Build Tools 설치 중..." -ForegroundColor Yellow
    winget install Microsoft.VisualStudio.BuildTools --accept-package-agreements --accept-source-agreements
} else {
    Write-Host "Visual Studio Build Tools 이미 설치됨" -ForegroundColor Green
}

Write-Host "=== 의존성 설치 완료 ===" -ForegroundColor Cyan