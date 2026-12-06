# 인수인계: 프로젝트 전용 FFmpeg 9.1 full shared SDK와 실행 파일의 검증/복구를 담당한다.
# 전역 FFmpeg/PATH를 변경하거나 탐색하지 않는다. 앱과 복원 도구는 빌드 결과 옆의 FFmpeg를 사용한다.
# 버전 변경은 URL/SHA256, DLL 이름, SDK 버전 검사, CMake 복사 목록과 함께 검토해야 한다.
# FFmpeg is pinned and private to this project; no PATH or shared installation changes.
# Load tools/environment.ps1 before using these helpers.
# 인코더/검사 CLI와 로더가 요구하는 shared DLL 목록이다. CMake의 런타임 복사 목록과 일치해야 한다.
function Get-FfmpegRuntimeFiles {
    return @('avcodec-63.dll','avdevice-63.dll','avfilter-12.dll','avformat-63.dll','avutil-61.dll','swresample-7.dll','swscale-10.dll','ffmpeg.exe','ffprobe.exe')
}
# 바이너리 형식/아키텍처 검사이다. 존재한다고 libx264rgb가 실제 동작하는 것은 아니므로 아래 기능 검사도 수행한다.
function Assert-FfmpegRuntime([string]$Bin) {
    foreach ($name in @(Get-FfmpegRuntimeFiles)) { Assert-X64PE (Join-Path $Bin $name) }
}
# 재사용 해시 목록에 헤더·라이브러리·실행 파일·라이선스·원본 설명을 포함한다.
function Get-FfmpegSdkFiles([string]$Sdk) {
    foreach ($directory in @('include','lib','bin')) {
        Get-ChildItem -LiteralPath (Join-Path $Sdk $directory) -File -Recurse -ErrorAction Stop
    }
    Get-Item -LiteralPath (Join-Path $Sdk 'LICENSE')
    Get-Item -LiteralPath (Join-Path $Sdk 'README.txt')
}
# 기대하는 릴리스와 필수 파일이 일치해야 완료 목록을 만들 수 있다.
function Assert-FfmpegSdkStructure([string]$Sdk) {
    foreach ($name in @('include\libavcodec\avcodec.h','include\libavformat\avformat.h','include\libavutil\avutil.h','include\libavutil\ffversion.h','include\libswscale\swscale.h','lib\avcodec.lib','lib\avformat.lib','lib\avutil.lib','lib\swscale.lib','LICENSE','README.txt')) {
        $path = Join-Path $Sdk $name
        if (-not (Test-Path -LiteralPath $path -PathType Leaf) -or (Get-Item -LiteralPath $path).Length -eq 0) { throw "Incomplete FFmpeg SDK: $name" }
    }
    if ((Get-Content -LiteralPath (Join-Path $Sdk 'include\libavutil\ffversion.h') -Raw) -notmatch 'FFMPEG_VERSION\s+"9\.1-full_build-www\.gyan\.dev"') { throw 'FFmpeg SDK must be exactly Gyan 9.1 full shared' }
    Assert-FfmpegRuntime (Join-Path $Sdk 'bin')
}
# 다운로드 해시가 검증된 추출본에 대해 호출한다. 완료 표시는 추출 시작 전에 만들지 않는다.
function Write-FfmpegSdkManifest([string]$Sdk) {
    Assert-FfmpegSdkStructure $Sdk
    $base = [IO.Path]::GetFullPath($Sdk).TrimEnd('\') + '\'
    $files = @(Get-FfmpegSdkFiles $Sdk | ForEach-Object { [pscustomobject]@{file=$_.FullName.Substring($base.Length);sha256=(Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash} })
    $files | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $Sdk '.pigrec-ffmpeg-complete.json') -Encoding UTF8
}
# 완료 목록과 현재 파일 집합을 함께 검사하여 부분 추출/손상을 복구 대상으로 돌린다.
function Assert-FfmpegSdkComplete([string]$Sdk) {
    Assert-FfmpegSdkStructure $Sdk
    $manifest = Join-Path $Sdk '.pigrec-ffmpeg-complete.json'
    $required = @('include\libavutil\ffversion.h','lib\avcodec.lib','lib\avformat.lib','lib\avutil.lib','lib\swscale.lib','LICENSE','README.txt') + @(Get-FfmpegRuntimeFiles | ForEach-Object { 'bin\' + $_ })
    Assert-HashManifest $Sdk $manifest $required
    $recorded = Get-Content -LiteralPath $manifest -Raw | ConvertFrom-Json
    if (@(Get-FfmpegSdkFiles $Sdk).Count -ne @($recorded).Count) { throw 'FFmpeg SDK file inventory changed' }
}
# UI 없는 짧은 버전/인코더 조회용 실행기이다. 실제 장시간 변환 프로세스의 취소/소유권은 C++ ffmpeg_process에서 관리한다.
function Invoke-FfmpegCommand([string]$Executable, [string]$Arguments) {
    Assert-X64PE $Executable
    $proc = New-Object Diagnostics.Process
    $proc.StartInfo.FileName = [IO.Path]::GetFullPath($Executable)
    $proc.StartInfo.Arguments = $Arguments
    $proc.StartInfo.WorkingDirectory = Split-Path ([IO.Path]::GetFullPath($Executable))
    $proc.StartInfo.UseShellExecute = $false
    $proc.StartInfo.CreateNoWindow = $true
    $proc.StartInfo.RedirectStandardOutput = $true
    $proc.StartInfo.RedirectStandardError = $true
    try {
        if (-not $proc.Start()) { throw 'Could not start FFmpeg diagnostic process' }
        $stdout = $proc.StandardOutput.ReadToEndAsync()
        $stderr = $proc.StandardError.ReadToEndAsync()
        $finished = $proc.WaitForExit(10000)
        if (-not $finished) { $proc.Kill(); $proc.WaitForExit() }
        $exitCode = $proc.ExitCode
        $output = $stdout.GetAwaiter().GetResult() + "`n" + $stderr.GetAwaiter().GetResult()
        if (-not $finished) { throw 'FFmpeg diagnostic process timed out' }
        if ($exitCode -ne 0) { throw "FFmpeg diagnostic failed (exit $exitCode): $output" }
        return $output
    } finally { $proc.Dispose() }
}
# 새 손실 H.264에는 libx264/YUV420P, 기존 무손실 세션 처리에는 libx264rgb/BGR24가 필요하다.
# 고정 버전과 두 인코더 기능을 확인하며 실제 프레임/시간축 검증은 별도 앱 시작 진단에서 수행한다.
function Assert-FfmpegCapabilities([string]$Bin) {
    Assert-FfmpegRuntime $Bin
    foreach ($name in @('ffmpeg','ffprobe')) {
        $version = Invoke-FfmpegCommand (Join-Path $Bin ($name + '.exe')) '-version'
        if ($version -notmatch ($name + ' version 9\.1-full_build-www\.gyan\.dev\b')) { throw "Unexpected $name version; use the pinned project package" }
    }
    $encoder = Invoke-FfmpegCommand (Join-Path $Bin 'ffmpeg.exe') '-hide_banner -h encoder=libx264'
    if ($encoder -notmatch 'Encoder libx264\b' -or $encoder -notmatch 'Supported pixel formats:[^\r\n]*\byuv420p\b') { throw 'FFmpeg libx264 with YUV420P support is required for H.264 recording' }
    $legacyEncoder = Invoke-FfmpegCommand (Join-Path $Bin 'ffmpeg.exe') '-hide_banner -h encoder=libx264rgb'
    if ($legacyEncoder -notmatch 'Encoder libx264rgb\b' -or $legacyEncoder -notmatch 'Supported pixel formats:[^\r\n]*\bbgr24\b') { throw 'FFmpeg libx264rgb with BGR24 support is required for legacy lossless session compatibility' }
}
# 완료 SDK 재사용 → 검증된 다운로드 캐시 재추출 → 새 다운로드 순서이다. 설치 전후 전역 패키지는 건드리지 않는다.
# 임시 추출본을 검증한 후 교체하고 이동 실패 시 이전 폴더를 복구한다. 재다운로드를 강제하려면 SDK와 ZIP 캐시가 모두 없어야 한다.
function Install-FfmpegSdk([string]$DependenciesRoot) {
    $deps = Assert-ChildPath $DependenciesRoot (Join-Path $DependenciesRoot 'ffmpeg-9.1')
    $sdk = Join-Path $deps 'ffmpeg-9.1-full_build-shared'
    try { Assert-FfmpegSdkComplete $sdk; Assert-FfmpegCapabilities (Join-Path $sdk 'bin'); return $sdk }
    catch { Write-Host "[FFmpeg cache repair] $($_.Exception.Message)" }
    $null = New-Item -ItemType Directory -Force -Path $deps
    $archive = Join-Path $deps 'ffmpeg-9.1-full_build-shared.zip'
    $expected = 'd010a19b78d5eae62dca8d4c7f195acd56dae8ed6fb85f72821edd9437da2898'
    $url = 'https://github.com/GyanD/codexffmpeg/releases/download/9.1/ffmpeg-9.1-full_build-shared.zip'
    if (-not (Test-Path -LiteralPath $archive) -or (Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne $expected) {
        Write-Host '[Download] FFmpeg 9.1 full shared (fixed SHA256)'
        $partial = Assert-ChildPath $deps (Join-Path $deps ('download-' + [guid]::NewGuid().ToString('N') + '.partial'))
        try {
            $ProgressPreference = 'SilentlyContinue'
            Invoke-WebRequest -Uri $url -OutFile $partial -UseBasicParsing -ErrorAction Stop
            if ((Get-FileHash -LiteralPath $partial -Algorithm SHA256).Hash -ne $expected) { throw 'FFmpeg archive SHA256 mismatch' }
            Move-Item -LiteralPath $partial -Destination (Assert-ChildPath $deps $archive) -Force
        } finally { if (Test-Path -LiteralPath $partial) { Remove-Item -LiteralPath (Assert-ChildPath $deps $partial) -Force } }
    } else { Write-Host '[Reuse] Verified FFmpeg download cache' }
    Import-Module (Join-Path $PSHOME 'Modules\Microsoft.PowerShell.Archive\Microsoft.PowerShell.Archive.psd1') -Force -ErrorAction Stop
    $stage = Assert-ChildPath $deps (Join-Path $deps ('stage-' + [guid]::NewGuid().ToString('N')))
    $backup = $null
    try {
        Expand-Archive -LiteralPath $archive -DestinationPath $stage
        $stagedSdk = Assert-ChildPath $stage (Join-Path $stage 'ffmpeg-9.1-full_build-shared')
        Write-FfmpegSdkManifest $stagedSdk
        Assert-FfmpegSdkComplete $stagedSdk
        Assert-FfmpegCapabilities (Join-Path $stagedSdk 'bin')
        $destination = Assert-ChildPath $deps $sdk
        if (Test-Path -LiteralPath $destination) {
            $backup = Assert-ChildPath $deps (Join-Path $deps ('previous-' + [guid]::NewGuid().ToString('N')))
            Move-Item -LiteralPath $destination -Destination $backup
        }
        try { Move-Item -LiteralPath $stagedSdk -Destination $destination }
        catch { if ($backup -and -not (Test-Path -LiteralPath $destination)) { Move-Item -LiteralPath $backup -Destination $destination; $backup = $null }; throw }
        Assert-FfmpegSdkComplete $sdk
        if ($backup) { Remove-Item -LiteralPath (Assert-ChildPath $deps $backup) -Recurse -Force }
        return $sdk
    } finally { if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath (Assert-ChildPath $deps $stage) -Recurse -Force } }
}
