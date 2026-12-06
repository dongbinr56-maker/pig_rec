# 인수인계: 소스 전용 내보내기의 허용 범위와 CMD 인수/아키텍처/종료 코드 전달을 검사한다.
# 실제 install.cmd 파일을 실행하지만 fixture의 setup.ps1은 즉시 종료하는 가짜 구현이다. 제품 설치/빌드/카메라 실행은 하지 않는다.
#requires -Version 5.1
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot
. (Join-Path $projectRoot 'tools\environment.ps1')
$scratch = Join-Path ([IO.Path]::GetTempPath()) ('PigRec-delivery-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $scratch | Out-Null
$checks = 0
function Need([bool]$Condition,[string]$Message) { if (-not $Condition) { throw $Message }; $script:checks++ }
# 작업 디렉터리를 런처 폴더와 다르게 하고 한글/공백/& 경로도 사용한다. 실패 시 pause는 테스트 프로세스 환경에서만 끈다.
function Run-Launcher([string]$Launcher,[int]$ExpectedExit) {
    $start = New-Object Diagnostics.ProcessStartInfo
    $start.FileName = Join-Path $env:SystemRoot 'System32\cmd.exe'
    $start.Arguments = '/d /c ""' + $Launcher + '" -NoLaunch -WithTests"'
    $start.WorkingDirectory = $scratch
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    $start.EnvironmentVariables['PIGREC_NONINTERACTIVE'] = '1'
    $process = New-Object Diagnostics.Process
    try {
        $process.StartInfo = $start
        Need ($process.Start()) 'Could not start launcher fixture'
        $stdout = $process.StandardOutput.ReadToEndAsync(); $stderr = $process.StandardError.ReadToEndAsync()
        if (-not $process.WaitForExit(20000)) { $process.Kill(); throw 'Launcher fixture timed out' }
        $process.WaitForExit()
        Need ($process.ExitCode -eq $ExpectedExit) ('Launcher exit mismatch: ' + $stdout.Result + $stderr.Result)
    } finally { $process.Dispose() }
}
try {
    # 내보낸 파일 목록과 해시를 확인한다. 기존 목적지 덮어쓰기를 거부하고 개인 설정/빌드/의존성/녹화를 포함하지 않아야 한다.
    $delivery = Join-Path $scratch 'source folder'
    & (Join-Path $projectRoot 'tools\package.ps1') -OutputDirectory $delivery
    Need (Test-Path -LiteralPath (Join-Path $delivery 'install.cmd')) 'Canonical installer is missing'
    Need (Test-Path -LiteralPath (Join-Path $delivery 'src\main.cpp')) 'C++ source is missing'
    Need (Test-Path -LiteralPath (Join-Path $delivery 'tools\bootstrap.ps1')) 'Online bootstrap helper is missing'
    $forbidden = @(Get-ChildItem -LiteralPath $delivery -Recurse -File | Where-Object { $_.Extension -in @('.exe','.dll','.lib','.zip','.7z','.pdb','.obj','.mp4','.mkv') })
    Need ($forbidden.Count -eq 0) 'Source folder contains a dependency or recording'
    foreach ($name in @('build','.git','.pigrec-reset-backups','config.ini','config.yaml')) { Need (-not (Test-Path -LiteralPath (Join-Path $delivery $name))) "Unexpected generated/personal path: $name" }
    $required = @('install.cmd','setup.ps1','CMakeLists.txt','src\main.cpp','tools\bootstrap.ps1',
        'src\h264_archive.cpp','src\h264_archive.h','src\archive_dispatch.cpp','src\archive_dispatch.h',
        'docs\README.md','docs\note\architecture.md','docs\note\08-h264-bitrate-and-hourly-layout.md')
    # 문서 수를 고정하지 않고 현재 자체 Markdown 전체와 새 코덱 소스가 전달/해시 검증되는지 확인한다.
    $documents = @(Get-ChildItem -LiteralPath (Join-Path $projectRoot 'docs') -Recurse -File -Filter '*.md')
    $required += @($documents | ForEach-Object { $_.FullName.Substring($projectRoot.Length + 1) })
    $required = @($required | Sort-Object -Unique)
    Assert-HashManifest $delivery (Join-Path $delivery 'SOURCE-SHA256.json') $required
    $checks++
    $mismatched = @($required | Where-Object {
        (Get-FileHash -LiteralPath (Join-Path $projectRoot $_) -Algorithm SHA256).Hash -ne
        (Get-FileHash -LiteralPath (Join-Path $delivery $_) -Algorithm SHA256).Hash
    })
    Need ($mismatched.Count -eq 0) 'Delivered documentation/source bytes differ from their first-party originals'
    $manifestNames = @(Get-Content -LiteralPath (Join-Path $delivery 'SOURCE-SHA256.json') -Raw | ConvertFrom-Json | ForEach-Object { $_.file })
    Need (@($manifestNames | Where-Object { $_ -match '^(build|dist|\.pigrec-reset-backups)[\\/]' }).Count -eq 0) 'Local evidence or generated artifacts entered the source manifest'
    $rejected = $false
    try { & (Join-Path $projectRoot 'tools\package.ps1') -OutputDirectory $delivery | Out-Null } catch { $rejected = $true }
    Need $rejected 'Exporter overwrote an existing destination'
    $fixture = Join-Path $scratch ([string][char]0xAD50 + [char]0xC218 + ' laptop & spaces')
    New-Item -ItemType Directory -Path $fixture | Out-Null
    foreach ($name in @('install.cmd','Start-PigRec.cmd')) { Copy-Item -LiteralPath (Join-Path $projectRoot $name) -Destination $fixture }
    # 가짜 setup은 스위치와 64비트 실행 여부를 검사하고 17 또는 0을 반환한다. 런처가 그 코드를 그대로 전달해야 한다.
    $fake = 'param([switch]$NoLaunch,[switch]$WithTests); if (-not $NoLaunch -or -not $WithTests -or -not [Environment]::Is64BitProcess) { exit 91 }; exit 17'
    [IO.File]::WriteAllText((Join-Path $fixture 'setup.ps1'),$fake)
    Run-Launcher (Join-Path $fixture 'install.cmd') 17
    Run-Launcher (Join-Path $fixture 'Start-PigRec.cmd') 17
    [IO.File]::WriteAllText((Join-Path $fixture 'setup.ps1'),($fake -replace 'exit 17','exit 0'))
    Run-Launcher (Join-Path $fixture 'install.cmd') 0
    Write-Output "PASS: $checks online-delivery/launcher checks"
} finally {
    # Only this test's independently created, absolute temporary directory is removed.
    if ($scratch.StartsWith([IO.Path]::GetTempPath(),[StringComparison]::OrdinalIgnoreCase) -and (Split-Path $scratch -Leaf) -like 'PigRec-delivery-*') {
        Remove-Item -LiteralPath $scratch -Recurse -Force
    }
}
