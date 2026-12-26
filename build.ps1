$ErrorActionPreference = "Stop"

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) { throw "Visual Studio C++ tools not found." }
$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$buildDir = Join-Path $root "build"
$distDir  = Join-Path $root "dist"

if (Test-Path $distDir) { Remove-Item -Recurse -Force $distDir }
New-Item -ItemType Directory -Force -Path $buildDir, $distDir, "$distDir\shaders" | Out-Null

$reshadeInc = Join-Path $root "third_party\reshade"
$slInc      = Join-Path $root "third_party\streamline\include"
$ffxApiInc  = Join-Path $root "third_party\fidelityfx\api\include"
$ffxFgInc   = Join-Path $root "third_party\fidelityfx\framegeneration\include"
$ffxUpInc   = Join-Path $root "third_party\fidelityfx\upscalers\include"
$outDll     = Join-Path $distDir "openmw_dlss_fsr.addon64"

$cmd = @"
call "$vcvars" >nul
cl.exe /nologo /std:c++20 /O2 /EHsc /MD /W4 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN ^
  /I"$reshadeInc" /I"$slInc" /I"$ffxApiInc" /I"$ffxFgInc" /I"$ffxUpInc" /I"$root\src" /I"$root\shared" ^
  "$root\src\config.cpp" "$root\src\dlss_nr_pass.cpp" "$root\src\d3d12_sl_presenter.cpp" "$root\src\reshade_addon.cpp" ^
  /Fo"$buildDir\\" /Fe"$outDll" /LD ^
  /link /IMPLIB:"$buildDir\openmw_dlss_fsr.lib" d3d12.lib dxgi.lib d3dcompiler.lib opengl32.lib user32.lib gdi32.lib advapi32.lib psapi.lib
"@

$bat = Join-Path $buildDir "compile.bat"
[System.IO.File]::WriteAllText($bat, $cmd)
& cmd.exe /c "`"$bat`""
if ($LASTEXITCODE -ne 0) { throw "Build failed ($LASTEXITCODE)" }

Copy-Item -Force "$root\shaders\omw_dlss_fsr.omwfx" "$distDir\shaders\omw_dlss_fsr.omwfx"

# Optionally stage runtime DLLs into dist/ if present locally (not tracked in git).
$parentDir = Split-Path -Parent $root
$ffxCandidates = @(
    (Join-Path $root "third_party\fidelityfx\bin"),
    (Join-Path $parentDir "openmw-dlss-fsr-sdk-bins\fidelityfx")
)
foreach ($dir in $ffxCandidates) {
    if (Test-Path (Join-Path $dir "amd_fidelityfx_loader_dx12.dll")) {
        New-Item -ItemType Directory -Force -Path "$distDir\fidelityfx" | Out-Null
        foreach ($dll in @("amd_fidelityfx_loader_dx12.dll", "amd_fidelityfx_framegeneration_dx12.dll", "amd_fidelityfx_upscaler_dx12.dll")) {
            $src = Join-Path $dir $dll
            if (Test-Path $src) { Copy-Item -Force $src (Join-Path "$distDir\fidelityfx" $dll) }
        }
        break
    }
}

Write-Host "Build succeeded: $outDll" -ForegroundColor Green
Get-ChildItem $distDir -Recurse -File | Select-Object FullName, Length | Format-Table -AutoSize
