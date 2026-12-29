$ErrorActionPreference='Stop'
Set-Location (Join-Path $PSScriptRoot '..')
cmake -S tests -B build-host -G 'Visual Studio 17 2022' -A x64
if($LASTEXITCODE){exit $LASTEXITCODE}
cmake --build build-host --config Debug --parallel 6
if($LASTEXITCODE){exit $LASTEXITCODE}
ctest --test-dir build-host -C Debug --output-on-failure
exit $LASTEXITCODE
