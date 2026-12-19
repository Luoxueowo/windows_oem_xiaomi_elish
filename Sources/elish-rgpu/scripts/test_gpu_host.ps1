[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$LlvmBin,
    [string]$PythonExe = 'python.exe'
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0

$gpuRoot = Split-Path -Parent $PSScriptRoot
$kmdRoot = Join-Path $gpuRoot 'kmd'
$compiler = Join-Path $LlvmBin 'x86_64-w64-mingw32-clang.exe'
if (-not (Test-Path -LiteralPath $compiler -PathType Leaf)) { throw "Host test compiler missing: $compiler" }
$env:PATH = "$LlvmBin;$env:PATH"

$tempRoot = Join-Path ([IO.Path]::GetTempPath()) ('elish-gpu-host-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $tempRoot -Force | Out-Null
try {
    $testExe = Join-Path $tempRoot 'test_phase1_host.exe'
    $compileArgs = @(
        '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fno-omit-frame-pointer', '-static',
        "-I$(Join-Path $kmdRoot 'wddm')",
        (Join-Path $kmdRoot 'tests\test_phase1_host.c'),
        (Join-Path $kmdRoot 'wddm\msm_bo_sync.c'),
        '-o', $testExe
    )
    Write-Host '[RUN] Compile MSM Escape/BO/Syncobj Windows host unit test' -ForegroundColor DarkCyan
    & $compiler @compileArgs
    if ($LASTEXITCODE -ne 0) { throw "Windows host unit-test compilation failed (exit $LASTEXITCODE)." }
    Write-Host '[RUN] MSM Escape/BO/Syncobj Windows host unit test' -ForegroundColor DarkCyan
    & $testExe
    if ($LASTEXITCODE -ne 0) { throw "Windows host unit test failed (exit $LASTEXITCODE)." }

    $pythonCommand = Get-Command -Name $PythonExe -ErrorAction Stop | Select-Object -First 1
    $pythonPath = if ($pythonCommand.Source) { $pythonCommand.Source } else { $pythonCommand.Path }
    & $pythonPath -c "import mako, yaml, packaging, ply, mesonbuild"
    if ($LASTEXITCODE -ne 0) { throw 'Required Python build modules are not importable.' }
    $pyFiles = @(
        (Join-Path $gpuRoot 'umd-dxvk\apply_dxvk_a650_base.py'),
        (Join-Path $gpuRoot 'umd-dxvk\apply_dxvk_elish_a650.py'),
        (Join-Path $gpuRoot 'turnip-overlay\apply_elish_turnip_v2.py')
    )
    & $pythonPath -m py_compile @pyFiles
    if ($LASTEXITCODE -ne 0) { throw 'Python patcher syntax validation failed.' }

    $psFiles = @(
        (Join-Path $gpuRoot 'build-mesa.ps1'),
        (Join-Path $gpuRoot 'build.ps1'),
        (Join-Path (Split-Path -Parent (Split-Path -Parent $gpuRoot)) 'Install\build-all.ps1'),
        (Join-Path $PSScriptRoot 'test_gpu_host.ps1')
    )
    foreach ($file in $psFiles) {
        $tokens = $null; $parseErrors = $null
        [void][System.Management.Automation.Language.Parser]::ParseFile($file, [ref]$tokens, [ref]$parseErrors)
        if ($parseErrors.Count -gt 0) {
            $messages = ($parseErrors | ForEach-Object { $_.Message }) -join '; '
            throw "PowerShell syntax error in $file : $messages"
        }
    }

    Write-Host '[PASS] Windows host test suite completed.' -ForegroundColor Green
}
finally {
    Remove-Item -LiteralPath $tempRoot -Recurse -Force -ErrorAction SilentlyContinue
}
