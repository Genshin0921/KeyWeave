param([string]$OBSDirectory='C:\Program Files\obs-studio',[string]$OutputDirectory='',[Parameter(Mandatory)][string]$OBSHeaders,[Parameter(Mandatory)][string]$QtRoot,[string]$ProfessionalShaderDirectory,[string]$HeadModelDirectory)
$ErrorActionPreference='Stop'
$root=$PSScriptRoot
$vswhere="${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs=& $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if(-not $vs){throw 'MSVC x64 tools not found'}
$vc=Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$obsDll=Join-Path $OBSDirectory 'bin\64bit\obs.dll'
if(-not(Test-Path -LiteralPath $obsDll)){throw "Missing $obsDll"}
$headers=(Resolve-Path -LiteralPath $OBSHeaders).Path
$qt=(Resolve-Path -LiteralPath $QtRoot).Path
$frontendHeaders=Join-Path (Split-Path $headers -Parent) 'UI/obs-frontend-api'
$frontendDll=Join-Path $OBSDirectory 'bin/64bit/obs-frontend-api.dll'
if(!(Test-Path -LiteralPath "$frontendHeaders/obs-frontend-api.h") -or !(Test-Path -LiteralPath $frontendDll)){throw 'OBS frontend API headers and DLL are required'}
foreach($module in @('Qt6Core','Qt6Gui','Qt6Widgets')){
    if(!(Test-Path -LiteralPath "$qt/lib/$module.lib")){throw "Qt SDK is missing $module.lib"}
}

