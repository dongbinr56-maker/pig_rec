# 인수인계: install.cmd가 호출하는 환경 준비의 단일 진입점이다. 이 파일을 읽는 것과 실행하는 것은 다르다.
# 흐름: 소스 무결성/OS → 시스템 도구 → 프로젝트 SDK → 빌드/선택 테스트 → H264/구형 무손실 호환 진단 → 앱 실행.
# NoLaunch는 마지막 앱 화면 실행만 막는다. PrepareOnly도 필요한 다운로드/설치를 수행할 수 있다.
# WithTests는 개발용 회귀 검사를 추가하므로 Python이 필요하다. 일반 설치는 이 스위치를 사용하지 않는다.
# 호환되는 시스템 도구는 재사용하고, OpenCV/FFmpeg는 현재 프로젝트 build/_deps에만 준비한다.
# 한글 실행 문자열 때문에 기존 UTF-8 BOM을 유지해야 한다. 환경 보고서와 설정 파일을 혼동하지 않는다.
#requires -Version 5.1
# UTF-8 with BOM: Windows PowerShell 5.1 decodes the file before executing it.
param([switch]$NoLaunch, [switch]$PrepareOnly, [switch]$WithTests)
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [System.Text.UTF8Encoding]::UTF8
$OutputEncoding = [Console]::OutputEncoding
. (Join-Path $PSScriptRoot 'tools\environment.ps1')
. (Join-Path $PSScriptRoot 'tools\ffmpeg.ps1')
. (Join-Path $PSScriptRoot 'tools\bootstrap.ps1')
# 동일 프로젝트의 설치/초기화가 동시에 캐시를 바꾸지 않도록 잠근다. finally에서 반드시 해제한다.
$setupLock = Enter-ProjectEnvironmentLock $PSScriptRoot
try {
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$stateDir = Join-Path $env:LOCALAPPDATA 'PigRec'
$null = New-Item -ItemType Directory -Force -Path $stateDir
# 시도마다 별도 보고서를 만들고 최신 environment.json도 갱신한다. 이전 성공의 ready=true를 새 시도에 재사용하지 않는다.
$attemptId = [guid]::NewGuid().ToString('N')
$logPath = Join-Path $stateDir ('setup-' + (Get-Date -Format 'yyyyMMdd-HHmmss') + '-' + $attemptId.Substring(0,8) + '.log')
$report = [ordered]@{schema_version=2;attempt_id=$attemptId;project=$PSScriptRoot;checked_utc=[DateTime]::UtcNow.ToString('o');ready=$false;dependencies_ready=$false;status='running';phase='integrity';stage=1;components=@();missing_at_start=@();reboot_required=$false;error=$null;log=$logPath}
Write-SetupReport $report $stateDir
Start-Transcript -Path $logPath | Out-Null

try {
Set-SetupStage $report $stateDir 1 'integrity_platform' '배포 파일과 Windows 환경 확인'
# 소스 프로젝트와 과거 실행 파일 배포본의 호환 분기다. 현재 배포의 기본 형태는 소스 전용 폴더이다.
$sourceProject = (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'CMakeLists.txt')) -and (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'src\main.cpp'))
# 내보낸 소스는 SOURCE-SHA256.json 전체를 확인한다. 매니페스트가 없는 개발 작업 폴더는 직접 편집할 수 있다.
$sourceManifest = Join-Path $PSScriptRoot 'SOURCE-SHA256.json'
if ($sourceProject -and (Test-Path -LiteralPath $sourceManifest)) {
    Assert-HashManifest $PSScriptRoot $sourceManifest @('CMakeLists.txt','src\main.cpp','install.cmd','setup.ps1','tools\environment.ps1','tools\ffmpeg.ps1','tools\bootstrap.ps1')
}
if (-not $sourceProject) {
    $required = @('PigRec.exe','opencv_world4120.dll','opencv_videoio_ffmpeg4120_64.dll','setup.ps1','Archive-PigRec.cmd','Restore-PigRec.cmd','tools\session.ps1','tools\environment.ps1','tools\ffmpeg.ps1','runtime\vc_redist.x64.exe') + @(Get-FfmpegRuntimeFiles)
    Assert-HashManifest $PSScriptRoot (Join-Path $PSScriptRoot 'SHA256.json') $required
    foreach ($name in @('PigRec.exe','opencv_world4120.dll','opencv_videoio_ffmpeg4120_64.dll')) { Assert-X64PE (Join-Path $PSScriptRoot $name) }
    Assert-FfmpegRuntime $PSScriptRoot
}
$os = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
if ([int]$os.CurrentBuildNumber -lt 22000) { throw 'Windows 11 이상이 필요합니다.' }
if (-not [Environment]::Is64BitOperatingSystem -or -not [Environment]::Is64BitProcess -or $env:PROCESSOR_ARCHITECTURE -eq 'ARM64' -or $env:PROCESSOR_ARCHITEW6432 -eq 'ARM64') { throw '이 패키지는 Windows 11 x64 및 64비트 PowerShell용입니다.' }
Write-Host "[확인] Windows build $($os.CurrentBuildNumber), x64"
$report.windows_build = $os.CurrentBuildNumber
$report.architecture = 'x64'
Set-SetupStage $report $stateDir 2 'windows_runtime' 'Windows 미디어 기능 및 C++ 런타임 확인'
# Windows N의 미디어 기능은 관리자 권한/재시작이 필요할 수 있다. 설치 중 재시작 요구를 성공으로 숨기지 않는다.
$missingMedia = @(Get-MissingMediaFiles ([Environment]::SystemDirectory))
if ($missingMedia.Count) {
    $principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
    if ($os.EditionID -notmatch 'N$' -or -not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw ('필수 Windows Media Foundation 구성요소가 없습니다: ' + ($missingMedia -join ', ') + '. Windows N은 설정 > 앱 > 선택적 기능에서 Media Feature Pack을 설치하고 재시작하세요. 관리자 PowerShell에서 런처를 실행하면 지원되는 N 에디션의 설치를 시도합니다. 일반 Windows는 Windows 구성요소 복구가 필요합니다.')
    }
    if (-not (Get-Command Get-WindowsCapability -ErrorAction SilentlyContinue) -or -not (Get-Command Add-WindowsCapability -ErrorAction SilentlyContinue)) { throw 'Windows 선택적 기능 관리 도구를 사용할 수 없습니다. 설정 > 앱 > 선택적 기능에서 Media Feature Pack 설치 후 재시작하세요.' }
    $capability = Get-WindowsCapability -Online -Name 'Media.MediaFeaturePack*' | Select-Object -First 1
    if (-not $capability) { throw 'Media Feature Pack을 자동으로 찾지 못했습니다. Windows 선택적 기능에서 설치 후 재시작하세요.' }
    $result = Add-WindowsCapability -Online -Name $capability.Name
    if ($result.RestartNeeded) { Assert-InstallerExit 3010 'Media Feature Pack' }
    if (@(Get-MissingMediaFiles ([Environment]::SystemDirectory)).Count) { throw 'Media Feature Pack 구성요소가 아직 없습니다. Windows 재시작 후 다시 실행하세요.' }
}
Write-Host '[준비됨] Windows Media Foundation'
Add-SetupComponent $report 'Media Foundation' $(if($missingMedia.Count){'missing'}else{'ready'}) $(if($missingMedia.Count){'installed'}else{'reused'})
$runtime = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64' -ErrorAction SilentlyContinue
# 런타임은 레지스트리 Installed와 전체 버전으로 판정한다. 설치기 종료 후에도 실제 설치 상태를 다시 읽는다.
$runtimeWasReady = Test-RuntimeVersion $runtime
if (-not $runtimeWasReady) {
    Write-Host '[설치 필요] Visual C++ x64 런타임 — 공식 Microsoft 설치 파일을 준비합니다.'
    Add-SetupComponent $report 'Visual C++ x64 runtime' 'missing_or_old' 'installing'
    Write-SetupReport $report $stateDir
    $runtimeInstaller = Join-Path $PSScriptRoot 'runtime\vc_redist.x64.exe'
    if (-not (Test-Path -LiteralPath $runtimeInstaller)) { $runtimeInstaller = Get-MicrosoftInstaller 'vcredist' (Join-Path $PSScriptRoot 'build\_deps\bootstrap') }
    Assert-MicrosoftInstaller $runtimeInstaller
    $runtimeExit = Invoke-SetupProcess $runtimeInstaller '/install /passive /norestart' -Elevate
    Assert-InstallerExit $runtimeExit 'Visual C++ runtime' @(0,1638)
} else { Write-Host '[준비됨] Visual C++ x64 런타임' }
$runtime = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64' -ErrorAction SilentlyContinue
if (-not (Test-RuntimeVersion $runtime)) { throw 'Visual C++ x64 런타임 설치 후 버전 확인에 실패했습니다. 재시작 또는 설치 복구 후 다시 실행하세요.' }
Add-SetupComponent $report 'Visual C++ x64 runtime' $(if($runtimeWasReady){'ready'}else{'missing_or_old'}) $(if($runtimeWasReady){'reused'}else{'installed'}) ([string]$runtime.Version)
$exe = Join-Path $PSScriptRoot 'PigRec.exe'
if ($sourceProject) {
Set-SetupStage $report $stateDir 3 'compiler_sdk' 'C++ 컴파일 도구 · Windows SDK · CMake 확인'
# 컴파일러는 VS 2022 C++ 인스턴스를 선택한다. 일반 VS 에디션과 Build Tools 모두 탐색 대상이다.
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = Find-PigRecVisualStudio $vswhere
$vsWasReady = [bool]$vs
if (-not $vs) {
    Write-Host '[설치 필요] Visual Studio 2022 C++ Build Tools — Microsoft 설치 중 관리자 승인이 필요할 수 있습니다.'
    Add-SetupComponent $report 'Visual Studio 2022 C++' 'missing' 'installing'
    Write-SetupReport $report $stateDir
    $bootstrapper = Get-MicrosoftInstaller 'buildtools' (Join-Path $PSScriptRoot 'build\_deps\bootstrap')
    Assert-MicrosoftInstaller $bootstrapper
    $vsExit = Invoke-SetupProcess $bootstrapper '--wait --passive --norestart --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended --add Microsoft.VisualStudio.Component.VC.CMake.Project' -Elevate
    Assert-InstallerExit $vsExit 'Visual Studio Build Tools'
    $vs = Find-PigRecVisualStudio $vswhere
    if (-not $vs) { throw 'Visual Studio Installer에서 VS 2022의 C++ 데스크톱 워크로드와 Windows SDK 설치 상태를 확인하세요.' }
}
Write-Host "[준비됨] Visual Studio C++: $vs"
Add-SetupComponent $report 'Visual Studio 2022 C++' $(if($vsWasReady){'ready'}else{'missing'}) $(if($vsWasReady){'reused'}else{'installed'}) '2022' $vs
# 같은 SDK 버전의 헤더·x64 라이브러리·rc/mt가 모두 있어야 준비 완료다. 검증된 버전을 CMake에도 명시한다.
$windowsSdkRoot = "${env:ProgramFiles(x86)}\Windows Kits\10"
$windowsSdk = Find-CompleteWindowsSdk $windowsSdkRoot
$sdkWasReady = [bool]$windowsSdk
$cmake = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
if (-not (Test-CmakeReady $cmake)) { $cmakeCommand = Get-Command cmake.exe -ErrorAction SilentlyContinue; $cmake = if($cmakeCommand){$cmakeCommand.Source}else{$null} }
$cmakeWasReady = Test-CmakeReady $cmake
if (-not $cmakeWasReady) { $cmake = $null }
if (-not $windowsSdk -or -not $cmake) {
    Write-Host '[설치/복구] Windows SDK 또는 CMake — Visual Studio의 C++ 구성요소를 준비합니다.'
    if (-not $windowsSdk) { Add-SetupComponent $report 'Windows SDK x64' 'missing_or_partial' 'repairing' }
    if (-not $cmake) { Add-SetupComponent $report 'CMake' 'missing' 'installing' }
    Write-SetupReport $report $stateDir
    $vsInstaller = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\setup.exe"
    if (-not (Test-Path -LiteralPath $vsInstaller)) { throw 'Visual Studio Installer가 없어 Windows SDK를 설치할 수 없습니다.' }
    Assert-MicrosoftInstaller $vsInstaller
    # These component IDs are shared by Build Tools and full Visual Studio editions.
    $vsArgs = 'modify --installPath "{0}" --add Microsoft.VisualStudio.Component.Windows11SDK.26100 --add Microsoft.VisualStudio.Component.VC.CMake.Project --passive --norestart' -f $vs
    $sdkExit = Invoke-SetupProcess $vsInstaller $vsArgs -Elevate
    Assert-InstallerExit $sdkExit 'Windows SDK / CMake'
    $windowsSdk = Find-CompleteWindowsSdk $windowsSdkRoot
    $cmake = Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
}
if (-not $windowsSdk) { throw 'Windows SDK의 같은 버전에 필요한 x64 헤더·라이브러리·빌드 도구가 없습니다. Visual Studio Installer에서 Windows SDK를 복구하세요.' }
if (-not (Test-CmakeReady $cmake)) { throw 'Visual Studio 2022 빌드에 필요한 CMake 3.21 이상 실행 확인에 실패했습니다.' }
Write-Host "[준비됨] Windows SDK $($windowsSdk.version) 및 CMake"
Add-SetupComponent $report 'Windows SDK x64' $(if($sdkWasReady){'ready'}else{'missing_or_partial'}) $(if($sdkWasReady){'reused'}else{'repaired'}) $windowsSdk.version $windowsSdk.root
Add-SetupComponent $report 'CMake' $(if($cmakeWasReady){'ready'}else{'missing'}) $(if($cmakeWasReady){'reused'}else{'installed'}) '' $cmake

Set-SetupStage $report $stateDir 4 'opencv' 'OpenCV 고정 버전 다운로드 및 무결성 검사'
# SDK 재사용은 설치 폴더의 완료 매니페스트 검증이 전제다. 폴더나 OpenCVConfig.cmake 하나의 존재만으로 판단하지 않는다.
$build = Join-Path $PSScriptRoot 'build'
$deps = Join-Path $build '_deps\opencv-4.12.0'
$sdk = Join-Path $deps 'opencv\build'
$sdkReady = $false
try { Assert-SdkComplete $sdk; $sdkReady = $true } catch { Write-Host "[복구 필요] OpenCV 캐시: $($_.Exception.Message)" }
$opencvAction = 'reused'
if (-not $sdkReady) {
    Add-SetupComponent $report 'OpenCV' 'missing_or_invalid' 'preparing' '4.12.0' $sdk
    Write-SetupReport $report $stateDir
    $null = New-Item -ItemType Directory -Force -Path $deps
    # 완료 SDK가 없어도 고정 SHA256과 일치하는 다운로드 파일은 재추출할 수 있다. 완전한 새 다운로드가 필요하면 이 캐시도 대상이다.
    $archive = Join-Path $deps 'opencv-4.12.0-windows.exe'
    $url = 'https://github.com/opencv/opencv/releases/download/4.12.0/opencv-4.12.0-windows.exe'
    $sha256 = 'b753b14d880b9bc8d89d6acd3b665c040baec0211078435432fcae117db707af'
    $ProgressPreference = 'SilentlyContinue'
    if (-not (Test-Path -LiteralPath $archive) -or (Get-FileHash -Algorithm SHA256 -LiteralPath $archive).Hash -ne $sha256) {
        Write-Host '[다운로드] 공식 OpenCV 4.12.0 Windows SDK'
        $opencvAction = 'downloaded_and_extracted'
        Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $archive -ErrorAction Stop
    } else { Write-Host '[재사용] 해시가 일치하는 OpenCV 다운로드 캐시'; $opencvAction = 'extracted_cached_archive' }
    if ((Get-FileHash -Algorithm SHA256 -LiteralPath $archive).Hash -ne $sha256) { throw 'OpenCV SHA-256 불일치: 파일을 실행하지 않았습니다.' }
    # 검증은 임시 추출 폴더에서 먼저 끝낸다. 교체 실패 시 기존 SDK를 되돌리고 임시 폴더만 정리한다.
    $stage = Assert-ChildPath $deps (Join-Path $deps ('stage-' + [guid]::NewGuid().ToString('N')))
    $null = New-Item -ItemType Directory -Path $stage
    $backup = $null
    try {
        $sevenZip = "$env:ProgramFiles\7-Zip\7z.exe"
        if (Test-Path -LiteralPath $sevenZip) {
            & $sevenZip x $archive "-o$stage" -y -bso0 -bsp0
            if ($LASTEXITCODE -ne 0) { throw 'OpenCV 압축 해제 실패' }
        } else {
            $extractExit = Invoke-SetupProcess $archive ('-y -o"{0}"' -f $stage)
            if ($extractExit -ne 0) { throw 'OpenCV SDK 압축 해제 실패' }
        }
        $stagedSdk = Join-Path $stage 'opencv\build'
        Write-SdkManifest $stagedSdk
        Assert-SdkComplete $stagedSdk
        $destination = Assert-ChildPath $deps (Join-Path $deps 'opencv')
        if (Test-Path -LiteralPath $destination) {
            $backup = Assert-ChildPath $deps (Join-Path $deps ('previous-' + [guid]::NewGuid().ToString('N')))
            Move-Item -LiteralPath $destination -Destination $backup
        }
        try { Move-Item -LiteralPath (Assert-ChildPath $stage (Join-Path $stage 'opencv')) -Destination $destination }
        catch {
            if ($backup -and -not (Test-Path -LiteralPath $destination)) { Move-Item -LiteralPath $backup -Destination $destination; $backup = $null }
            throw
        }
        Assert-SdkComplete $sdk
        if ($backup) { Remove-Item -LiteralPath (Assert-ChildPath $deps $backup) -Recurse -Force }
    } finally {
        if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath (Assert-ChildPath $deps $stage) -Recurse -Force }
    }
}

