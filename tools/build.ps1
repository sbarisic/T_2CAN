param([string]$IdfRoot='C:\esp\v6.0.2\esp-idf')
$ErrorActionPreference='Stop'
Set-Location (Join-Path $PSScriptRoot '..')
if(-not (Get-Command idf.py -ErrorAction SilentlyContinue)){
    $env:IDF_PATH=$IdfRoot
    if(-not $env:IDF_PYTHON_ENV_PATH){
        $env:IDF_PYTHON_ENV_PATH=(Get-ChildItem "$HOME\.espressif\python_env\idf6.0_*" -Directory | Select-Object -First 1).FullName
    }
    $env:Path="$env:IDF_PYTHON_ENV_PATH\Scripts;$env:Path"
    . "$IdfRoot\export.ps1"
}
idf.py -D T2CAN_BENCH=OFF -D GATEWAY_VERSION=2.6.1 build
exit $LASTEXITCODE
