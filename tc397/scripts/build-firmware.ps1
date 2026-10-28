param(
    [string]$Compiler = 'tricore-elf-gcc'
)
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$outputDir = Join-Path $projectRoot 'build'
New-Item -ItemType Directory -Path $outputDir -Force | Out-Null
foreach ($firmwareName in @('smoke', 'tft-demo', 'multicore', 'ethernet', 'peripherals')) {
    & $Compiler -mcpu=tc39xx -mtc162 -O2 -g -ffreestanding -fno-builtin -nostdlib `
        '-Wl,--build-id=none' '-Wl,-e,_start' '-T' (Join-Path $projectRoot 'firmware\link.ld') `
        (Join-Path $projectRoot 'firmware\start.S') `
        (Join-Path $projectRoot ('firmware\' + $firmwareName + '.c')) `
        -o (Join-Path $outputDir ($firmwareName + '.elf'))
    if ($LASTEXITCODE -ne 0) { throw "TriCore firmware build failed: $firmwareName" }
    Write-Output (Join-Path $outputDir ($firmwareName + '.elf'))
}
