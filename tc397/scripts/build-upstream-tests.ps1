param(
    [string]$Compiler = 'tricore-elf-gcc'
)
$ErrorActionPreference = 'Stop'
$taskProject = Split-Path -Parent $PSScriptRoot
$taskSource = Join-Path (Split-Path -Parent $taskProject) 'tests/tcg/tricore'
$taskOutput = Join-Path $taskProject 'build/upstream-tcg'
New-Item -ItemType Directory -Path $taskOutput -Force | Out-Null
foreach ($taskTest in Get-ChildItem (Join-Path $taskSource 'asm') -Filter 'test_*.S') {
    & $Compiler -mcpu=tc39xx -mtc162 -nostartfiles '-Wl,--build-id=none' `
        '-Wl,--mcpu=tc162' '-Wl,-T' (Join-Path $taskSource 'link.ld') `
        '-I' (Join-Path $taskSource 'asm') $taskTest.FullName `
        '-o' (Join-Path $taskOutput ($taskTest.BaseName + '.elf'))
    if ($LASTEXITCODE -ne 0) { throw "Compilation failed: $($taskTest.Name)" }
}
foreach ($taskTest in Get-ChildItem (Join-Path $taskSource 'c') -Filter 'test_*.c') {
    & $Compiler -mcpu=tc39xx -mtc162 -nostartfiles '-Wl,--build-id=none' `
        '-Wl,--mcpu=tc162' '-Wl,-T' (Join-Path $taskSource 'link.ld') `
        (Join-Path $taskSource 'c/crt0-tc2x.S') $taskTest.FullName `
        '-o' (Join-Path $taskOutput ($taskTest.BaseName + '.elf'))
    if ($LASTEXITCODE -ne 0) { throw "Compilation failed: $($taskTest.Name)" }
}
Write-Output "Upstream TriCore test ELF files: $taskOutput"
