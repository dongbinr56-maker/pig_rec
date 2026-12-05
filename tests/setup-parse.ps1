# Run with powershell.exe (Windows PowerShell 5.1). Does not run the installer.
param([string]$ScriptPath = (Join-Path $PSScriptRoot '..\setup.ps1'))
$ErrorActionPreference = 'Stop'
$file = (Resolve-Path -LiteralPath $ScriptPath).ProviderPath
$errorsFound = $null
$null = [System.Management.Automation.Language.Parser]::ParseFile($file, [ref]$null, [ref]$errorsFound)
if ($errorsFound.Count) { throw (($errorsFound | ForEach-Object { "line $($_.Extent.StartLineNumber): $($_.ErrorId)" }) -join '; ') }
if ([BitConverter]::ToString([IO.File]::ReadAllBytes($file),0,3) -ne 'EF-BB-BF') { throw 'Expected UTF-8 BOM for the Korean installer.' }
Write-Output "PASS: $file (UTF-8 BOM, no parser errors under $($PSVersionTable.PSVersion))"
