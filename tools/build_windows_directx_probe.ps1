param([string]$Output)
$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path $PSScriptRoot -Parent
if (-not $Output) { $Output = Join-Path $repoRoot 'build\windows-directx\Verify-DirectX.exe' }
$Output = [IO.Path]::GetFullPath($Output)
$outputDirectory = Split-Path $Output -Parent
New-Item -ItemType Directory -Path $outputDirectory -Force | Out-Null
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vsRoot = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsRoot) { throw 'Install Visual Studio C++ Build Tools and the Windows SDK to build the DirectX probe.' }
$vcvars = Join-Path $vsRoot 'VC\Auxiliary\Build\vcvars64.bat'
$source = Join-Path $repoRoot 'tools\windows_directx_smoke.c'
$batch = Join-Path $outputDirectory 'build-directx-probe.cmd'
@"
@echo off
call "$vcvars" >nul
if errorlevel 1 exit /b 1
cl.exe /nologo /W4 /WX /O2 /MT /TC "$source" /Fo:"$outputDirectory\windows_directx_smoke.obj" /Fe:"$Output" /link d3d11.lib dxgi.lib d3dcompiler.lib dxguid.lib
"@ | Set-Content -LiteralPath $batch -Encoding ascii
& $env:ComSpec /d /c $batch
if ($LASTEXITCODE -ne 0) { throw "DirectX probe build failed: $LASTEXITCODE" }
Write-Output $Output
