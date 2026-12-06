# 인수인계: 소스 개발용 빌드 별칭이다. 환경 준비를 생략하지 않고 setup.ps1로 위임하며 메인 앱 화면은 열지 않는다.
# WithTests가 지정되면 Python이 필요한 회귀 검사도 수행한다. 단순 읽기 전용 검사 명령은 아니다.
#requires -Version 5.1
param([switch]$WithTests)
$ErrorActionPreference = 'Stop'
& (Join-Path $PSScriptRoot '..\setup.ps1') -NoLaunch -WithTests:$WithTests