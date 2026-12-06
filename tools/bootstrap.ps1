# 인수인계: 시스템 선수 조건과 설치 상태 보고서의 공통 구현이다. 이 파일을 dot-source하는 것만으로 설치하지 않는다.
# Microsoft 설치기는 공식 VS 17 URL과 Authenticode 게시자로 확인한다. 이 URL은 서비스 업데이트에 따라 바뀌며 SDK처럼 고정 SHA256은 아니다.
# OpenCV/FFmpeg의 고정 버전·해시 처리는 다른 파일에 있다. 전역 VS/런타임을 제거하는 코드는 없다.
# 서명 유효성과 인증서 조직을 함께 판정하는 순수 부분이다. 테스트 객체만으로 실제 다운로드의 신뢰 체인을 검증한 것은 아니다.
function Test-MicrosoftSignatureInfo($Signature) {
    return $Signature -and [string]$Signature.Status -eq 'Valid' -and $Signature.SignerCertificate -and
        [string]$Signature.SignerCertificate.Subject -match '(^|,\s*)O=Microsoft Corporation(,|$)'
}
# 실행 직전에 실제 파일의 Authenticode 결과를 다시 검사한다. 파일 이름이나 URL만 보고 실행하지 않는다.
function Assert-MicrosoftInstaller([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { throw "Missing Microsoft installer: $Path" }
    if (-not (Test-MicrosoftSignatureInfo (Get-AuthenticodeSignature -LiteralPath $Path))) { throw "Microsoft installer signature verification failed: $Path" }
}
# 필요한 구성요소가 없을 때만 호출한다. 다운로드는 고유 임시 파일로 받고 검증 후 프로젝트 캐시에 놓는다.
function Get-MicrosoftInstaller([ValidateSet('vcredist','buildtools')][string]$Name, [string]$CacheRoot) {
    $urls = @{vcredist='https://aka.ms/vs/17/release/vc_redist.x64.exe';buildtools='https://aka.ms/vs/17/release/vs_BuildTools.exe'}
    $names = @{vcredist='vc_redist.x64.exe';buildtools='vs_BuildTools.exe'}
    New-Item -ItemType Directory -Force -Path $CacheRoot | Out-Null
    $destination = Assert-ChildPath $CacheRoot (Join-Path $CacheRoot $names[$Name])
    $partial = Assert-ChildPath $CacheRoot (Join-Path $CacheRoot ('download-' + [guid]::NewGuid().ToString('N') + '.exe'))
    try {
        $ProgressPreference = 'SilentlyContinue'
        Invoke-WebRequest -UseBasicParsing -Uri $urls[$Name] -OutFile $partial -ErrorAction Stop
        Assert-MicrosoftInstaller $partial
        Move-Item -LiteralPath $partial -Destination $destination -Force
        return $destination
    } finally { if (Test-Path -LiteralPath $partial) { Remove-Item -LiteralPath (Assert-ChildPath $CacheRoot $partial) -Force } }
}
# Windows 관리자 승인 절차를 사용하고 직접 프로세스 종료 코드를 회수한다. 자동 재시작 금지 옵션은 각 호출부가 전달한다.
# VS Installer의 작업 디렉터리를 설치기 자체 폴더와 분리한다. 설치 도중 사용자의 OS 승인/네트워크 대기가 발생할 수 있다.
function Invoke-SetupProcess([string]$Executable, [string]$Arguments, [switch]$Elevate) {
    $process = New-Object Diagnostics.Process
    $process.StartInfo.FileName = [IO.Path]::GetFullPath($Executable)
    $process.StartInfo.Arguments = $Arguments
    # VS setup.exe must be started outside its own installation directory.
    $process.StartInfo.WorkingDirectory = [IO.Path]::GetTempPath()
    $process.StartInfo.UseShellExecute = $true
    $process.StartInfo.WindowStyle = [Diagnostics.ProcessWindowStyle]::Hidden
    if ($Elevate) {
        $principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
        if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { $process.StartInfo.Verb = 'runas' }
    }
    try {
        if (-not $process.Start()) { throw "Could not start installer: $Executable" }
        while (-not $process.WaitForExit(1000)) { }
        return $process.ExitCode
    } finally { $process.Dispose() }
}
# 3010/1641은 재시작이 필요한 결과이므로 일반 성공으로 처리하지 않는다. 1638 허용은 런타임 호출부의 설치 상태 재검사와 함께 사용한다.
function Assert-InstallerExit([int]$ExitCode, [string]$Name, [int[]]$Accepted = @(0)) {
    if ($ExitCode -in @(3010,1641)) {
        $error = New-Object InvalidOperationException("$Name requires a Windows restart. Restart Windows, then run install.cmd again; setup has not reported readiness.")
        $error.Data['RebootRequired'] = $true
        throw $error
    }
    if ($ExitCode -notin $Accepted) { throw "$Name installer failed (exit $ExitCode). Check Windows elevation/installer prompts and the setup log before retrying." }
}
# VS 2022 범위에서 C++ 도구가 설치된 인스턴스만 찾는다. VS 2026을 자동으로 선택하는 탐색이 아니다.
function Find-PigRecVisualStudio([string]$VsWhere) {
    if (Test-Path -LiteralPath $VsWhere) {
        & $VsWhere -latest -products '*' -version '[17.0,18.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    }
}
# VS 2022 생성기는 CMake 3.21 이상이 필요하다. 단순 파일 존재만으로 준비 상태를 판단하지 않는다.
function Test-CmakeVersionText([string]$Output) {
    if ($Output -notmatch '(?m)^cmake version (\d+\.\d+\.\d+)\b') { return $false }
    return [version]$Matches[1] -ge [version]'3.21.0'
}
# 실제 --version 호출이 성공해야 한다. 오래되거나 손상된 PATH CMake가 있으면 호출자가 VS CMake 구성요소 복구로 전환한다.
function Test-CmakeReady([string]$Path) {
    if (-not $Path -or -not (Test-Path -LiteralPath $Path -PathType Leaf)) { return $false }
    $process = New-Object Diagnostics.Process
    $process.StartInfo.FileName = [IO.Path]::GetFullPath($Path)
    $process.StartInfo.Arguments = '--version'
    $process.StartInfo.UseShellExecute = $false
    $process.StartInfo.CreateNoWindow = $true
    $process.StartInfo.RedirectStandardOutput = $true
    $process.StartInfo.RedirectStandardError = $true
    try {
        if (-not $process.Start()) { return $false }
        $stdout = $process.StandardOutput.ReadToEndAsync(); $stderr = $process.StandardError.ReadToEndAsync()
        if (-not $process.WaitForExit(10000)) { $process.Kill(); $process.WaitForExit(); return $false }
        $output = $stdout.GetAwaiter().GetResult(); $null = $stderr.GetAwaiter().GetResult()
        return $process.ExitCode -eq 0 -and (Test-CmakeVersionText $output)
    } catch { return $false } finally { $process.Dispose() }
}
# 버전 디렉터리를 섞지 않고 하나의 완전한 SDK를 선택한다. 더 최신인 불완전한 SDK보다 완전한 이전 버전을 선택할 수 있다.
function Find-CompleteWindowsSdk([string]$SdkRoot) {
    $includes = Join-Path $SdkRoot 'Include'
    if (-not (Test-Path -LiteralPath $includes -PathType Container)) { return $null }
    $versions = @(Get-ChildItem -LiteralPath $includes -Directory | Where-Object { $_.Name -match '^10\.0\.\d+\.\d+$' } | Sort-Object { [version]$_.Name } -Descending)
    foreach ($version in $versions) {
        $v = $version.Name
        $files = @("Include\$v\um\Windows.h","Include\$v\um\dshow.h","Include\$v\shared\windef.h","Include\$v\shared\sdkddkver.h","Include\$v\ucrt\stdio.h","Lib\$v\um\x64\kernel32.lib","Lib\$v\um\x64\user32.lib","Lib\$v\um\x64\gdi32.lib","Lib\$v\um\x64\comdlg32.lib","Lib\$v\um\x64\comctl32.lib","Lib\$v\um\x64\ole32.lib","Lib\$v\um\x64\oleaut32.lib","Lib\$v\um\x64\bcrypt.lib","Lib\$v\um\x64\strmiids.lib","Lib\$v\um\x64\mfplat.lib","Lib\$v\ucrt\x64\ucrt.lib","bin\$v\x64\rc.exe","bin\$v\x64\mt.exe")
        $complete = $true
        foreach ($relative in $files) {
            $path = Join-Path $SdkRoot $relative
            if (-not (Test-Path -LiteralPath $path -PathType Leaf) -or (Get-Item -LiteralPath $path).Length -eq 0) { $complete = $false; break }
        }
        if ($complete) { return [pscustomobject]@{version=$v;root=[IO.Path]::GetFullPath($SdkRoot)} }
    }
    return $null
}
# 보고서가 반쯤 기록된 채 읽히지 않도록 같은 디렉터리의 임시 파일을 완성한 뒤 교체한다.
# NullString은 WinPS 5.1이 일반 $null을 빈 문자열로 바꾸는 File.Replace 인수 문제를 피하기 위한 것이다.
function Write-AtomicJson([string]$Path, $Value) {
    $directory = Split-Path ([IO.Path]::GetFullPath($Path))
    New-Item -ItemType Directory -Force -Path $directory | Out-Null
    $temporary = Assert-ChildPath $directory (Join-Path $directory ('report-' + [guid]::NewGuid().ToString('N') + '.tmp'))
    try {
        [IO.File]::WriteAllText($temporary, ($Value | ConvertTo-Json -Depth 8), [Text.UTF8Encoding]::new($true))
        if (Test-Path -LiteralPath $Path) { [IO.File]::Replace($temporary, [IO.Path]::GetFullPath($Path), [System.Management.Automation.Language.NullString]::Value) }
        else { [IO.File]::Move($temporary, [IO.Path]::GetFullPath($Path)) }
    } finally { if (Test-Path -LiteralPath $temporary) { Remove-Item -LiteralPath (Assert-ChildPath $directory $temporary) -Force } }
}
# 시도별 install-report와 최신 environment.json을 같이 갱신한다. 최신 보고서는 마지막 시도의 상태이며 사용자 촬영 설정과 별개다.
function Write-SetupReport($Report, [string]$StateDirectory) {
    $Report.checked_utc = [DateTime]::UtcNow.ToString('o')
    Write-AtomicJson (Join-Path $StateDirectory ('install-report-' + $Report.attempt_id + '.json')) $Report
    Write-AtomicJson (Join-Path $StateDirectory 'environment.json') $Report
}
# 진행 번호/이름을 화면과 보고서에 동시에 반영한다. 단계 진입 자체가 준비 완료를 의미하지는 않는다.
function Set-SetupStage($Report, [string]$StateDirectory, [int]$Number, [string]$Phase, [string]$Label) {
    $Report.phase = $Phase
    $Report.stage = $Number
    Write-Host "[$Number/8] $Label"
    Write-SetupReport $Report $StateDirectory
}
# before는 최초 검사 상태, action은 이번 처리 결과이다. 동일 항목의 preparing/installing 상태를 최종 결과로 갱신할 수 있다.
function Add-SetupComponent($Report, [string]$Name, [string]$Before, [string]$Action, [string]$Version = '', [string]$Path = '') {
    $Report.components = @($Report.components | Where-Object { $_.name -ne $Name }) + [pscustomobject]@{name=$Name;before=$Before;action=$Action;version=$Version;path=$Path}
    if ($Before -ne 'ready' -and $Report.missing_at_start -notcontains $Name) { $Report.missing_at_start += $Name }
}
