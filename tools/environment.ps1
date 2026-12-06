# 인수인계: 설치기·배포기·테스트가 공유하는 검사 및 진단 함수 모음이다.
# Assert 계열은 실패를 예외로 전달한다. Invoke-PigRecSelfTest만 진단 폴더를 만들고 별도 프로세스를 실행한다.
# 현재 PowerShell에 맞는 기본 모듈을 불러오는 것은 프로세스 내부 조치이며 시스템 실행 정책을 바꾸지 않는다.
# Pure validators are deliberately separate from installation side effects.
# CTest launched by PowerShell 7 can pass its module search path to Windows
# PowerShell 5.1. Prefer this process's own inbox modules, never a PS7 module.
$env:PSModulePath = (Join-Path $PSHOME 'Modules') + ';' + $env:PSModulePath
foreach ($module in @('Microsoft.PowerShell.Utility','Microsoft.PowerShell.Management','Microsoft.PowerShell.Security')) {
    Import-Module (Join-Path $PSHOME ('Modules\' + $module + '\' + $module + '.psd1')) -Force -ErrorAction Stop
}
# 프로젝트 절대 경로를 이름으로 만든 세션 로컬 mutex이다. 다른 프로젝트의 설치와 동일 프로젝트의 중복 실행을 구분한다.
function Enter-ProjectEnvironmentLock([string]$ProjectRoot) {
    $path = [IO.Path]::GetFullPath($ProjectRoot).TrimEnd('\').ToLowerInvariant()
    $sha = [Security.Cryptography.SHA256]::Create()
    try { $key = [BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($path))).Replace('-','') }
    finally { $sha.Dispose() }
    $mutex = [Threading.Mutex]::new($false, ('Local\PigRec.Environment.' + $key))
    try {
        $owned = $false
        try { $owned = $mutex.WaitOne(0) } catch [Threading.AbandonedMutexException] { $owned = $true }
        if (-not $owned) { throw 'Another PigRec setup/reset is using this project. Wait for it to finish, then retry.' }
        return $mutex
    } catch { $mutex.Dispose(); throw }
}
# 잠금 소유자가 finally에서 호출한다. 보유한 핸들을 닫아 다음 설치/초기화가 진행되게 한다.
function Exit-ProjectEnvironmentLock($Mutex) {
    if ($Mutex) { try { $Mutex.ReleaseMutex() } finally { $Mutex.Dispose() } }
}
# 정규화한 경로가 지정 루트 아래인지 검사한다. 이 함수만으로 junction/symlink 대상까지 검증하는 것은 아니다.
function Assert-ChildPath([string]$Root, [string]$Path) {
    $base = [IO.Path]::GetFullPath($Root).TrimEnd('\') + '\'
    $full = [IO.Path]::GetFullPath($Path)
    if (-not $full.StartsWith($base, [StringComparison]::OrdinalIgnoreCase)) { throw "Path outside expected root: $full" }
    return $full
}
# MZ/PE 서명과 AMD64·PE32+ 헤더를 검사한다. 실제 DLL 로딩/코덱 동작은 별도 진단이 담당한다.
function Assert-X64PE([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { throw "Missing binary: $Path" }
    $stream = [IO.File]::OpenRead($Path)
    $reader = New-Object IO.BinaryReader($stream)
    try {
        if ($stream.Length -lt 256 -or $reader.ReadUInt16() -ne 0x5A4D) { throw "Invalid PE binary: $Path" }
        $stream.Position = 0x3C
        $offset = $reader.ReadInt32()
        if ($offset -lt 64 -or $offset -gt $stream.Length - 26) { throw "Invalid PE header: $Path" }
        $stream.Position = $offset
        if ($reader.ReadUInt32() -ne 0x4550 -or $reader.ReadUInt16() -ne 0x8664) { throw "Expected x64 PE binary: $Path" }
        $stream.Position = $offset + 24
        if ($reader.ReadUInt16() -ne 0x20B) { throw "Expected PE32+ binary: $Path" }
    } finally { $reader.Dispose(); $stream.Dispose() }
}
# 각 상대 경로의 해시와 필수 항목을 확인하며 중복·경로 이탈을 거부한다. 이 목록 자체는 코드 서명 체계가 아니다.
function Assert-HashManifest([string]$Root, [string]$ManifestPath, [string[]]$Required = @()) {
    if (-not (Test-Path -LiteralPath $ManifestPath -PathType Leaf)) { throw "Missing integrity manifest: $ManifestPath" }
    $items = Get-Content -LiteralPath $ManifestPath -Raw | ConvertFrom-Json
    if (-not @($items).Count) { throw 'Empty integrity manifest' }
    $seen = @{}
    foreach ($entry in $items) {
        if (-not $entry.file -or $entry.sha256 -notmatch '^[0-9A-Fa-f]{64}$' -or $seen.ContainsKey($entry.file)) { throw 'Invalid integrity manifest entry' }
        $full = Assert-ChildPath $Root (Join-Path $Root $entry.file)
        if (-not (Test-Path -LiteralPath $full -PathType Leaf) -or (Get-FileHash -LiteralPath $full -Algorithm SHA256).Hash -ne $entry.sha256) { throw "Integrity check failed: $($entry.file). Re-extract the original package." }
        $seen[$entry.file] = $true
    }
    foreach ($file in $Required) { if (-not $seen.ContainsKey($file)) { throw "Manifest omits required file: $file" } }
}
# OpenCV 완료 목록의 범위: 헤더, x64 import library/DLL, CMake 설정이다. 재사용 시 같은 범위를 다시 검사한다.
function Get-SdkFiles([string]$Sdk) {
    $list = @()
    foreach ($dir in @('include', 'x64\vc16\lib', 'x64\vc16\bin')) {
        $list += @(Get-ChildItem -LiteralPath (Join-Path $Sdk $dir) -File -Recurse -ErrorAction Stop)
    }
    $list += Get-Item -LiteralPath (Join-Path $Sdk 'OpenCVConfig.cmake')
    $list += Get-Item -LiteralPath (Join-Path $Sdk 'OpenCVConfig-version.cmake')
    return $list
}
# OpenCV 4.12.0에 필요한 파일과 버전 정의를 확인한다. 다운로드 해시 검증은 호출자가 먼저 수행해야 한다.
function Assert-SdkStructure([string]$Sdk) {
    foreach ($file in @('OpenCVConfig.cmake','OpenCVConfig-version.cmake','include\opencv2\opencv.hpp','include\opencv2\core\version.hpp','include\opencv2\videoio.hpp','include\opencv2\imgproc.hpp','x64\vc16\lib\opencv_world4120.lib','x64\vc16\lib\OpenCVConfig.cmake','x64\vc16\lib\OpenCVModules-release.cmake','x64\vc16\bin\opencv_world4120.dll','x64\vc16\bin\opencv_videoio_ffmpeg4120_64.dll')) {
        $full = Join-Path $Sdk $file
        if (-not (Test-Path -LiteralPath $full -PathType Leaf) -or (Get-Item -LiteralPath $full).Length -eq 0) { throw "Incomplete OpenCV SDK: $file" }
    }
    $version = Get-Content -LiteralPath (Join-Path $Sdk 'include\opencv2\core\version.hpp') -Raw
    foreach ($pattern in @('CV_VERSION_MAJOR\s+4\b','CV_VERSION_MINOR\s+12\b','CV_VERSION_REVISION\s+0\b')) { if ($version -notmatch $pattern) { throw 'OpenCV SDK must be exactly 4.12.0' } }
    Assert-X64PE (Join-Path $Sdk 'x64\vc16\bin\opencv_world4120.dll')
    Assert-X64PE (Join-Path $Sdk 'x64\vc16\bin\opencv_videoio_ffmpeg4120_64.dll')
}
# 고정 배포 파일의 검증된 추출 결과에만 완료 목록을 만든다. 임의로 손상된 캐시를 정상화하는 용도로 호출하지 않는다.
function Write-SdkManifest([string]$Sdk) {
    Assert-SdkStructure $Sdk
    $base = [IO.Path]::GetFullPath($Sdk).TrimEnd('\') + '\'
    $files = @(Get-SdkFiles $Sdk | ForEach-Object { [pscustomobject]@{file=$_.FullName.Substring($base.Length);sha256=(Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash} })
    $files | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $Sdk '.pigrec-sdk-complete.json') -Encoding UTF8
}
# 파일별 해시뿐 아니라 목록 개수도 비교하여 추출 중단·삭제·추가·변경된 SDK를 재사용하지 않게 한다.
function Assert-SdkComplete([string]$Sdk) {
    Assert-SdkStructure $Sdk
    $manifest = Join-Path $Sdk '.pigrec-sdk-complete.json'
    Assert-HashManifest $Sdk $manifest @('OpenCVConfig.cmake','include\opencv2\core\version.hpp','x64\vc16\lib\opencv_world4120.lib','x64\vc16\bin\opencv_world4120.dll','x64\vc16\bin\opencv_videoio_ffmpeg4120_64.dll')
    $recorded = Get-Content -LiteralPath $manifest -Raw | ConvertFrom-Json
    if (@(Get-SdkFiles $Sdk).Count -ne @($recorded).Count) { throw 'OpenCV SDK file inventory changed' }
}
# 레지스트리 설치 표시와 최소 전체 버전을 함께 확인한다. major/minor만 비교하면 오래된 빌드를 놓칠 수 있다.
function Test-RuntimeVersion($Runtime, [version]$Minimum = [version]'14.44.35112.0') {
    if (-not $Runtime -or $Runtime.Installed -ne 1) { return $false }
    try { return ([version]([string]$Runtime.Version).TrimStart('v','V')) -ge $Minimum } catch { return $false }
}
# 필수 Windows Media Foundation DLL의 존재 검사이다. Windows 기능 설치/복구 자체는 setup.ps1의 역할이다.
function Get-MissingMediaFiles([string]$SystemDirectory) {
    return @(@('MFPlat.dll','MF.dll','MFReadWrite.dll') | Where-Object { -not (Test-Path -LiteralPath (Join-Path $SystemDirectory $_) -PathType Leaf) })
}
# ok=true만으로 이전 실행 파일이나 부분 진단을 준비 완료로 인정하지 않는다.
# 새 직접 H264의 저장/디코딩/PNG 내보내기와 구형 무손실 복원을 모두 확인한다.
function Assert-PigRecSelfTestResult($Result) {
    if ($null -eq $Result -or $Result.ok -ne $true -or $Result.schema_version -ne 4 -or
        $Result.recording_codec -cne 'H264' -or $Result.target_bitrate_mbps -ne 100 -or
        $Result.pixel_lossless -ne $false -or $Result.recording_pipeline -cne 'direct_h264' -or
        $Result.h264_no_staging_video -ne $true -or $Result.post_stop_reencode -ne $false) {
        throw 'Startup diagnostic did not verify the current direct H.264 recording contract'
    }
    foreach ($name in @('decoded_frames','h264_verified_frames','h264_decoded_frames','h264_exported_frames','legacy_decoded_frames','legacy_lossless_verified_frames','lossless_verified_frames')) {
        if ($Result.$name -ne 3) { throw "Startup diagnostic frame validation failed: $name" }
    }
}
# 호출자가 지정한 상태 폴더 아래의 고유 scratch만 사용한다. 종료 코드와 전체 self-test.json 계약을 함께 확인한다.
# 프로세스 핸들을 직접 보유하여 WinPS 5.1의 빠른 종료 후 ExitCode 누락을 피한다. 시간 초과 시 자신이 시작한 프로세스만 종료한다.
# 진단 파일은 문제 분석을 위해 남긴다. 깊은 경로는 Windows 길이 제한에 걸릴 수 있으므로 테스트에서는 짧은 TEMP 경로를 사용한다.
function Invoke-PigRecSelfTest([string]$Executable, [string]$StateDirectory) {
    Assert-X64PE $Executable
    $scratch = Join-Path $StateDirectory ('diagnostics\self-test-' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Force -Path $scratch | Out-Null
    $probe = Join-Path $scratch 'probe'
    New-Item -ItemType Directory -Path $probe | Out-Null
    # Own the process handle from Start through ExitCode retrieval. Start-Process
    # -PassThru can lose ExitCode on Windows PowerShell 5.1 after a fast exit.
    $proc = New-Object Diagnostics.Process
    $proc.StartInfo.FileName = [IO.Path]::GetFullPath($Executable)
    $proc.StartInfo.Arguments = '--self-test "{0}"' -f $probe
    $proc.StartInfo.WorkingDirectory = Split-Path ([IO.Path]::GetFullPath($Executable))
    $proc.StartInfo.UseShellExecute = $false
    $proc.StartInfo.CreateNoWindow = $true
    $proc.StartInfo.RedirectStandardOutput = $true
    $proc.StartInfo.RedirectStandardError = $true
    try {
        if (-not $proc.Start()) { throw 'Could not start the diagnostic process' }
        $stdout = $proc.StandardOutput.ReadToEndAsync()
        $stderr = $proc.StandardError.ReadToEndAsync()
        $finished = $proc.WaitForExit(30000)
        if (-not $finished) { $proc.Kill(); $proc.WaitForExit() }
        $exitCode = $proc.ExitCode
        $outputText = $stdout.GetAwaiter().GetResult()
        $errorText = $stderr.GetAwaiter().GetResult()
        [IO.File]::WriteAllText((Join-Path $scratch 'stdout.txt'), $outputText)
        [IO.File]::WriteAllText((Join-Path $scratch 'stderr.txt'), $errorText)
        if (-not $finished) { throw "Startup self-test timed out. Diagnostic files: $scratch" }
        if ($exitCode -ne 0) {
            $detail = $errorText.Trim()
            if ($detail.Length -gt 1500) { $detail = $detail.Substring($detail.Length - 1500) }
            throw "Startup self-test failed (exit $exitCode): $detail. Diagnostic files: $scratch"
        }
    } finally { $proc.Dispose() }
    $report = Join-Path $probe 'self-test.json'
    if (-not (Test-Path -LiteralPath $report -PathType Leaf)) { throw "Startup self-test report missing: $report" }
    $result = Get-Content -LiteralPath $report -Raw | ConvertFrom-Json
    try { Assert-PigRecSelfTestResult $result } catch { throw "Startup self-test reported an incomplete/invalid result: $report. $($_.Exception.Message)" }
    return $report
}
