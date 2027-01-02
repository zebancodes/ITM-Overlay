# Build WGC_HDR_ITM.exe using MSVC x64 C++20 and Windows SDK 10.0.26100.0 (or newest installed).
# Option A only (DirectComposition, DX GUID helper, and common-dialog libs omitted).
# All intermediates (.obj) live in a GUID %TEMP% directory deleted in finally {}.
$ErrorActionPreference = 'Stop'

$vcEntry = Get-ChildItem "$env:ProgramFiles\Microsoft Visual Studio\*\*\VC\Tools\MSVC\*" -Directory -ErrorAction SilentlyContinue |
    Where-Object { Test-Path "$($_.FullName)\bin\Hostx64\x64\cl.exe" } |
    Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1

if (-not $vcEntry) {
    throw 'MSVC x64 toolset not found'
}
$vc = $vcEntry.FullName

$kits = "$env:SystemDrive\Program Files (x86)\Windows Kits\10"
$preferredVer = '10.0.26100.0'
$ver = $null
if (Test-Path "$kits\Include\$preferredVer\cppwinrt\winrt\Windows.Graphics.Capture.h") {
    $ver = $preferredVer
} else {
    $sdkEntry = Get-ChildItem "$kits\Include\*" -Directory -ErrorAction SilentlyContinue |
        Where-Object {
            $_.Name -match '^\d+\.\d+\.\d+\.\d+$' -and
            (Test-Path "$($_.FullName)\cppwinrt\winrt\Windows.Graphics.Capture.h")
        } |
        Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
    if ($sdkEntry) {
        $ver = $sdkEntry.Name
    }
}

if (-not $ver) {
    throw "Windows SDK cppwinrt headers (Windows.Graphics.Capture.h) not found under $kits\Include"
}
$inc = "$kits\Include\$ver"
$lib = "$kits\Lib\$ver"

$rcExe = "$kits\bin\$ver\x64\rc.exe"
if (-not (Test-Path $rcExe)) {
    $rcExe = "$kits\bin\x64\rc.exe"
}
if (-not (Test-Path $rcExe)) {
    throw "Windows SDK rc.exe not found under $kits\bin"
}
$rcDir = Split-Path -Parent $rcExe

$oldPath = $env:Path
$oldTemp = $env:TEMP
$oldTmp  = $env:TMP
$guidName = "wgc_itm_obj_" + [guid]::NewGuid().ToString("N")
$tempRoot = [System.IO.Path]::GetTempPath()
$objDir = Join-Path $tempRoot $guidName
New-Item -ItemType Directory -Path $objDir -Force | Out-Null

Push-Location $PSScriptRoot
try {
    $env:Path = "$vc\bin\Hostx64\x64;$rcDir;$oldPath"
    $env:TEMP = $objDir
    $env:TMP  = $objDir

    $includes = @(
        "/I$PSScriptRoot\src",
        "/I$vc\include",
        "/I$inc\ucrt",
        "/I$inc\shared",
        "/I$inc\um",
        "/I$inc\winrt",
        "/I$inc\cppwinrt"
    )
    $libPaths = @(
        "/LIBPATH:$vc\lib\x64",
        "/LIBPATH:$lib\ucrt\x64",
        "/LIBPATH:$lib\um\x64"
    )

    $sources = @(
        'src\main.cpp',
        'src\display.cpp',
        'src\capture.cpp',
        'src\presenter.cpp',
        'src\gpu_pipeline.cpp',
        'src\telemetry.cpp',
        'src\profiles.cpp',
        'src\ui_mask.cpp',
        'src\hud_learner.cpp',
        'src\render_loop.cpp',
        'src\overlay.cpp',
        'src\ui_renderer.cpp',
        'src\studio.cpp',
        'src\selftest.cpp',
        'src\smoke.cpp',
        'src\screenshot.cpp',
        'src\analysis_hud.cpp'
    )

    $winLibs = @(
        'windowsapp.lib',
        'd3d11.lib',
        'dxgi.lib',
        'd3dcompiler.lib',
        'd2d1.lib',
        'dwrite.lib',
        'dwmapi.lib',
        'user32.lib',
        'gdi32.lib',
        'ole32.lib',
        'shell32.lib',
        'imm32.lib',
        'windowscodecs.lib'
    )

    $iconPath = Join-Path $PSScriptRoot 'src\app_icon.ico'
    if (-not (Test-Path $iconPath)) {
        throw 'src\app_icon.ico missing'
    }
    $resFile = Join-Path $objDir 'app.res'
    & $rcExe /nologo "/I$PSScriptRoot\src" /fo "$resFile" "$PSScriptRoot\src\app.rc"
    if ($LASTEXITCODE -ne 0) {
        throw "rc.exe failed ($LASTEXITCODE)"
    }

    & "$vc\bin\Hostx64\x64\cl.exe" /nologo /std:c++20 /O2 /EHsc /permissive- /utf-8 /MT /W4 /WX `
        /DNOMINMAX /DUNICODE /D_UNICODE /D_WIN32_WINNT=0x0A00 `
        "/Fo$objDir\" @includes @sources /Fe:WGC_HDR_ITM.exe `
        /link /INCREMENTAL:NO /SUBSYSTEM:WINDOWS "$resFile" @libPaths @winLibs

    if ($LASTEXITCODE -ne 0) {
        throw "cl.exe failed ($LASTEXITCODE)"
    }

    if (-not (Test-Path (Join-Path $PSScriptRoot 'shaders.hlsl'))) {
        throw 'shaders.hlsl missing next to WGC_HDR_ITM.exe'
    }
    if (-not (Test-Path (Join-Path $PSScriptRoot 'presets\Default.json'))) {
        throw 'presets\Default.json missing next to WGC_HDR_ITM.exe'
    }

    Write-Host "Built WGC_HDR_ITM.exe cleanly (/W4 /WX; intermediates cleaned)."
} finally {
    Pop-Location
    $env:Path = $oldPath
    $env:TEMP = $oldTemp
    $env:TMP  = $oldTmp
    if (Test-Path -LiteralPath $objDir) {
        $resolved = (Resolve-Path -LiteralPath $objDir).Path
        $expectedParent = (Resolve-Path -LiteralPath $tempRoot).Path.TrimEnd('\')
        $actualParent = (Split-Path -Parent $resolved).TrimEnd('\')
        if ($actualParent -eq $expectedParent -and (Split-Path -Leaf $resolved) -eq $guidName) {
            Remove-Item -LiteralPath $resolved -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}
