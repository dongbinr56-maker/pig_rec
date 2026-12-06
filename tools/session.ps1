# 인수인계: Archive/Restore CMD가 공유하는 운영용 런처이다. 실행 전에 setup.ps1 -NoLaunch로 환경을 준비한다.
# 따라서 이 도구도 의존성 설치/빌드를 유발할 수 있다. 환경을 비운 상태를 보존하려는 점검에서는 실행하지 않는다.
# Archive는 보존된 원본에서 변환을 재개하고, Restore는 별도 출력 폴더에 복원한다. 핵심 검증/작업 규칙은 C++ CLI가 담당한다.
#requires -Version 5.1
param(
    [Parameter(Mandatory=$true)][ValidateSet('Archive','Restore')][string]$Action,
    [string]$Session,
    [string]$OutputDirectory
)
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot
try {
    & (Join-Path $projectRoot 'setup.ps1') -NoLaunch
    # 소스에서는 방금 준비한 build/Release를 사용한다. 프로젝트 루트에 우연히 남은 과거 EXE를 선택하지 않는다.
    $sourceProject = (Test-Path -LiteralPath (Join-Path $projectRoot 'CMakeLists.txt')) -and (Test-Path -LiteralPath (Join-Path $projectRoot 'src\main.cpp'))
    $program = if ($sourceProject) { Join-Path $projectRoot 'build\Release\PigRec.exe' } else { Join-Path $projectRoot 'PigRec.exe' }
    if (-not (Test-Path -LiteralPath $program -PathType Leaf)) { throw "Prepared executable is missing: $program" }
    # 인수를 생략한 사용자의 폴더 선택 UI이다. 자동 검증에서는 Session/OutputDirectory를 전달하여 대화상자를 피한다.
    function Select-SessionFolder([string]$Description) {
        Add-Type -AssemblyName System.Windows.Forms
        $dialog = New-Object System.Windows.Forms.FolderBrowserDialog
        try {
            $dialog.Description = $Description
            $dialog.ShowNewFolderButton = $true
            if ($dialog.ShowDialog() -ne [System.Windows.Forms.DialogResult]::OK) { throw 'Folder selection cancelled.' }
            return $dialog.SelectedPath
        } finally { $dialog.Dispose() }
    }
    if (-not $Session) { $Session = Select-SessionFolder 'Select the recording-* session folder.' }
    $Session = (Resolve-Path -LiteralPath $Session).ProviderPath
    if (-not (Test-Path -LiteralPath (Join-Path $Session 'blackbox.jsonl'))) { throw 'Select a recording-* session containing blackbox.jsonl.' }
    # 단순 폴더가 아니라 blackbox.jsonl이 있는 세션을 입력으로 받는다. 원본 삭제 여부를 결정하는 코드는 여기에 없다.
    $arguments = @('--archive', $Session)
    if ($Action -eq 'Restore') {
        if (-not $OutputDirectory) { $OutputDirectory = Select-SessionFolder 'Select an EMPTY output folder for restored PNG images and metadata.' }
        $OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
        $arguments = @('--restore', $Session, $OutputDirectory)
    }
    Write-Host "$Action started. New H.264 sessions remove staging only after verification; legacy lossless sources remain. Exporting PNG does not reconstruct losses. This may take time and disk space."
    # Windows paths cannot contain a quotation mark; reject it before quoting arguments.
    foreach ($argument in $arguments) { if ($argument.Contains('"')) { throw 'Invalid quotation mark in path.' } }
    # 공백/한글/드라이브 루트를 유지하도록 Windows 인수를 인용한다. 경로의 마지막 역슬래시를 잘라서 처리하면 루트 의미가 달라진다.
    $start = New-Object System.Diagnostics.ProcessStartInfo
    $start.FileName = $program
    # Preserve drive roots/UNC trailing separators. Backslashes immediately before
    # the closing quote must be doubled for Windows CommandLineToArgvW rules.
    $start.Arguments = (($arguments | ForEach-Object { '"' + [regex]::Replace($_, '(\\+)$', '$1$1') + '"' }) -join ' ')
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    $start.StandardOutputEncoding = [Text.Encoding]::UTF8
    $start.StandardErrorEncoding = [Text.Encoding]::UTF8
    $process = New-Object System.Diagnostics.Process
    # Ctrl+C 처리 기회를 주면서 대기하고 자신이 시작한 PigRec만 정리한다. PigRec이 소유한 FFmpeg job도 함께 닫힌다.
    $started = $false
    try {
        $process.StartInfo = $start
        if (-not $process.Start()) { throw 'Could not start PigRec.' }
        $started = $true
        $stdout = $process.StandardOutput.ReadToEndAsync()
        $stderr = $process.StandardError.ReadToEndAsync()
        # Yield to PowerShell regularly so Ctrl+C can run the owned-process cleanup.
        while (-not $process.WaitForExit(250)) { }
        $result = $process.ExitCode
        Write-Host $stdout.GetAwaiter().GetResult()
        $errorText = $stderr.GetAwaiter().GetResult()
        if ($result -ne 0) { throw "$Action did not complete (exit $result). $errorText" }
    } finally {
        # PigRec owns FFmpeg through a kill-on-close job; terminating this one
        # process also closes its child encoder. Preserved input permits resume.
        try {
            if ($started -and -not $process.HasExited) {
                try { $process.Kill() } catch [InvalidOperationException] { if (-not $process.HasExited) { throw } }
                $null = $process.WaitForExit(5000)
            }
        } finally { $process.Dispose() }
    }
    Write-Host "$Action completed and verified. Session: $Session"
    if ($OutputDirectory) { Write-Host "Restored images: $OutputDirectory" }
    exit 0
} catch {
    Write-Host $_.Exception.Message -ForegroundColor Red
    exit 1
}
