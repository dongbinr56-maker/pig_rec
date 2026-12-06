# 인수인계: 현재 이 파일은 바이너리 ZIP 제작기가 아니라 온라인 설치용 소스 폴더 내보내기 도구이다.
# 설치/빌드를 호출하지 않는다. 지정한 일차 소스와 문서만 새 폴더로 복사하며 기존 목적지를 덮어쓰지 않는다.
# 의존성 버전/설치 정책은 setup.ps1과 bootstrap/ffmpeg helper에서 관리한다.
#requires -Version 5.1
param([string]$OutputDirectory)
$ErrorActionPreference = 'Stop'
$projectRoot = [IO.Path]::GetFullPath((Split-Path $PSScriptRoot))
. (Join-Path $PSScriptRoot 'environment.ps1')
if (-not (Test-Path -LiteralPath (Join-Path $projectRoot 'CMakeLists.txt'))) { throw 'Run this exporter from the PigRec source project.' }
if (-not $OutputDirectory) { $OutputDirectory = Join-Path $projectRoot ('dist\PigRec-Online-Setup-' + (Get-Date -Format 'yyyyMMdd-HHmmss')) }
$destination = [IO.Path]::GetFullPath($OutputDirectory).TrimEnd('\')
if (Test-Path -LiteralPath $destination) { throw 'Choose a new destination. Existing files are never replaced.' }
# 내보낼 루트 파일은 명시적 허용 목록이다. build/QA/녹화/개인 설정 폴더 전체를 복사하는 방식으로 바꾸지 않는다.
$rootFiles = @('install.cmd','Start-PigRec.cmd','Archive-PigRec.cmd','Restore-PigRec.cmd','Reset-PigRec-Environment.cmd',
    'setup.ps1','CMakeLists.txt','config.ini.default','README.md','INSTALL_GUIDE.md')
$allowedExtensions = @('.cpp','.h','.hpp','.cmake','.ps1','.py')
$files = New-Object 'System.Collections.Generic.List[string]'
foreach ($name in $rootFiles) {
    $source = Join-Path $projectRoot $name
    if (-not (Test-Path -LiteralPath $source -PathType Leaf)) { throw "Required source file missing: $name" }
    if ((Get-Item -LiteralPath $source -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "Linked source paths are not exported: $source" }
    $files.Add($source)
}
# 하위 소스도 확장자로 제한하며 reparse point는 거부한다. 링크를 따라 작업 폴더 밖의 파일을 가져오지 않게 한다.
foreach ($directory in @('include','src','tools','tests')) {
    $sourceRoot = Join-Path $projectRoot $directory
    foreach ($item in Get-ChildItem -LiteralPath $sourceRoot -Recurse -Force) {
        if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "Linked source paths are not exported: $($item.FullName)" }
        if (-not $item.PSIsContainer -and ($item.Extension -in $allowedExtensions -or $item.Name -in @('CMakeLists.txt','README.md'))) { $files.Add($item.FullName) }
    }
}
# 인수인계 문서는 Markdown만 포함한다. 이미지/영상/QA 실행 결과와 디렉터리 링크는 따라가지 않는다.
$documentationRoot = Join-Path $projectRoot 'docs'
if (-not (Test-Path -LiteralPath $documentationRoot -PathType Container)) { throw 'Required handover documentation directory is missing.' }
if ((Get-Item -LiteralPath $documentationRoot -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "Linked documentation root is not exported: $documentationRoot" }
foreach ($item in Get-ChildItem -LiteralPath $documentationRoot -Recurse -Force) {
    if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "Linked documentation paths are not exported: $($item.FullName)" }
    if (-not $item.PSIsContainer -and $item.Extension -eq '.md') { $files.Add($item.FullName) }
}
New-Item -ItemType Directory -Path $destination | Out-Null
foreach ($source in $files) {
    $relative = $source.Substring($projectRoot.Length + 1)
    $target = Assert-ChildPath $destination (Join-Path $destination $relative)
    New-Item -ItemType Directory -Force -Path (Split-Path $target) | Out-Null
    Copy-Item -LiteralPath $source -Destination $target
}
# 복사된 파일의 상대 경로와 해시를 기록한다. 소스 수정 후에는 이 도구로 새 폴더와 매니페스트를 함께 만들어야 한다.
$manifest = @(Get-ChildItem -LiteralPath $destination -File -Recurse | ForEach-Object {
    [pscustomobject]@{file=$_.FullName.Substring($destination.Length+1);sha256=(Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash}
})
$manifestPath = Join-Path $destination 'SOURCE-SHA256.json'
$manifest | ConvertTo-Json -Depth 3 | Set-Content -LiteralPath $manifestPath -Encoding UTF8
Assert-HashManifest $destination $manifestPath ($rootFiles + @('docs\README.md','docs\note\architecture.md'))
# 마지막 방어 검사로 EXE/DLL/아카이브/녹화 파일의 동봉을 거부한다. 원본 프로젝트의 기존 파일을 삭제하는 검사는 아니다.
$forbidden = @(Get-ChildItem -LiteralPath $destination -Recurse -File | Where-Object { $_.Extension -in @('.exe','.dll','.lib','.zip','.7z','.pdb','.obj','.mp4','.mkv') })
if ($forbidden.Count) { throw 'Unexpected binary, dependency archive or recording in source-only delivery.' }
$bytes = (Get-ChildItem -LiteralPath $destination -Recurse -File | Measure-Object Length -Sum).Sum
Write-Output "Online setup folder: $destination"
Write-Output "Files: $($manifest.Count + 1); bytes: $bytes; bundled dependencies: 0"
Write-Output 'Copy this folder to the Windows 11 x64 laptop and double-click install.cmd.'
Write-Output 'Handover/QA Markdown is included. Referenced local build evidence, recordings, and dependencies are intentionally omitted.'
