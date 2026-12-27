$ErrorActionPreference = "Stop"

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) { throw "Visual Studio C++ tools not found." }
$vcvars  = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
$dumpbin = Get-ChildItem (Join-Path $vsPath "VC\Tools\MSVC") -Recurse -Filter dumpbin.exe |
    Where-Object { $_.FullName -match "Hostx64\\x64" } | Select-Object -First 1 -ExpandProperty FullName

$root     = Split-Path -Parent $MyInvocation.MyCommand.Path
$buildDir = Join-Path $root "build_standalone"
$distDir  = Join-Path $root "dist_standalone"

if (Test-Path $distDir) { Remove-Item -Recurse -Force $distDir }
New-Item -ItemType Directory -Force -Path $buildDir, $distDir, "$distDir\shaders" | Out-Null

# 1. Extract exact System32\opengl32.dll export table (names + ordinals)
$sysGl = Join-Path $env:WINDIR "System32\opengl32.dll"
$rawExports = & $dumpbin /EXPORTS $sysGl
$exports = @()
foreach ($line in $rawExports) {
    if ($line -match '^\s+(\d+)\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)') {
        $exports += [PSCustomObject]@{
            Ordinal = [int]$Matches[1]
            Name    = $Matches[2]
        }
    }
}
if ($exports.Count -lt 300) { throw "Failed to parse System32\opengl32.dll exports (found $($exports.Count))" }

$hooked = @(
    "wglGetProcAddress",
    "wglMakeCurrent",
    "wglDeleteContext",
    "wglSwapBuffers",
    "glTexImage2D",
    "glDeleteTextures",
    "glViewport",
    "glGetIntegerv",
    "glDrawBuffer",
    "glReadBuffer",
    "glDrawArrays",
    "glDrawElements",
    "glNewList",
    "glEndList",
    "glCallList",
    "glMatrixMode",
    "glLoadIdentity",
    "glLoadMatrixf",
    "glLoadMatrixd",
    "glMultMatrixf",
    "glMultMatrixd",
    "glPushMatrix",
    "glPopMatrix",
    "glVertexPointer",
    "glEnable",
    "glDisable",
    "glScissor",
    "glDepthMask",
    "glColorMask",
    "glClear"
)
$hookSet = [System.Collections.Generic.HashSet[string]]::new([string[]]$hooked)

# 2. Emit gl_proxy_exports.inc, gl_proxy_thunks.asm, and opengl32_proxy.def
$inc = [System.Text.StringBuilder]::new()
$asm = [System.Text.StringBuilder]::new()
$def = [System.Text.StringBuilder]::new()

[void]$inc.AppendLine("// Auto-generated from System32\\opengl32.dll by build_standalone.ps1")
[void]$inc.AppendLine("#pragma once")
[void]$inc.AppendLine("#include <cstddef>")
[void]$inc.AppendLine("inline constexpr size_t kOpenGl32ExportCount = $($exports.Count);")
[void]$inc.AppendLine("inline constexpr const char* kOpenGl32ExportNames[kOpenGl32ExportCount] = {")

[void]$asm.AppendLine("; Auto-generated 1-instruction tail-jump thunks for unhooked opengl32.dll exports")
[void]$asm.AppendLine("EXTERN g_real_opengl32:QWORD")
[void]$asm.AppendLine(".code")

[void]$def.AppendLine("LIBRARY opengl32")
[void]$def.AppendLine("EXPORTS")

$idx = 0
$slotDefs = [System.Text.StringBuilder]::new()
foreach ($e in $exports) {
    $name = $e.Name
    $ord  = $e.Ordinal
    [void]$inc.AppendLine("    `"$name`",")
    if ($hookSet.Contains($name)) {
        [void]$slotDefs.AppendLine("inline constexpr size_t kSlot_$name = $idx;")
        [void]$def.AppendLine("    $name=Hook_$name @$ord")
    } else {
        $off = $idx * 8
        [void]$asm.AppendLine("PUBLIC proxy_$name")
        [void]$asm.AppendLine("proxy_$name PROC")
        [void]$asm.AppendLine("    jmp qword ptr [g_real_opengl32 + $off]")
        [void]$asm.AppendLine("proxy_$name ENDP")
        [void]$def.AppendLine("    $name=proxy_$name @$ord")
    }
    $idx++
}
[void]$inc.AppendLine("};")
[void]$inc.Append($slotDefs.ToString())
[void]$asm.AppendLine("END")

$incPath = Join-Path $buildDir "gl_proxy_exports.inc"
$asmPath = Join-Path $buildDir "gl_proxy_thunks.asm"
$defPath = Join-Path $buildDir "opengl32_proxy.def"
[System.IO.File]::WriteAllText($incPath, $inc.ToString())
[System.IO.File]::WriteAllText($asmPath, $asm.ToString())
[System.IO.File]::WriteAllText($defPath, $def.ToString())

# 3. Assemble thunks + compile C++20 standalone opengl32.dll (NO ReShade headers, NO opengl32.lib!)
$slInc     = Join-Path $root "third_party\streamline\include"
$ffxApiInc = Join-Path $root "third_party\fidelityfx\api\include"
$ffxFgInc  = Join-Path $root "third_party\fidelityfx\framegeneration\include"
$ffxUpInc  = Join-Path $root "third_party\fidelityfx\upscalers\include"
$outDll    = Join-Path $distDir "opengl32.dll"

$cmd = @"
call "$vcvars" >nul
ml64.exe /nologo /c /Fo"$buildDir\gl_proxy_thunks.obj" "$asmPath"
if errorlevel 1 exit /b 1
cl.exe /nologo /std:c++20 /O2 /EHsc /MD /W4 /WX /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN ^
  /I"$buildDir" /I"$slInc" /I"$ffxApiInc" /I"$ffxFgInc" /I"$ffxUpInc" /I"$root\src" /I"$root\shared" ^
  "$root\src\config.cpp" "$root\src\dlss_nr_pass.cpp" "$root\src\d3d12_sl_presenter.cpp" "$root\src\gl_standalone_proxy.cpp" ^
  "$buildDir\gl_proxy_thunks.obj" ^
  /Fo"$buildDir\\" /Fe"$outDll" /LD ^
  /link /DEF:"$defPath" /IMPLIB:"$buildDir\opengl32_standalone.lib" d3d12.lib dxgi.lib d3dcompiler.lib user32.lib gdi32.lib advapi32.lib psapi.lib
"@

$bat = Join-Path $buildDir "compile.bat"
[System.IO.File]::WriteAllText($bat, $cmd)
& cmd.exe /c "`"$bat`""
if ($LASTEXITCODE -ne 0) { throw "Standalone build failed ($LASTEXITCODE)" }

Copy-Item -Force "$root\shaders\omw_dlss_fsr.omwfx" "$distDir\shaders\omw_dlss_fsr.omwfx"

# Optionally stage FidelityFX runtime DLLs into dist_standalone/ if present locally (not tracked in git).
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

Write-Host "Standalone build succeeded: $outDll" -ForegroundColor Green
Get-ChildItem $distDir -Recurse -File | Select-Object FullName, Length | Format-Table -AutoSize
