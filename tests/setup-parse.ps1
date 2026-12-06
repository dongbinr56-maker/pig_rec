# 인수인계: 설치기를 실행하지 않고 PowerShell 파싱과 setup.ps1의 BOM만 검사한다.
# 한글 실행 문자열을 WinPS 5.1에서 잘못 해석하는 회귀를 빠르게 찾는 검사이다. 설치 성공이나 의존성 존재를 판정하지 않는다.
# Run with powershell.exe (Windows PowerShell 5.1). Does not run the installer.
param([string]$ScriptPath = (Join-Path $PSScriptRoot '..\setup.ps1'))
$ErrorActionPreference = 'Stop'
$file = (Resolve-Path -LiteralPath $ScriptPath).ProviderPath
$errorsFound = $null
$null = [System.Management.Automation.Language.Parser]::ParseFile($file, [ref]$null, [ref]$errorsFound)
if ($errorsFound.Count) { throw (($errorsFound | ForEach-Object { "line $($_.Extent.StartLineNumber): $($_.ErrorId)" }) -join '; ') }
if ([BitConverter]::ToString([IO.File]::ReadAllBytes($file),0,3) -ne 'EF-BB-BF') { throw 'Expected UTF-8 BOM for the Korean installer.' }
Write-Output "PASS: $file (UTF-8 BOM, no parser errors under $($PSVersionTable.PSVersion))"
