<#
.SYNOPSIS
    Install or verify the frozen KataGo v1.18.2 engine for Windows x64 (T3.1).

.DESCRIPTION
    Thin wrapper around `python bench/scripts/katago_setup.py --os windows`; the logic lives there and is
    shared with setup_katago_linux.sh / setup_katago_macos.sh.

    Install mode downloads the official katago-v1.18.2-cuda12.8-cudnn9.8.0-windows-x64.zip, the cuDNN /
    cuBLAS / NVRTC redistrib archives and the frozen b18c384nbt weights, checks every SHA-256 against
    scripts/katago_baseline.json, assembles <EngineRoot>\engine and <EngineRoot>\model, lets the engine
    report its own version and git revision, writes bench/manifests\engine_manifest.windows.json and
    re-verifies it. Nothing that fails a hash check is ever installed.

    -VerifyOnly re-checks an existing manifest: schema, self hash, every engine/model/DLL/config hash and
    the locked analysis settings. Exit codes: 0 OK, 1 hash/version/verification failure, 2 usage error.

.PARAMETER VerifyOnly
    Do not download or write; only re-verify bench\manifests\engine_manifest.<os>.json.
.PARAMETER EngineRoot
    Asset directory (default <repo>\.cache\engine, or $env:TSUMEGO_ENGINE_ROOT).
.PARAMETER Manifest
    Manifest path (default bench\manifests\engine_manifest.windows[-<backend>].json).
.PARAMETER Backend
    cuda-cudnn (default, official prebuilt), or a source build from the v1.18.2 tag: tensorrt / eigen / opencl-eigen.
.PARAMETER Baseline
    Trust anchors (default scripts\katago_baseline.json): versions, archives, weights and their SHA-256.
.PARAMETER BuildDir
    CMake build tree of tsumego-eval; read for the compiler and Boost versions recorded in the manifest.
.PARAMETER Compiler
    Override platform.compiler recorded in the manifest (default: read from the build tree).
.PARAMETER BoostVersion
    Override platform.boost_version recorded in the manifest (default: read from the build tree).
.PARAMETER Processes
    analysis_config.engine_process_count recorded in the manifest (default 1).
.PARAMETER Queue
    analysis_config.max_queue recorded in the manifest (default 64).
.PARAMETER Jobs
    Parallel compile jobs for a source build (-Backend tensorrt / eigen / opencl-eigen).
.PARAMETER AllowOffline
    Never touch the network; cached archives must already verify.
.PARAMETER Force
    Replace an engine directory that this tool did not generate.
.PARAMETER Benchmark
    Also run a short `katago benchmark` and record the measured rate in the manifest notes.
.PARAMETER Hostname
    Record the machine's hostname in the manifest.

.EXAMPLE
    .\scripts\setup_katago_windows.ps1
    .\scripts\setup_katago_windows.ps1 -VerifyOnly
    .\scripts\setup_katago_windows.ps1 -EngineRoot D:\tsumego\engine -BuildDir build\windows-release
#>
[CmdletBinding()]
param(
    [switch] $VerifyOnly,
    [string] $EngineRoot = '',
    [string] $Manifest = '',
    [string] $Baseline = '',
    [ValidateSet('', 'cuda-cudnn', 'tensorrt', 'eigen', 'opencl-eigen')]
    [string] $Backend = '',
    [string] $BuildDir = '',
    [string] $Compiler = '',
    [string] $BoostVersion = '',
    [ValidateRange(0, [int]::MaxValue)]
    [int] $Processes = 0,
    [ValidateRange(0, [int]::MaxValue)]
    [int] $Queue = 0,
    [ValidateRange(0, [int]::MaxValue)]
    [int] $Jobs = 0,
    [switch] $AllowOffline,
    [switch] $Force,
    [switch] $Benchmark,
    [switch] $Hostname
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$python = ''
$pythonPrefix = @()
foreach ($name in @('python', 'python3')) {
    $command = Get-Command $name -ErrorAction SilentlyContinue
    if ($command -and $command.Source -and (Test-Path -LiteralPath $command.Source)) {
        $python = $command.Source
        break
    }
}
if (-not $python) {
    $launcher = Get-Command py -ErrorAction SilentlyContinue
    if ($launcher -and $launcher.Source) {
        $python = $launcher.Source
        $pythonPrefix = @('-3')
    }
}
if (-not $python) {
    [Console]::Error.WriteLine('setup_katago_windows.ps1: Python 3.10+ is required (python on PATH, or the py launcher).')
    exit 2
}
& $python @pythonPrefix -c 'import sys; sys.exit(0 if sys.version_info >= (3, 10) else 1)'
if ($LASTEXITCODE -ne 0) {
    [Console]::Error.WriteLine('setup_katago_windows.ps1: Python 3.10 or newer is required.')
    exit 2
}

$setupArgs = @("$repo\bench\scripts\katago_setup.py", '--os', 'windows', '--created-by', 'scripts/setup_katago_windows.ps1')
if ($VerifyOnly) { $setupArgs += '--verify-only' }
if ($EngineRoot) { $setupArgs += @('--engine-root', $EngineRoot) }
if ($Manifest) { $setupArgs += @('--manifest', $Manifest) }
if ($Baseline) { $setupArgs += @('--baseline', $Baseline) }
if ($Backend) { $setupArgs += @('--backend', $Backend) }
if ($BuildDir) { $setupArgs += @('--build-dir', $BuildDir) }
if ($Compiler) { $setupArgs += @('--compiler', $Compiler) }
if ($BoostVersion) { $setupArgs += @('--boost-version', $BoostVersion) }
if ($Processes) { $setupArgs += @('--processes', $Processes) }
if ($Queue) { $setupArgs += @('--queue', $Queue) }
if ($Jobs) { $setupArgs += @('--jobs', $Jobs) }
if ($AllowOffline) { $setupArgs += '--allow-offline' }
if ($Force) { $setupArgs += '--force' }
if ($Benchmark) { $setupArgs += '--benchmark' }
if ($Hostname) { $setupArgs += '--hostname' }

& $python @pythonPrefix @setupArgs
exit $LASTEXITCODE