if(-not(Test-Path -LiteralPath "$headers\obs-module.h")){throw 'Pinned OBS 30.0.2 source headers missing'}
$build=[IO.Path]::GetFullPath($(if($OutputDirectory){$OutputDirectory}else{Join-Path $root 'build'}))
$definition=''
$winrt=''
$winrtLink=''
$professional=@(
    'pik_alpha_c1_autolevel_18018fc65','obs909_edge_box_18016d567','obs909_edge_tensor_fast_18016d6b4',
    'box_filter_c1_x_180174a19','box_filter_c1_y_180174a88','obs909_fused_pik_v3_18016f392',
    'grade_alpha_c1_180186f95','obs909_two_pik_v3_fxaa_18016f401','obs909_extract_alpha_18016da92',
    'erode_dilate_180183c55','despill_18017f6cf'
)
if($ProfessionalShaderDirectory){
    if((Split-Path -Leaf $build) -notmatch '^build-keyweave-professional-'){
        throw 'Use a separate build-keyweave-professional-* output directory'
    }
    $ProfessionalShaderDirectory=(Resolve-Path -LiteralPath $ProfessionalShaderDirectory).Path
    foreach($name in $professional){
        if(!(Test-Path -LiteralPath "$ProfessionalShaderDirectory/$name.effect.readable")){
            throw "Missing professional preview resource: $name"
        }
    }
    $sdkRoot="${env:ProgramFiles(x86)}/Windows Kits/10/Include"
    $winSdk=Get-ChildItem -LiteralPath $sdkRoot -Directory |
        Where-Object { Test-Path -LiteralPath "$($_.FullName)/cppwinrt/winrt/Windows.Media.FaceAnalysis.h" } |
        Sort-Object {[version]$_.Name} -Descending | Select-Object -First 1
    if(!$winSdk){throw 'Windows SDK C++/WinRT headers required for local head tracking'}
    $winrt=' /std:c++20 /Zc:char8_t- /I "'+$winSdk.FullName+'/cppwinrt"'
    $winrtLink=' windowsapp.lib'
    $definition=' /D CYANMIRROR_EXPERIMENTAL_FUSED'
}
$moduleName='cyanmirror-classic-camera'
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
    & $env:ComSpec /d /c ('call "'+$vc+'" >nul && dumpbin /nologo /exports "'+$frontendDll+'" > "'+$build+'\frontend-exports.txt"')
    if($LASTEXITCODE){throw 'Frontend export scan failed'}
    $frontendNames=Get-Content -LiteralPath "$build/frontend-exports.txt" | ForEach-Object {
        if($_ -match '^\s+\d+\s+[0-9A-F]+\s+[0-9A-F]{8}\s+(\S+)'){ $Matches[1] }
    }
    if('obs_frontend_add_dock_by_id' -notin $frontendNames){throw 'OBS frontend must support native plugin docks (OBS 30+)'}
    @('LIBRARY obs-frontend-api.dll','EXPORTS')+$frontendNames | Set-Content -LiteralPath "$build/frontend.def" -Encoding ascii
    & $env:ComSpec /d /c ('call "'+$vc+'" >nul && lib /nologo /def:"'+$build+'\frontend.def" /machine:x64 /out:"'+$build+'\frontend.lib"')
    if($LASTEXITCODE){throw 'Frontend import library generation failed'}
    $bridge=Join-Path $root '..\denoise\obs_bridge\obs_denoise_bridge.cpp'
    $filter=Join-Path $root '..\denoise\gpu\denoise_gpu.cpp'
    $dll=Join-Path $build "$moduleName.dll"
    & $env:ComSpec /d /c ('call "'+$vc+'" >nul && lib /nologo /def:"'+$build+'\obs.def" /machine:x64 /out:"'+$build+'\obs.lib" && cl /nologo /std:c++17 /O2 /EHsc /MD /LD /utf-8 /D WIN32 /D KEYWEAVE_OBS_DOCK'+$definition+$winrt+' /D QT_NO_KEYWORDS /permissive- /Zc:__cplusplus /I "'+$headers+'" /I "'+$frontendHeaders+'" /I "'+$qt+'\include" /I "'+$qt+'\include\QtCore" /I "'+$qt+'\include\QtGui" /I "'+$qt+'\include\QtWidgets" camera_module.cpp keyweave_dock.cpp empty_calibration.cpp "'+$bridge+'" "'+$filter+'" /Fo:"'+$build+'\\" /Fe:"'+$dll+'" /link "'+$build+'\obs.lib" "'+$build+'\frontend.lib" /LIBPATH:"'+$qt+'\lib" Qt6Core.lib Qt6Gui.lib Qt6Widgets.lib d3d11.lib d3dcompiler.lib dxgi.lib windowscodecs.lib ole32.lib'+$winrtLink)
    if($LASTEXITCODE){throw 'Camera module build failed'}
    New-Item -ItemType Directory -Force "$build\data" | Out-Null
    Copy-Item -LiteralPath "$root\data\classic-core.effect" -Destination "$build\data\classic-core.effect" -Force
    Copy-Item -LiteralPath "$root\data\classic-edge.effect" -Destination "$build\data\classic-edge.effect" -Force
    Copy-Item -LiteralPath "$root\..\denoise\conversion\pack16_yuv.effect","$root\..\denoise\conversion\reverse16_yuv.effect","$root\..\denoise\gpu\denoise.hlsl","$root\..\denoise\obs_bridge\bridge.hlsl" -Destination "$build\data" -Force
    if($ProfessionalShaderDirectory){
        New-Item -ItemType Directory -Force "$build/data/fused" | Out-Null
        Copy-Item -LiteralPath "$root/data/professional-matte-temporal.effect" -Destination "$build/data/fused/" -Force
        Copy-Item -LiteralPath "$root/data/professional-regional.effect" -Destination "$build/data/fused/" -Force
        if($HeadModelDirectory){
            $head=Join-Path $build 'data/fused/head'
            New-Item -ItemType Directory -Force $head | Out-Null
            foreach($name in ('11n-head-320.onnx','onnxruntime.dll','onnxruntime_providers_shared.dll','MODEL-NOTICE.txt','AGPL-3.0.txt','ONNXRUNTIME-LICENSE.txt','ONNXRUNTIME-THIRD-PARTY.txt')){
                Copy-Item -LiteralPath "$HeadModelDirectory/$name" -Destination $head -Force
            }
        }
        foreach($name in $professional){
            Copy-Item -LiteralPath "$ProfessionalShaderDirectory/$name.effect.readable" -Destination "$build/data/fused/$name.effect.readable" -Force
        }
    }
    & python "$root\..\denoise\obs_bridge\generate_default_lut.py" "$build\data\denoise-lut-2-2-6.i32"
    if($LASTEXITCODE){throw 'Independent LUT data generation failed'}
    & $env:ComSpec /d /c ('call "'+$vc+'" >nul && dumpbin /nologo /exports "'+$dll+'" > "'+$build+'\module-exports.txt" && dumpbin /nologo /dependents "'+$dll+'" > "'+$build+'\module-dependents.txt"')
    if($LASTEXITCODE){throw 'Module static validation failed'}
    Get-FileHash -LiteralPath $dll
} finally {Pop-Location}