Add-SetupComponent $report 'OpenCV' $(if($sdkReady){'ready'}else{'missing_or_invalid'}) $opencvAction '4.12.0' $sdk
Set-SetupStage $report $stateDir 5 'ffmpeg' 'FFmpeg 고정 버전 다운로드 · H264 및 이전 무손실 인코더 확인'
# FFmpeg의 재사용/다운로드 여부를 보고서에 구분한다. 다른 QA 복사본이나 전역 PATH의 FFmpeg를 가져오지 않는다.
$ffmpegPath = Join-Path $build '_deps\ffmpeg-9.1\ffmpeg-9.1-full_build-shared'
$ffmpegWasReady = $false
try { Assert-FfmpegSdkComplete $ffmpegPath; $ffmpegWasReady = $true } catch { }
$ffmpegArchive = Join-Path $build '_deps\ffmpeg-9.1\ffmpeg-9.1-full_build-shared.zip'
$ffmpegArchiveReady = (Test-Path -LiteralPath $ffmpegArchive) -and (Get-FileHash -LiteralPath $ffmpegArchive -Algorithm SHA256).Hash -eq 'd010a19b78d5eae62dca8d4c7f195acd56dae8ed6fb85f72821edd9437da2898'
if (-not $ffmpegWasReady) { Add-SetupComponent $report 'FFmpeg' 'missing_or_invalid' 'preparing' '9.1' $ffmpegPath; Write-SetupReport $report $stateDir }
$ffmpegSdk = Install-FfmpegSdk (Join-Path $build '_deps')
Add-SetupComponent $report 'FFmpeg' $(if($ffmpegWasReady){'ready'}else{'missing_or_invalid'}) $(if($ffmpegWasReady){'reused'}elseif($ffmpegArchiveReady){'extracted_cached_archive'}else{'downloaded_and_extracted'}) '9.1' $ffmpegSdk
$report.dependencies_ready = $true
$report.opencv = '4.12.0'
$report.ffmpeg = '9.1-full_build-www.gyan.dev'
Write-Host "CMake: $cmake`nOpenCV: $sdk`nFFmpeg: $ffmpegSdk"
# 소스 PrepareOnly는 의존성까지 검증한 상태이다. 실행 파일을 검증하지 않았으므로 dependencies_ready=true, ready=false로 기록한다.
if ($PrepareOnly) {
    $report.status = 'dependencies_ready'; $report.phase = 'dependencies_ready'; $report.ready = $false
    Write-SetupReport $report $stateDir
    Write-Host '의존성 준비 완료 (빌드 및 실행 파일 진단은 아직 진행하지 않았습니다.)'
    return
}
Set-SetupStage $report $stateDir 6 'build_tests' 'Release 빌드 및 선택된 회귀 검사'
# 빌드는 현재 프로젝트의 두 SDK 경로와 검증한 Windows SDK 버전을 고정한다. 실패하면 다음 단계로 진행하지 않는다.
$testing = if ($WithTests) { 'ON' } else { 'OFF' }
& $cmake -S $PSScriptRoot -B $build -G 'Visual Studio 17 2022' -A x64 "-DCMAKE_GENERATOR_INSTANCE:PATH=$vs" "-DCMAKE_SYSTEM_VERSION:STRING=$($windowsSdk.version)" "-DOpenCV_DIR:PATH=$sdk" "-DFFMPEG_ROOT:PATH=$ffmpegSdk" "-DBUILD_TESTING=$testing"
if ($LASTEXITCODE -ne 0) { throw "CMake 구성 실패: $LASTEXITCODE" }
& $cmake --build $build --config Release
if ($LASTEXITCODE -ne 0) { throw "C++ 빌드 실패: $LASTEXITCODE" }
$exe = Join-Path $build 'Release\PigRec.exe'
if ($WithTests) {
    $ctest = Join-Path (Split-Path $cmake) 'ctest.exe'
    & $ctest --test-dir $build -C Release --output-on-failure
    if ($LASTEXITCODE -ne 0) { throw '회귀 테스트 실패' }
}
}
Set-SetupStage $report $stateDir 7 'self_test' '실행 파일 무결성 · H264 저장/정리 및 이전 무손실 복원 진단'
if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { throw "실행 파일 없음: $exe" }
$bin = Split-Path $exe
foreach ($dll in @('opencv_world4120.dll', 'opencv_videoio_ffmpeg4120_64.dll')) {
    Assert-X64PE (Join-Path $bin $dll)
    if ($sourceProject -and (Get-FileHash -LiteralPath (Join-Path $bin $dll) -Algorithm SHA256).Hash -ne (Get-FileHash -LiteralPath (Join-Path $sdk ('x64\vc16\bin\' + $dll)) -Algorithm SHA256).Hash) { throw "빌드 출력 라이브러리 무결성 오류: $dll" }
}
Assert-X64PE $exe
foreach ($name in @(Get-FfmpegRuntimeFiles)) {
    if ($sourceProject -and (Get-FileHash -LiteralPath (Join-Path $bin $name) -Algorithm SHA256).Hash -ne (Get-FileHash -LiteralPath (Join-Path $ffmpegSdk ('bin\' + $name)) -Algorithm SHA256).Hash) { throw "FFmpeg build output integrity failed: $name" }
}
Assert-FfmpegCapabilities $bin
# 카메라/메인 UI 없이 작은 직접 H.264 기록과 이전 호환 경로를 진단한다. 실제 장비의 장시간 성능을 보증하는 검사는 아니다.
$selfTestReport = Invoke-PigRecSelfTest $exe $stateDir
Write-Host "실행 준비 완료: $exe"
# 실행 파일·DLL 검사와 시작 진단을 모두 통과한 뒤에만 ready=true를 기록한다.
$report.ready = $true
$report.dependencies_ready = $true
$report.status = 'ready'
$report.executable = $exe
$report.opencv = '4.12.0'
$report.ffmpeg = '9.1-full_build-www.gyan.dev'
$report.recording_codec = 'H264'
$report.recording_encoder = 'libx264 (YUV420P)'
$report.legacy_lossless_encoder = 'libx264rgb (BGR24)'
$report.self_test_report = $selfTestReport
Set-SetupStage $report $stateDir 8 'ready' '환경 준비 및 실행 진단 완료'
Write-Host "환경 진단 로그: $logPath"
if (-not $NoLaunch -and -not $PrepareOnly) { Start-Process -FilePath $exe -WorkingDirectory $bin }
} catch {
    # 실패 단계·원인·재시작 요구를 남긴다. 사용자 촬영 설정 config.ini는 설치 보고서가 아니며 여기서 덮어쓰지 않는다.
    $failure = $_
    $report.ready = $false
    $report.error = $failure.Exception.Message
    $report.reboot_required = $failure.Exception.Data['RebootRequired'] -eq $true
    $report.status = if($report.reboot_required){'restart_required'}else{'failed'}
    try { Write-SetupReport $report $stateDir } catch { Write-Warning "환경 보고서 저장 실패: $($_.Exception.Message)" }
    Write-Host "환경 설정 실패: $($failure.Exception.Message)" -ForegroundColor Red
    Write-Host "환경 진단 로그: $logPath"
    throw $failure
} finally { Stop-Transcript | Out-Null }
} finally { Exit-ProjectEnvironmentLock $setupLock }
