# 인수인계: 선택한 소스 프로젝트의 활성 SDK/빌드 산출물만 백업으로 이동하는 되돌릴 수 있는 초기화 도구이다.
# 완전 삭제 도구가 아니다. .pigrec-reset-backups와 과거 QA/배포본 안에는 바이너리/캐시가 남을 수 있다.
# ProjectRoot를 지정하지 않으면 이 스크립트의 상위 프로젝트를 대상으로 한다. PlanOnly는 대상 목록만 출력한다.
# 시스템 VS/런타임/FFmpeg, 사용자 설정, 녹화 파일은 제거하지 않는다. 임의의 모든 build 하위 폴더를 재귀 삭제하지 않는다.
#requires -Version 5.1
param([switch]$PlanOnly, [string]$ProjectRoot = (Split-Path $PSScriptRoot))
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'environment.ps1')
$root = [IO.Path]::GetFullPath($ProjectRoot).TrimEnd('\')
if (-not (Test-Path -LiteralPath (Join-Path $root 'CMakeLists.txt') -PathType Leaf) -or -not (Test-Path -LiteralPath (Join-Path $root 'src\main.cpp') -PathType Leaf)) { throw 'Reset is available only in a PigRec source project.' }
if ((Get-Content -LiteralPath (Join-Path $root 'CMakeLists.txt') -Raw) -notmatch 'project\s*\(\s*PigRec\b') { throw 'The selected folder is not a PigRec project.' }
$resetLock = $null
if (-not $PlanOnly) { $resetLock = Enter-ProjectEnvironmentLock $root }
try {

# 정규화 경로의 범위를 확인하고 조상 경로의 링크를 거부한다. 다른 드라이브/프로젝트로 이동 대상이 새지 않게 한다.
function Assert-NoReparsePath([string]$Path) {
    $full = Assert-ChildPath $root $Path
    $cursor = $full
    while ($cursor.Length -ge $root.Length) {
        if (Test-Path -LiteralPath $cursor) {
            $entry = Get-Item -LiteralPath $cursor -Force
            if ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "Reset refuses linked/reparse paths: $cursor" }
        }
        if ($cursor -eq $root) { break }
        $cursor = Split-Path $cursor
    }
    return $full
}

$build = Assert-NoReparsePath (Join-Path $root 'build')
# 아래는 활성 산출물 허용 목록이다. 새 의존성이나 테스트 실행 파일을 추가하면 범위와 보존 정책도 함께 검토해야 한다.
$paths = New-Object 'System.Collections.Generic.List[string]'
# 과거 WebRTC 미리보기의 캐시/실행 파일 이름도 이전 활성 빌드의 초기화 호환용으로 유지한다.
# 현재 설치에서 다시 요구하는 의존성이 아니며 과거 QA/배포 폴더는 초기화 대상이 아니다.
foreach ($relative in @('_deps\opencv-4.12.0','_deps\ffmpeg-9.1','_deps\go2rtc-1.10.0','_deps\webview2-1.0.4370.26','_deps\preview-downloads','_deps\bootstrap','CMakeFiles','src','x64','PigRec.dir','ui_workflow_test.dir','preview_render_test.dir','preview_timing_test.dir','config_roundtrip_test.dir','lossless_archive_test.dir','restore_session_test.dir','hourly_recording_test.dir','h264_archive_test.dir','power_status_test.dir','control_help_test.dir','session_summary_test.dir','pigrec_ui_support.dir','realtime_h264_test.dir','direct_recording_test.dir','direct_recording_compat_test.dir','preflight_diagnostics_test.dir','pigrec_web_preview.dir','realtime_preview_test.dir','web_preview_smoke_test.dir')) {
    $candidate = Join-Path $build $relative
    if (Test-Path -LiteralPath $candidate) { $paths.Add((Assert-NoReparsePath $candidate)) }
}
if (Test-Path -LiteralPath $build) {
    foreach ($item in @(Get-ChildItem -LiteralPath $build -File)) {
        if ($item.Name -in @('CMakeCache.txt','cmake_install.cmake','CTestTestfile.cmake','build.ninja','.ninja_deps','.ninja_log','Makefile') -or $item.Name -match '\.(vcxproj(\.filters|\.user)?|sln)$') { $paths.Add((Assert-NoReparsePath $item.FullName)) }
    }
}
$binaryNames = @('PigRec','config_roundtrip_test','ui_workflow_test','preview_timing_test','preview_render_test','camera_options_test','recorder_options_test','recorder_resilience_test','camera_lifecycle_test','lossless_archive_test','restore_session_test','hourly_recording_test','h264_archive_test','power_status_test','control_help_test','session_summary_test','pigrec_ui_support','realtime_h264_test','direct_recording_test','direct_recording_compat_test','preflight_diagnostics_test','pigrec_web_preview','realtime_preview_test','web_preview_smoke_test')
# Release 전체를 이동하지 않고 알려진 이름만 선택한다. 사용자가 그 폴더에 둔 녹화 파일은 대상에 포함하지 않는다.
$runtimeNames = @('opencv_world4120.dll','opencv_world4120d.dll','opencv_videoio_ffmpeg4120_64.dll','avcodec-63.dll','avdevice-63.dll','avfilter-12.dll','avformat-63.dll','avutil-61.dll','swresample-7.dll','swscale-10.dll','ffmpeg.exe','ffprobe.exe','go2rtc.exe','WebView2Loader.dll')
foreach ($configuration in @('Release','Debug','RelWithDebInfo','MinSizeRel')) {
    $directory = Join-Path $build $configuration
    if (-not (Test-Path -LiteralPath $directory)) { continue }
    $null = Assert-NoReparsePath $directory
    foreach ($item in @(Get-ChildItem -LiteralPath $directory -File)) {
        if ($item.Name -in $runtimeNames -or ($item.BaseName -in $binaryNames -and $item.Extension -in @('.exe','.pdb','.ilk','.lib','.exp'))) { $paths.Add((Assert-NoReparsePath $item.FullName)) }
    }
}
$plan = @($paths | Sort-Object -Unique | ForEach-Object { [pscustomobject]@{relative=$_.Substring($root.Length + 1);path=$_} })
if ($PlanOnly) { $plan | ConvertTo-Json -Depth 4; return }
if (-not $plan.Count) { Write-Output 'Project build and SDK caches are already clean.'; return }

$rootPrefix = $root + '\'
# 사용 중인 앱/인코더/빌드는 강제 종료하지 않고 초기화를 거부한다. 설치와의 충돌은 프로젝트 mutex로 별도 차단한다.
$busy = @(Get-CimInstance Win32_Process | Where-Object {
    $_.Name -match '^(PigRec|ffmpeg|ffprobe|go2rtc|msedgewebview2|cmake|MSBuild|cl|link|ninja)\.exe$' -and
    (($_.ExecutablePath -and $_.ExecutablePath.StartsWith($rootPrefix,[StringComparison]::OrdinalIgnoreCase)) -or ($_.CommandLine -and $_.CommandLine.IndexOf($root,[StringComparison]::OrdinalIgnoreCase) -ge 0))
})
if ($busy.Count) { throw ('Close PigRec and finish project builds/encoders before resetting: ' + (($busy | ForEach-Object { $_.Name + ' PID ' + $_.ProcessId }) -join ', ')) }

$backup = Assert-NoReparsePath (Join-Path $root ('.pigrec-reset-backups\' + (Get-Date -Format 'yyyyMMdd-HHmmss') + '-' + [guid]::NewGuid().ToString('N')))
New-Item -ItemType Directory -Force -Path $backup | Out-Null
# 이동 예정/완료 항목을 매번 기록한다. 실패 시 이 목록과 백업을 보고 어떤 항목이 원위치로 복구됐는지 확인한다.
$manifestPath = Join-Path $backup 'reset-manifest.json'
$manifest = [ordered]@{version=1;project=$root;created_utc=[DateTime]::UtcNow.ToString('o');status='moving';preserved='recordings, QA, packages, user settings, global dependencies';planned=@($plan.relative);moved=@()}
$manifest | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $manifestPath -Encoding UTF8
$moved = New-Object 'System.Collections.Generic.List[object]'
try {
    foreach ($item in $plan) {
        $source = Assert-NoReparsePath $item.path
        $destination = Assert-ChildPath $backup (Join-Path $backup $item.relative)
        New-Item -ItemType Directory -Force -Path (Split-Path $destination) | Out-Null
        Move-Item -LiteralPath $source -Destination $destination
        $moved.Add([pscustomobject]@{source=$source;destination=$destination;relative=$item.relative})
        $manifest.moved = @($moved | ForEach-Object { $_.relative })
        $manifest | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $manifestPath -Encoding UTF8
    }
    $manifest.status = 'complete'
} catch {
    # 이미 이동한 항목을 역순으로 되돌린다. 원래 위치에 다른 파일이 생겼으면 덮어쓰지 않고 rollback-incomplete로 남긴다.
    $failure = $_
    $manifest.status = 'rollback'
    for ($index = $moved.Count - 1; $index -ge 0; $index--) {
        $item = $moved[$index]
        try {
            if (Test-Path -LiteralPath $item.source) { throw "Rollback target already exists: $($item.source)" }
            Move-Item -LiteralPath (Assert-ChildPath $backup $item.destination) -Destination (Assert-NoReparsePath $item.source)
        } catch { $manifest.status = 'rollback-incomplete'; Write-Warning $_.Exception.Message }
    }
    $manifest | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $manifestPath -Encoding UTF8
    throw "Reset failed; backup/rollback record: $manifestPath. $($failure.Exception.Message)"
}
$manifest | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $manifestPath -Encoding UTF8
Write-Output "Project-only reset completed. Backup: $backup"
Write-Output 'Run install.cmd to inspect the environment, download verified SDKs, rebuild, and launch.'
} finally { Exit-ProjectEnvironmentLock $resetLock }
