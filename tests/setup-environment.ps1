# 인수인계: PE/해시/부분 SDK/초기화 보존/동시 실행/롤백 경계를 고립된 fixture로 확인한다.
# 필요한 경우에만 전달된 SelfTestExecutable로 카메라 없는 3프레임 진단을 반복한다. 실제 패키지 설치나 다운로드는 하지 않는다.
# scratch를 짧은 TEMP 아래에 두는 이유는 긴 배포 경로와 중첩되어 Windows 경로 제한에 걸렸던 회귀를 방지하기 위해서다.
#requires -Version 5.1
param([string]$ScratchRoot = (Join-Path ([IO.Path]::GetTempPath()) 'PigRec-setup-tests'), [string]$SelfTestExecutable = '')
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\tools\environment.ps1')
. (Join-Path $PSScriptRoot '..\tools\ffmpeg.ps1')
. (Join-Path $PSScriptRoot '..\tools\bootstrap.ps1')
$scratch = Join-Path ([IO.Path]::GetFullPath($ScratchRoot)) ([guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force -Path $scratch | Out-Null
$checks = 0
$passed = $false
$nativePowerShell = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
if (-not [Environment]::Is64BitProcess) { $nativePowerShell = Join-Path $env:SystemRoot 'Sysnative\WindowsPowerShell\v1.0\powershell.exe' }
function Check-Rejected([string]$Name, [scriptblock]$Action) {
    $rejected = $false
    try { & $Action | Out-Null } catch { $rejected = $true }
    if (-not $rejected) { throw "FAIL: accepted $Name" }
    $script:checks++
    Write-Output "PASS rejected: $Name"
}
function Put-Text([string]$Path, [string]$Text) {
    New-Item -ItemType Directory -Force -Path (Split-Path $Path) | Out-Null
    [IO.File]::WriteAllText($Path, $Text)
}
# 검사에 필요한 최소 PE 헤더만 만드는 가짜 바이너리이다. 실제 실행 가능한 EXE/DLL을 생성하는 함수가 아니다.
function Put-Pe([string]$Path, [int]$Machine = 0x8664) {
    New-Item -ItemType Directory -Force -Path (Split-Path $Path) | Out-Null
    $bytes = New-Object byte[] 512
    $bytes[0]=0x4D; $bytes[1]=0x5A
    [BitConverter]::GetBytes([int]128).CopyTo($bytes,60)
    [BitConverter]::GetBytes([uint32]0x4550).CopyTo($bytes,128)
    [BitConverter]::GetBytes([uint16]$Machine).CopyTo($bytes,132)
    [BitConverter]::GetBytes([uint16]0x20B).CopyTo($bytes,152)
    [IO.File]::WriteAllBytes($Path,$bytes)
}
try {
    $pe = Join-Path $scratch 'valid.exe'; Put-Pe $pe; Assert-X64PE $pe; $checks++
    $bad = Join-Path $scratch 'empty.exe'; Put-Text $bad ''
    Check-Rejected 'zero-byte EXE' { Assert-X64PE $bad }
    Put-Pe $bad 0x14c
    Check-Rejected '32-bit binary in x64 package' { Assert-X64PE $bad }
    Put-Text $bad 'not a binary'
    Check-Rejected 'truncated binary' { Assert-X64PE $bad }

    $manifest = Join-Path $scratch 'SHA256.json'
    @([pscustomobject]@{file='valid.exe';sha256=(Get-FileHash $pe -Algorithm SHA256).Hash}) | ConvertTo-Json | Set-Content $manifest
    Assert-HashManifest $scratch $manifest @('valid.exe'); $checks++
    Check-Rejected 'missing required manifest item' { Assert-HashManifest $scratch $manifest @('missing.dll') }
    Put-Text $pe 'corrupt'
    Check-Rejected 'corrupt package hash' { Assert-HashManifest $scratch $manifest @('valid.exe') }
    Check-Rejected 'manifest path escaping root' { Assert-ChildPath $scratch (Join-Path $scratch '..\outside.txt') }

    # Exercise setup's real package gate, not only the helper: corruption must fail
    # before reaching runtime installers, device code or an executable launch.
    $package = Join-Path $scratch 'broken-package'
    New-Item -ItemType Directory -Force -Path (Join-Path $package 'tools') | Out-Null
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot '..\setup.ps1') -Destination $package
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot '..\tools\environment.ps1') -Destination (Join-Path $package 'tools')
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot '..\tools\ffmpeg.ps1') -Destination (Join-Path $package 'tools')
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot '..\tools\bootstrap.ps1') -Destination (Join-Path $package 'tools')
    Put-Text (Join-Path $package 'PigRec.exe') ''
    @([pscustomobject]@{file='PigRec.exe';sha256=('0'*64)}) | ConvertTo-Json | Set-Content (Join-Path $package 'SHA256.json')
    $previousLocal = $env:LOCALAPPDATA
    $previousPreference = $ErrorActionPreference
    try {
        $env:LOCALAPPDATA = Join-Path $scratch 'profile'
        $ErrorActionPreference = 'Continue' # Native stderr is expected from the rejected package.
        $output = & $nativePowerShell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $package 'setup.ps1') -PrepareOnly -NoLaunch 2>&1
        $ErrorActionPreference = $previousPreference
        if ($LASTEXITCODE -eq 0 -or ($output -join "`n") -notmatch 'Integrity check failed') { throw 'Corrupt package was not rejected by setup integrity gate' }
        $checks++
    } finally { $env:LOCALAPPDATA = $previousLocal; $ErrorActionPreference = $previousPreference }

    # OpenCV/FFmpeg 구조 fixture는 정상/부분 추출/변조를 구분하는 검사이다. 실제 코덱 동작 검증과 별개다.
    $sdk = Join-Path $scratch 'sdk'
    Put-Text (Join-Path $sdk 'OpenCVConfig.cmake') ''
    Check-Rejected 'interrupted extraction with only config sentinel' { Assert-SdkComplete $sdk }
    foreach($file in @('OpenCVConfig.cmake','OpenCVConfig-version.cmake','include\opencv2\opencv.hpp','include\opencv2\videoio.hpp','include\opencv2\imgproc.hpp','x64\vc16\lib\opencv_world4120.lib','x64\vc16\lib\OpenCVConfig.cmake','x64\vc16\lib\OpenCVModules-release.cmake')) { Put-Text (Join-Path $sdk $file) 'synthetic SDK fixture' }
    Put-Text (Join-Path $sdk 'include\opencv2\core\version.hpp') "#define CV_VERSION_MAJOR 4`n#define CV_VERSION_MINOR 12`n#define CV_VERSION_REVISION 0"
    Put-Pe (Join-Path $sdk 'x64\vc16\bin\opencv_world4120.dll')
    Put-Pe (Join-Path $sdk 'x64\vc16\bin\opencv_videoio_ffmpeg4120_64.dll')
    Check-Rejected 'SDK without completed integrity inventory' { Assert-SdkComplete $sdk }
    Write-SdkManifest $sdk; Assert-SdkComplete $sdk; $checks++
    Put-Text (Join-Path $sdk 'include\opencv2\imgproc.hpp') 'corrupted header'
    Check-Rejected 'SDK header mutation after extraction' { Assert-SdkComplete $sdk }
    Write-SdkManifest $sdk
    Put-Text (Join-Path $sdk 'include\opencv2\unexpected.hpp') 'unexpected file'
    Check-Rejected 'SDK inventory mismatch' { Assert-SdkComplete $sdk }

    $ffmpeg = Join-Path $scratch 'ffmpeg'
    Put-Text (Join-Path $ffmpeg 'include\libavutil\ffversion.h') '#define FFMPEG_VERSION "9.1-full_build-www.gyan.dev"'
    Check-Rejected 'partial FFmpeg SDK extraction' { Assert-FfmpegSdkComplete $ffmpeg }
    foreach ($name in @('include\libavcodec\avcodec.h','include\libavformat\avformat.h','include\libavutil\avutil.h','include\libswscale\swscale.h','lib\avcodec.lib','lib\avformat.lib','lib\avutil.lib','lib\swscale.lib','LICENSE','README.txt')) { Put-Text (Join-Path $ffmpeg $name) 'synthetic FFmpeg fixture' }
    foreach ($name in @(Get-FfmpegRuntimeFiles)) { Put-Pe (Join-Path $ffmpeg ('bin\' + $name)) }
    Check-Rejected 'FFmpeg without completed integrity inventory' { Assert-FfmpegSdkComplete $ffmpeg }
    Write-FfmpegSdkManifest $ffmpeg; Assert-FfmpegSdkComplete $ffmpeg; $checks++
    Put-Text (Join-Path $ffmpeg 'include\libavcodec\avcodec.h') 'corrupt header'
    Check-Rejected 'FFmpeg changed header' { Assert-FfmpegSdkComplete $ffmpeg }
    Write-FfmpegSdkManifest $ffmpeg
    Put-Pe (Join-Path $ffmpeg 'bin\ffprobe.exe') 0x14c
    Check-Rejected 'FFmpeg with wrong architecture ffprobe' { Assert-FfmpegSdkComplete $ffmpeg }
    Put-Pe (Join-Path $ffmpeg 'bin\ffprobe.exe')
    Put-Text (Join-Path $ffmpeg 'include\libavutil\ffversion.h') '#define FFMPEG_VERSION "9.0.1-full_build-www.gyan.dev"'
    Check-Rejected 'unapproved FFmpeg SDK version' { Assert-FfmpegSdkComplete $ffmpeg }

    # 초기화 fixture는 녹화 파일이 Release 안에 있어도 보존되고, 잠긴 파일로 이동 실패 시 앞선 SDK 이동이 복구되는지 확인한다.
    $project = Join-Path $scratch 'reset-project'
    Put-Text (Join-Path $project 'CMakeLists.txt') 'project(PigRec LANGUAGES CXX)'
    Put-Text (Join-Path $project 'src\main.cpp') 'source retained'
    Put-Text (Join-Path $project 'build\_deps\opencv-4.12.0\cache.txt') 'cached SDK'
    Put-Text (Join-Path $project 'build\_deps\ffmpeg-9.1\cache.txt') 'cached SDK'
    foreach ($dependency in @('go2rtc-1.10.0','webview2-1.0.4370.26','preview-downloads')) { Put-Text (Join-Path $project ('build\_deps\'+$dependency+'\cache.txt')) 'cached preview dependency' }
    Put-Text (Join-Path $project 'build\CMakeCache.txt') 'generated build'
    Put-Pe (Join-Path $project 'build\Release\PigRec.exe')
    $generatedTests = @('hourly_recording_test','h264_archive_test','power_status_test','control_help_test','session_summary_test','realtime_h264_test','direct_recording_test','direct_recording_compat_test','preflight_diagnostics_test','realtime_preview_test','web_preview_smoke_test')
    foreach ($target in $generatedTests) {
        Put-Pe (Join-Path $project ('build\Release\' + $target + '.exe'))
        Put-Text (Join-Path $project ('build\' + $target + '.dir\compile.fixture')) 'generated target output'
    }
    Put-Text (Join-Path $project 'build\Release\pigrec_ui_support.lib') 'generated static library'
    Put-Text (Join-Path $project 'build\pigrec_ui_support.dir\compile.fixture') 'generated target output'
    $activePaths = @('build\_deps\opencv-4.12.0','build\_deps\ffmpeg-9.1','build\CMakeCache.txt','build\Release\PigRec.exe',
        'build\Release\pigrec_ui_support.lib','build\pigrec_ui_support.dir')
    foreach ($dependency in @('go2rtc-1.10.0','webview2-1.0.4370.26','preview-downloads')) { $activePaths += ('build\_deps\'+$dependency) }
    foreach ($runtime in @('go2rtc.exe','WebView2Loader.dll')) { Put-Pe (Join-Path $project ('build\Release\'+$runtime)); $activePaths += ('build\Release\'+$runtime) }
    foreach ($target in $generatedTests) { $activePaths += @('build\Release\' + $target + '.exe'); $activePaths += @('build\' + $target + '.dir') }
    $preserved = @('recordings\session.mkv','build\Release\recording.mkv','build\qa-flywheel\result.json','build\qa-h264-lossy\Release\h264_archive_test.exe','build\qa-power-status\Release\power_status_test.exe','build\qa-summary-help\Release\pigrec_ui_support.lib','build\qa-realtime\Release\direct_recording_compat_test.exe','build\packages\release.zip','src\main.cpp')
    $preserved += @('build\qa-webrtc-deps\go2rtc.exe','build\qa-webrtc-deps\WebView2Loader.dll')
    foreach ($name in $preserved) { Put-Text (Join-Path $project $name) 'preserve unchanged' }
    $reset = Join-Path $PSScriptRoot '..\tools\reset-environment.ps1'
    $plan = & $reset -ProjectRoot $project -PlanOnly | ConvertFrom-Json
    if (@(Compare-Object -ReferenceObject $activePaths -DifferenceObject @($plan.relative)).Count -ne 0 -or -not (Test-Path -LiteralPath (Join-Path $project 'build\Release\PigRec.exe'))) { throw 'Reset dry run changed state, missed new targets, or included non-allowlisted files' }
    $checks++
    $environmentLock = Enter-ProjectEnvironmentLock $project
    $lockPreference = $ErrorActionPreference
    try {
        $ErrorActionPreference = 'Continue'
        $lockedOutput = & $nativePowerShell -NoProfile -ExecutionPolicy Bypass -File $reset -ProjectRoot $project 2>&1
        $ErrorActionPreference = $lockPreference
        if ($LASTEXITCODE -eq 0 -or ($lockedOutput -join "`n") -notmatch 'Another PigRec setup/reset') { throw 'Concurrent project setup/reset was not rejected' }
        if (-not (Test-Path -LiteralPath (Join-Path $project 'build\Release\PigRec.exe'))) { throw 'Concurrent reset mutated the build' }
        $checks++
    } finally { $ErrorActionPreference = $lockPreference; Exit-ProjectEnvironmentLock $environmentLock }
    & $reset -ProjectRoot $project | Out-Null
    foreach ($name in $activePaths) { if (Test-Path -LiteralPath (Join-Path $project $name)) { throw "Reset left active cache or generated target: $name" } }
    foreach ($name in $preserved) { if ((Get-Content -LiteralPath (Join-Path $project $name) -Raw) -ne 'preserve unchanged') { throw "Reset modified preserved file: $name" } }
    $backup = Get-ChildItem -LiteralPath (Join-Path $project '.pigrec-reset-backups') -Directory | Select-Object -First 1
    $resetReport = Get-Content -LiteralPath (Join-Path $backup.FullName 'reset-manifest.json') -Raw | ConvertFrom-Json
    if ($resetReport.status -ne 'complete' -or @(Compare-Object -ReferenceObject $activePaths -DifferenceObject @($resetReport.moved)).Count -ne 0) { throw 'Reset backup manifest incomplete' }
    $checks += 3
    & $reset -ProjectRoot $project | Out-Null
    if (@(Get-ChildItem -LiteralPath (Join-Path $project '.pigrec-reset-backups') -Directory).Count -ne 1) { throw 'Repeated clean reset created an unnecessary backup' }
    $checks++
    Check-Rejected 'reset of unrelated project folder' { & $reset -ProjectRoot $scratch }

    # A locked executable must cause rollback of SDK moves already completed.
    Put-Text (Join-Path $project 'build\_deps\opencv-4.12.0\cache.txt') 'rollback SDK'
    $lockedPath = Join-Path $project 'build\Release\PigRec.exe'; Put-Pe $lockedPath
    $locked = [IO.File]::Open($lockedPath,[IO.FileMode]::Open,[IO.FileAccess]::Read,[IO.FileShare]::None)
    try { Check-Rejected 'locked build output during reset' { & $reset -ProjectRoot $project } }
    finally { $locked.Dispose() }
    if ((Get-Content -LiteralPath (Join-Path $project 'build\_deps\opencv-4.12.0\cache.txt') -Raw) -ne 'rollback SDK') { throw 'Reset failed to roll back cached SDK after move failure' }
    $checks++

    if (Test-RuntimeVersion ([pscustomobject]@{Installed=1;Version='v14.43.99999.0'})) { throw 'Accepted old runtime' }
    if (Test-RuntimeVersion ([pscustomobject]@{Installed=1;Version='v14.44.1.0'})) { throw 'Accepted old runtime build' }
    if (Test-RuntimeVersion ([pscustomobject]@{Installed=0;Version='v14.44.35211.0'})) { throw 'Accepted uninstalled runtime' }
    if (-not (Test-RuntimeVersion ([pscustomobject]@{Installed=1;Version='v14.44.35211.0'}))) { throw 'Rejected compatible runtime' }
    $checks += 4
    $system = Join-Path $scratch 'system'; New-Item -ItemType Directory -Path $system | Out-Null
    if (@(Get-MissingMediaFiles $system).Count -ne 3) { throw 'Missing Media Foundation not detected' }
    foreach($name in @('MFPlat.dll','MF.dll','MFReadWrite.dll')) { Put-Text (Join-Path $system $name) 'presence fixture' }
    if (@(Get-MissingMediaFiles $system).Count -ne 0) { throw 'Media file presence mismatch' }
    $checks += 2
    # 성공 표시만 있는 구형/부분 보고서가 새 H264 준비 상태로 승인되지 않아야 한다.
    $validProbe = [pscustomobject]@{ok=$true;schema_version=4;recording_codec='H264';recording_pipeline='direct_h264';target_bitrate_mbps=100;pixel_lossless=$false;h264_no_staging_video=$true;post_stop_reencode=$false;decoded_frames=3;h264_verified_frames=3;h264_decoded_frames=3;h264_exported_frames=3;legacy_decoded_frames=3;legacy_lossless_verified_frames=3;lossless_verified_frames=3}
    Assert-PigRecSelfTestResult $validProbe; $checks++
    $oldProbe = $validProbe.PSObject.Copy(); $oldProbe.schema_version=3
    Check-Rejected 'old startup diagnostic schema despite ok=true' { Assert-PigRecSelfTestResult $oldProbe }
    $partialProbe = $validProbe.PSObject.Copy(); $partialProbe.h264_verified_frames=2
    Check-Rejected 'partial H264 verification despite ok=true' { Assert-PigRecSelfTestResult $partialProbe }
    $retainedProbe = $validProbe.PSObject.Copy(); $retainedProbe.h264_no_staging_video=$false
    Check-Rejected 'startup diagnostic using capture staging video' { Assert-PigRecSelfTestResult $retainedProbe }
    $reencodedProbe = $validProbe.PSObject.Copy(); $reencodedProbe.post_stop_reencode=$true
    Check-Rejected 'startup diagnostic reencoding after stop' { Assert-PigRecSelfTestResult $reencodedProbe }
    $wrongPipeline = $validProbe.PSObject.Copy(); $wrongPipeline.recording_pipeline='staged_h264'
    Check-Rejected 'startup diagnostic using old recording pipeline' { Assert-PigRecSelfTestResult $wrongPipeline }
    $losslessClaim = $validProbe.PSObject.Copy(); $losslessClaim.pixel_lossless=$true
    Check-Rejected 'lossy recording falsely described as pixel-lossless' { Assert-PigRecSelfTestResult $losslessClaim }
    $missingProbe = $validProbe.PSObject.Copy(); $missingProbe.PSObject.Properties.Remove('h264_exported_frames')
    Check-Rejected 'missing decoded-frame export result' { Assert-PigRecSelfTestResult $missingProbe }
    $legacyProbe = $validProbe.PSObject.Copy(); $legacyProbe.legacy_lossless_verified_frames=0
    Check-Rejected 'missing legacy session compatibility verification' { Assert-PigRecSelfTestResult $legacyProbe }
    # 선택 검사는 실제 빠르게 종료하는 EXE를 세 번 실행한다. ExitCode 누락과 새/기존 영상 경로를 함께 확인한다.
    if ($SelfTestExecutable) {
        # Repeat a real, fast-exiting GUI-subsystem executable to catch WinPS 5.1
        # process-handle/ExitCode regressions. --self-test never opens UI/camera.
        foreach ($attempt in 1..3) {
            $report = Invoke-PigRecSelfTest ([IO.Path]::GetFullPath($SelfTestExecutable)) $scratch
            $result = Get-Content -LiteralPath $report -Raw | ConvertFrom-Json
            Assert-PigRecSelfTestResult $result
            if ($result.h264_verified_frames -ne 3 -or $result.h264_exported_frames -ne 3 -or $result.legacy_lossless_verified_frames -ne 3) { throw 'Real executable self-test did not validate new and legacy three-frame paths' }
            $checks++
        }
    }
    Write-Output "PASS: $checks environment checks; no installers, UI, network, or camera used"
    # 성공한 fixture만 자동 정리한다. 실패 시 경로를 남겨 진단 파일을 조사할 수 있게 한다.
    $passed = $true
} finally {
    if ($passed -and (Test-Path -LiteralPath $scratch)) { Remove-Item -LiteralPath (Assert-ChildPath ([IO.Path]::GetFullPath($ScratchRoot)) $scratch) -Recurse -Force }
    elseif (Test-Path -LiteralPath $scratch) { Write-Output "Failure diagnostics retained: $scratch" }
}
