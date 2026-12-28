param(
    [string]$ToolchainRoot='D:\EWDK_26100_250904',
    [string]$BuildRoot=(Join-Path (Split-Path -Parent $PSScriptRoot) 'build-local\Standalone')
)
$ErrorActionPreference='Stop'
$root=Split-Path -Parent $PSScriptRoot
$repoRoot=Split-Path -Parent $root
. (Join-Path $root 'Build-Environment.ps1')
$tools=Use-ArchiveBuildEnvironment -ToolchainRoot $ToolchainRoot -Work $BuildRoot
$source=Join-Path $PSScriptRoot 'src'
$sl=Join-Path $root 'Streamline SDK\include'
$ngx=Join-Path $root 'Streamline SDK\external\ngx-sdk\include'
$hsfSrc=Join-Path $repoRoot 'BUILD-HSF\HSF\src'
$hde=Join-Path $PSScriptRoot 'third_party\minhook\src\hde\hde64.c'
$binDir=Join-Path $PSScriptRoot 'Binaries'
New-Item -ItemType Directory -Force -Path $binDir | Out-Null

Push-Location $BuildRoot
try {
    $compileArgs=@('/c','/nologo','/MT','/O2','/std:c++20','/EHsc','/DNOMINMAX','/DWIN32_LEAN_AND_MEAN',
      '/DUNICODE','/D_UNICODE','/DHSF_STANDALONE_NO_RESHADE',
      "/I$source","/I$sl","/I$ngx","/I$hsfSrc",
      "$source\loader.cpp","$source\fractional_fg.cpp","$source\hook_patch.cpp",
      "$source\safe_try.cpp","$source\candidate_bicubic.cpp","$source\standalone_reflex2.cpp",
      "$hsfSrc\ngx_input.cpp","$hsfSrc\depth_fit.cpp",
      "$hsfSrc\reflex2\camera.cpp","$hsfSrc\reflex2\feed.cpp",
      "$hsfSrc\reflex2\mouse.cpp","$hsfSrc\reflex2\mouse_reader.cpp",
      "$hsfSrc\reflex2\reflex2.cpp","$hsfSrc\reflex2\warp.cpp",
      $hde)
    & "$($tools.Bin)\cl.exe" @compileArgs
    if($LASTEXITCODE) { throw "Shared core compilation failed with exit $LASTEXITCODE." }

    $coreObjs=@(
      (Join-Path $BuildRoot 'loader.obj'),
      (Join-Path $BuildRoot 'fractional_fg.obj'),
      (Join-Path $BuildRoot 'hook_patch.obj'),
      (Join-Path $BuildRoot 'safe_try.obj'),
      (Join-Path $BuildRoot 'candidate_bicubic.obj'),
      (Join-Path $BuildRoot 'standalone_reflex2.obj'),
      (Join-Path $BuildRoot 'ngx_input.obj'),
      (Join-Path $BuildRoot 'depth_fit.obj'),
      (Join-Path $BuildRoot 'camera.obj'),
      (Join-Path $BuildRoot 'feed.obj'),
      (Join-Path $BuildRoot 'mouse.obj'),
      (Join-Path $BuildRoot 'mouse_reader.obj'),
      (Join-Path $BuildRoot 'reflex2.obj'),
      (Join-Path $BuildRoot 'warp.obj'),
      (Join-Path $BuildRoot 'hde64.obj')
    )

    $targets=@('xinput1_3','xinput1_4','version')
    $built=@()
    foreach ($name in $targets) {
        $proxySrc=Join-Path $source ("proxy_$name.cpp")
        $defFile=Join-Path $source ("$name.def")
        $outDll=Join-Path $BuildRoot ("$name.dll")
        $linkArgs=@('/nologo','/LD','/MT','/O2','/std:c++20','/EHsc','/DNOMINMAX','/DWIN32_LEAN_AND_MEAN',
          '/DUNICODE','/D_UNICODE',$proxySrc) + $coreObjs + @(
          '/link',"/DEF:$defFile","/OUT:$outDll",
          'bcrypt.lib','user32.lib','advapi32.lib','d3d12.lib','dxgi.lib','d3dcompiler.lib','hid.lib','version.lib')
        & "$($tools.Bin)\cl.exe" @linkArgs
        if($LASTEXITCODE) { throw "Build failed for $name.dll with exit $LASTEXITCODE." }
        $destDll=Join-Path $binDir ("$name.dll")
        Copy-Item -LiteralPath $outDll -Destination $destDll -Force
        $built += (Get-Item -LiteralPath $destDll)
    }
    $built
} finally { Pop-Location }
