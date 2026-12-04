param([string]$OBSDirectory='C:\Program Files\obs-studio',[string]$OutputDirectory='',[Parameter(Mandatory)][string]$OBSHeaders)
$ErrorActionPreference='Stop'
$root=$PSScriptRoot
$vswhere="${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs=& $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if(-not $vs){throw 'MSVC x64 tools not found'}
$vc=Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$obsDll=Join-Path $OBSDirectory 'bin\64bit\obs.dll'
if(-not(Test-Path -LiteralPath $obsDll)){throw "Missing $obsDll"}
$headers=(Resolve-Path -LiteralPath $OBSHeaders).Path
if(-not(Test-Path -LiteralPath "$headers\obs-module.h")){throw 'Pinned OBS 30.0.2 source headers missing'}
$build=[IO.Path]::GetFullPath($(if($OutputDirectory){$OutputDirectory}else{Join-Path $root 'build'}))
$moduleName='cyanmirror-classic-filter'
New-Item -ItemType Directory -Force $build | Out-Null
Push-Location -LiteralPath $root
try {
    & $env:ComSpec /d /c ('call "'+$vc+'" >nul && dumpbin /nologo /exports "'+$obsDll+'" > "'+$build+'\obs-exports.txt"')
    if($LASTEXITCODE){throw 'dumpbin exports failed'}
    $names=Get-Content -LiteralPath "$build\obs-exports.txt" | ForEach-Object {
        if($_ -match '^\s+\d+\s+[0-9A-F]+\s+[0-9A-F]{8}\s+(\S+)'){ $Matches[1] }
    }
    if($names.Count -lt 100){throw 'Unexpected OBS export inventory'}
    @('LIBRARY obs.dll','EXPORTS')+$names | Set-Content -LiteralPath "$build\obs.def" -Encoding ascii
    $bridge=Join-Path $root '..\denoise\obs_bridge\obs_denoise_bridge.cpp'
    $filter=Join-Path $root '..\denoise\gpu\denoise_gpu.cpp'
    $calibration=Join-Path $root '..\obs_camera\empty_calibration.cpp'
    $dll=Join-Path $build "$moduleName.dll"
    & $env:ComSpec /d /c ('call "'+$vc+'" >nul && lib /nologo /def:"'+$build+'\obs.def" /machine:x64 /out:"'+$build+'\obs.lib" && cl /nologo /std:c++17 /O2 /EHsc /MD /LD /utf-8 /D WIN32 /I "'+$headers+'" filter_module.cpp "'+$bridge+'" "'+$filter+'" "'+$calibration+'" /Fo:"'+$build+'\\" /Fe:"'+$dll+'" /link "'+$build+'\obs.lib" d3d11.lib d3dcompiler.lib dxgi.lib')
    if($LASTEXITCODE){throw 'Filter module build failed'}
    New-Item -ItemType Directory -Force "$build\data" | Out-Null
    Copy-Item -LiteralPath "$root\..\obs_camera\data\classic-core.effect" -Destination "$build\data\classic-core.effect" -Force
    Copy-Item -LiteralPath "$root\..\obs_camera\data\classic-edge.effect" -Destination "$build\data\classic-edge.effect" -Force
    Copy-Item -LiteralPath "$root\..\denoise\conversion\pack16_yuv.effect","$root\..\denoise\conversion\reverse16_yuv.effect","$root\..\denoise\gpu\denoise.hlsl","$root\..\denoise\obs_bridge\bridge.hlsl" -Destination "$build\data" -Force
    & python "$root\..\denoise\obs_bridge\generate_default_lut.py" "$build\data\denoise-lut-2-2-6.i32"
    if($LASTEXITCODE){throw 'Independent LUT data generation failed'}
    & $env:ComSpec /d /c ('call "'+$vc+'" >nul && dumpbin /nologo /exports "'+$dll+'" > "'+$build+'\module-exports.txt" && dumpbin /nologo /dependents "'+$dll+'" > "'+$build+'\module-dependents.txt"')
    if($LASTEXITCODE){throw 'Module static validation failed'}
    Get-FileHash -LiteralPath $dll
} finally {Pop-Location}


