#requires -Version 5.1
# UTF-8 with BOM: Windows PowerShell 5.1 decodes the file before executing it.
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [System.Text.UTF8Encoding]::UTF8
$OutputEncoding = [Console]::OutputEncoding

function Install-WinGet([string]$Id, [string[]]$Extra = @()) {
    if (-not (Get-Command winget.exe -ErrorAction SilentlyContinue)) {
        throw 'winget을 찾을 수 없습니다. Windows 앱 설치 관리자(App Installer)를 설치한 뒤 다시 실행하세요.'
    }
    Write-Host "설치 중: $Id (필요시 Windows가 관리자 승인을 요청합니다.)"
    & winget.exe install --source winget --exact --id $Id --accept-package-agreements --accept-source-agreements @Extra
    if ($LASTEXITCODE -ne 0) { throw "$Id 설치 실패: $LASTEXITCODE" }
}

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
function Find-VS {
    if (Test-Path -LiteralPath $vswhere) {
        & $vswhere -latest -products '*' -version '[17.0,18.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    }
}
$vs = Find-VS
if (-not $vs) {
    Install-WinGet 'Microsoft.VisualStudio.2022.BuildTools' @('--override', '--wait --passive --norestart --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended')
    $vs = Find-VS
    if (-not $vs) { throw 'Visual Studio Installer에서 VS 2022의 C++ 데스크톱 워크로드와 Windows SDK 설치 상태를 확인하세요.' }
}
$cmake = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
if (-not (Test-Path -LiteralPath $cmake)) {
    $cmake = (Get-Command cmake.exe -ErrorAction SilentlyContinue).Source
    if (-not $cmake) {
        $cmake = "$env:ProgramFiles\CMake\bin\cmake.exe"
        if (-not (Test-Path -LiteralPath $cmake)) { Install-WinGet 'Kitware.CMake' }
        if (-not (Test-Path -LiteralPath $cmake)) { throw 'cmake.exe를 찾을 수 없습니다.' }
    }
}

$build = Join-Path $PSScriptRoot 'build'
$deps = Join-Path $build '_deps\opencv-4.12.0'
$sdk = @($env:OpenCV_DIR, 'C:\opencv\build', 'C:\tools\opencv\build', "$deps\opencv\build") |
    Where-Object { $_ -and (Test-Path -LiteralPath (Join-Path $_ 'OpenCVConfig.cmake')) } | Select-Object -First 1
if (-not $sdk) {
    $null = New-Item -ItemType Directory -Force -Path $deps
    $archive = Join-Path $deps 'opencv-4.12.0-windows.exe'
    $url = 'https://github.com/opencv/opencv/releases/download/4.12.0/opencv-4.12.0-windows.exe'
    $sha256 = 'b753b14d880b9bc8d89d6acd3b665c040baec0211078435432fcae117db707af'
    Write-Host '공식 OpenCV Windows SDK를 내려받아 프로젝트의 build 폴더에 설치합니다.'
    $ProgressPreference = 'SilentlyContinue'
    Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $archive -ErrorAction Stop
    if ((Get-FileHash -Algorithm SHA256 -LiteralPath $archive).Hash -ne $sha256) { throw 'OpenCV SHA-256 불일치: 파일을 실행하지 않았습니다.' }
    $proc = Start-Process -FilePath $archive -ArgumentList ('-y -o"{0}"' -f $deps) -Wait -PassThru
    $sdk = Join-Path $deps 'opencv\build'
    if ($proc.ExitCode -ne 0 -or -not (Test-Path -LiteralPath "$sdk\OpenCVConfig.cmake")) { throw 'OpenCV SDK 압축 해제 실패' }
}

Write-Host "CMake: $cmake`nOpenCV: $sdk"
& $cmake -S $PSScriptRoot -B $build -G 'Visual Studio 17 2022' -A x64 "-DCMAKE_GENERATOR_INSTANCE:PATH=$vs" "-DOpenCV_DIR:PATH=$sdk"
if ($LASTEXITCODE -ne 0) { throw "CMake 구성 실패: $LASTEXITCODE" }
& $cmake --build $build --config Release
if ($LASTEXITCODE -ne 0) { throw "C++ 빌드 실패: $LASTEXITCODE" }
$exe = Join-Path $build 'Release\PigRec.exe'
if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { throw "실행 파일 없음: $exe" }
Write-Host "빌드 완료: $exe"
