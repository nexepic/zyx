param([Parameter(Mandatory=$true)][string]$Repo)
$ErrorActionPreference = 'Stop'
$compiler = (Get-Command cl.exe -ErrorAction Stop).Source
$headers = (Resolve-Path (Join-Path $Repo 'include')).Path
$source = Join-Path $PSScriptRoot 'windows_native_shrink.cpp'
$work = Join-Path ([IO.Path]::GetTempPath()) ("zyx-windows-harness-" + [guid]::NewGuid())
New-Item -ItemType Directory -Path $work | Out-Null
Push-Location $work
try {
    & $compiler /nologo /std:c++20 /EHsc /W4 /O2 "/I$headers" $source "/Fe:zyx-windows-harness.exe"
    if ($LASTEXITCODE -ne 0) { throw "MSVC exited with $LASTEXITCODE" }
    & (Join-Path $work 'zyx-windows-harness.exe')
    if ($LASTEXITCODE -ne 0) { throw "Native harness exited with $LASTEXITCODE" }
} finally {
    Pop-Location
    Remove-Item -Recurse -Force -LiteralPath $work
}
