# 인수인계: Microsoft 서명 판정, 설치 종료 코드, SDK 완전성, 보고서 상태 전이를 검사한다.
# OS/설치 경계는 가짜 함수로 치환한다. 실제 관리자 승인·최초 VS 설치·네트워크 성공을 검증한 VM 시험은 아니다.
# 준비된 구성요소 재사용과 winget 없는 조건을 검사하지만 시스템 패키지를 제거하거나 실제 설치하지 않는다.
#requires -Version 5.1
$ErrorActionPreference='Stop'
$projectRoot=Split-Path $PSScriptRoot
. (Join-Path $projectRoot 'tools\environment.ps1')
. (Join-Path $projectRoot 'tools\bootstrap.ps1')
$scratch=Join-Path ([IO.Path]::GetTempPath()) ('PigRec-bootstrap-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $scratch | Out-Null
$checks=0
$nativePowerShell=Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
if(-not [Environment]::Is64BitProcess){$nativePowerShell=Join-Path $env:SystemRoot 'Sysnative\WindowsPowerShell\v1.0\powershell.exe'}
function Need([bool]$Condition,[string]$Message){if(-not $Condition){throw $Message};$script:checks++}
function TextFile([string]$Path,[string]$Content){New-Item -ItemType Directory -Force -Path (Split-Path $Path)|Out-Null;[IO.File]::WriteAllText($Path,$Content,[Text.UTF8Encoding]::new($true))}
function Make-Source([string]$Name){
    $folder=Join-Path $scratch $Name;New-Item -ItemType Directory -Force -Path (Join-Path $folder 'tools')|Out-Null
    Copy-Item -LiteralPath (Join-Path $projectRoot 'setup.ps1') -Destination $folder
    foreach($file in @('environment.ps1','ffmpeg.ps1','bootstrap.ps1')){Copy-Item -LiteralPath (Join-Path $projectRoot ('tools\'+$file)) -Destination (Join-Path $folder 'tools')}
    TextFile (Join-Path $folder 'CMakeLists.txt') 'project(PigRec)';TextFile (Join-Path $folder 'src\main.cpp') 'fixture';TextFile (Join-Path $folder 'install.cmd') '@echo off'
    return $folder
}
$savedLocal=$env:LOCALAPPDATA;$savedMock=$env:PIGREC_MOCK_ALREADY_READY;$savedPreference=$ErrorActionPreference
try{
    Need (Test-MicrosoftSignatureInfo ([pscustomobject]@{Status='Valid';SignerCertificate=[pscustomobject]@{Subject='CN=Microsoft Corporation, O=Microsoft Corporation, C=US'}})) 'Rejected Microsoft signature fixture'
    Need (-not (Test-MicrosoftSignatureInfo ([pscustomobject]@{Status='NotSigned';SignerCertificate=$null}))) 'Accepted unsigned installer'
    Need (-not (Test-MicrosoftSignatureInfo ([pscustomobject]@{Status='Valid';SignerCertificate=[pscustomobject]@{Subject='CN=Microsoft Corporation Fake, O=Other Company'}}))) 'Accepted wrong publisher'
    foreach($code in @(3010,1641)){$restart=$false;try{Assert-InstallerExit $code 'fixture'}catch{$restart=$_.Exception.Data['RebootRequired'] -eq $true};Need $restart "Exit $code did not require restart"}
    $failed=$false;try{Assert-InstallerExit 1602 'fixture'}catch{$failed=$true};Need $failed 'Cancelled installation was accepted'
    Need (Test-CmakeVersionText 'cmake version 3.21.0') 'Rejected VS2022-capable CMake'
    Need (-not (Test-CmakeVersionText 'cmake version 3.20.9')) 'Accepted pre-VS2022 CMake'
    Need (-not (Test-CmakeVersionText 'broken executable')) 'Accepted invalid CMake output'

    # 더 새로운 불완전 SDK가 있어도 한 버전의 헤더/라이브러리/도구가 완비된 항목을 선택해야 한다.
    $sdk=Join-Path $scratch 'sdk';$version='10.0.22621.0'
    TextFile (Join-Path $sdk "Include\$version\um\Windows.h") 'header only'
    Need ($null -eq (Find-CompleteWindowsSdk $sdk)) 'Accepted header-only SDK'
    foreach($part in @('um\Windows.h','um\dshow.h','shared\windef.h','shared\sdkddkver.h','ucrt\stdio.h')){TextFile (Join-Path $sdk "Include\$version\$part") 'header'}
    foreach($lib in @('kernel32','user32','gdi32','comdlg32','comctl32','ole32','oleaut32','bcrypt','strmiids','mfplat')){TextFile (Join-Path $sdk "Lib\$version\um\x64\$lib.lib") 'library'}
    TextFile (Join-Path $sdk "Lib\$version\ucrt\x64\ucrt.lib") 'library'
    TextFile (Join-Path $sdk "bin\$version\x64\rc.exe") 'tool'
    Need ($null -eq (Find-CompleteWindowsSdk $sdk)) 'Accepted SDK without mt.exe'
    TextFile (Join-Path $sdk "bin\$version\x64\mt.exe") 'tool'
    TextFile (Join-Path $sdk 'Include\10.0.99999.0\um\Windows.h') 'incomplete newer SDK'
    Need ((Find-CompleteWindowsSdk $sdk).version -eq $version) 'Did not choose one complete SDK version'

    # 이전 프로젝트의 ready=true가 새 프로젝트의 무결성 실패 후에도 남는 회귀를 실제 보고서 파일로 확인한다.
    $bad=Make-Source 'corrupt-source';$env:LOCALAPPDATA=Join-Path $scratch 'bad-profile'
    Write-AtomicJson (Join-Path $env:LOCALAPPDATA 'PigRec\environment.json') ([ordered]@{ready=$true;project='previous project'})
    Write-AtomicJson (Join-Path $bad 'SOURCE-SHA256.json') @([pscustomobject]@{file='CMakeLists.txt';sha256=('0'*64)})
    $ErrorActionPreference='Continue'
    $failureOutput=& $nativePowerShell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $bad 'setup.ps1') -PrepareOnly -NoLaunch 2>&1
    $badExit=$LASTEXITCODE;$ErrorActionPreference=$savedPreference
    $failedReport=Get-Content -LiteralPath (Join-Path $env:LOCALAPPDATA 'PigRec\environment.json') -Raw|ConvertFrom-Json
    Need ($badExit -ne 0 -and ($failureOutput -join "`n") -match 'Integrity check failed') ('Source integrity rejection failed: '+($failureOutput -join "`n"))
    Need ($failedReport.ready -eq $false -and $failedReport.status -eq 'failed' -and $failedReport.project -eq $bad -and $failedReport.phase -eq 'integrity_platform') 'Failed new project retained stale ready status'

    # Mock OS/install boundaries only; execute the real setup orchestration/reporting.
    # No winget is reachable, no installer EXE is executed, no network is requested.
    $fake=Make-Source 'mock-prerequisites';$env:LOCALAPPDATA=Join-Path $scratch 'mock-profile'
    # 아래 here-string은 자식 fixture에 넣는 가짜 설치 경계 코드이다. 제품 helper 코드로 복사하면 실제 검증이 무력화된다.
    $mock=@'
$env:PATH=[Environment]::SystemDirectory
$script:RuntimePresent=$env:PIGREC_MOCK_ALREADY_READY -eq '1'
$script:ToolsPresent=$env:PIGREC_MOCK_ALREADY_READY -eq '1'
$script:MockVs=Join-Path (Split-Path $PSScriptRoot) 'mock-vs'
function Get-ItemProperty($Path){if($Path -like '*CurrentVersion'){return [pscustomobject]@{CurrentBuildNumber=26100;EditionID='Professional'}};return [pscustomobject]@{Installed=[int]$script:RuntimePresent;Version='v14.44.35211.0'}}
function Get-MissingMediaFiles($Path){return @()}
function Find-PigRecVisualStudio($Path){if($script:ToolsPresent){return $script:MockVs};return $null}
function Get-MicrosoftInstaller($Name,$Cache){Add-Content -LiteralPath (Join-Path (Split-Path $PSScriptRoot) 'mock-calls.txt') ('download:'+ $Name);return (Join-Path $PSScriptRoot ($Name+'.exe'))}
function Assert-MicrosoftInstaller($Path){ }
function Invoke-SetupProcess($Executable,$Arguments,[switch]$Elevate){Add-Content -LiteralPath (Join-Path (Split-Path $PSScriptRoot) 'mock-calls.txt') ('install:'+ $Arguments);if($Arguments -like '/install*'){$script:RuntimePresent=$true}else{$script:ToolsPresent=$true};return 0}
function Find-CompleteWindowsSdk($Path){return [pscustomobject]@{version='10.0.26100.0';root=$Path}}
function Test-CmakeReady($Path){return $true}
function Assert-SdkComplete($Path){ }
function Assert-FfmpegSdkComplete($Path){ }
function Install-FfmpegSdk($Path){return (Join-Path $Path 'ffmpeg-fixture')}
'@
    $helper=Join-Path $fake 'tools\bootstrap.ps1';TextFile $helper (([IO.File]::ReadAllText($helper))+"`r`n"+$mock)
    $env:PIGREC_MOCK_ALREADY_READY='0'
    $mockOutput=& $nativePowerShell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $fake 'setup.ps1') -PrepareOnly -NoLaunch 2>&1
    Need ($LASTEXITCODE -eq 0) ('Mock first install failed: '+($mockOutput -join "`n"))
    $readyReport=Get-Content -LiteralPath (Join-Path $env:LOCALAPPDATA 'PigRec\environment.json') -Raw|ConvertFrom-Json
    Need ($readyReport.dependencies_ready -eq $true -and $readyReport.ready -eq $false -and $readyReport.status -eq 'dependencies_ready') 'PrepareOnly incorrectly claimed executable readiness'
    # Native 미리보기의 설치 경로는 브라우저/중계 패키지를 요구하지 않는다.
    Need (@($readyReport.components | Where-Object { $_.name -match 'go2rtc|WebView2' }).Count -eq 0) 'Native preview requested browser/relay dependencies'
    $calls=Get-Content -LiteralPath (Join-Path $fake 'mock-calls.txt')
    Need (@($calls|Where-Object{$_ -like 'download:*'}).Count -eq 2 -and ($calls -join "`n") -notmatch 'winget') 'Missing prerequisites were not bootstrapped without winget'
    Need (@($calls|Where-Object{$_ -like 'install:*norestart*'}).Count -eq 2) 'Bootstrap did not disable automatic restarts'
    # 두 번째 호출은 설치 로그가 늘지 않아야 한다. PrepareOnly의 ready=false와 dependencies_ready=true를 구분한다.
    $env:PIGREC_MOCK_ALREADY_READY='1'
    $repeatOutput=& $nativePowerShell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $fake 'setup.ps1') -PrepareOnly -NoLaunch 2>&1
    Need ($LASTEXITCODE -eq 0 -and @(Get-Content -LiteralPath (Join-Path $fake 'mock-calls.txt')).Count -eq $calls.Count) ('Ready prerequisites were installed again: '+($repeatOutput -join "`n"))
    Write-Output "PASS: $checks bootstrap/report checks; no actual installers, network, SDK downloads, build, UI, or camera used"
}finally{
    $env:LOCALAPPDATA=$savedLocal;$env:PIGREC_MOCK_ALREADY_READY=$savedMock;$ErrorActionPreference=$savedPreference
    if(Test-Path -LiteralPath $scratch){Remove-Item -LiteralPath (Assert-ChildPath ([IO.Path]::GetTempPath()) $scratch) -Recurse -Force}
}
