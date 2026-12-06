# 인수인계: 의존성 준비만 수행하는 별칭이다. 누락된 패키지 다운로드/설치는 실제로 수행할 수 있다.
# 소스 PrepareOnly는 dependencies_ready=true까지이며 실행 파일 빌드/시작 진단은 수행하지 않는다.
#requires -Version 5.1
$ErrorActionPreference = 'Stop'
& (Join-Path $PSScriptRoot '..\setup.ps1') -PrepareOnly -NoLaunch