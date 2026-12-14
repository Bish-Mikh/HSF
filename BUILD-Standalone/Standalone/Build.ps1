param(
    [string]$ToolchainRoot='D:\EWDK_26100_250904',
    [string]$BuildRoot=(Join-Path (Split-Path -Parent $PSScriptRoot) 'build-local\Standalone')
)
$ErrorActionPreference='Stop'
$root=Split-Path -Parent $PSScriptRoot
. (Join-Path $root 'Build-Environment.ps1')
$tools=Use-ArchiveBuildEnvironment -ToolchainRoot $ToolchainRoot -Work $BuildRoot
$source=Join-Path $PSScriptRoot 'src'
$sl=Join-Path $root 'Streamline SDK\include'
$hde=Join-Path $PSScriptRoot 'third_party\minhook\src\hde\hde64.c'
$binDir=Join-Path $PSScriptRoot 'Binaries'
New-Item -ItemType Directory -Force -Path $binDir | Out-Null

Push-Location $BuildRoot
try {
    $compileArgs=@('/c','/nologo','/MT','/O2','/std:c++20','/EHsc','/DNOMINMAX','/DWIN32_LEAN_AND_MEAN',
      '/DUNICODE','/D_UNICODE',"/I$sl",
      "$source\loader.cpp","$source\fractional_fg.cpp","$source\hook_patch.cpp",
      "$source\safe_try.cpp","$source\candidate_bicubic.cpp",$hde)
    & "$($tools.Bin)\cl.exe" @compileArgs
    if($LASTEXITCODE) { throw "Shared core compilation failed with exit $LASTEXITCODE." }

    $coreObjs=@(
      (Join-Path $BuildRoot 'loader.obj'),
      (Join-Path $BuildRoot 'fractional_fg.obj'),
      (Join-Path $BuildRoot 'hook_patch.obj'),
      (Join-Path $BuildRoot 'safe_try.obj'),
      (Join-Path $BuildRoot 'candidate_bicubic.obj'),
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
          '/link',"/DEF:$defFile","/OUT:$outDll",'bcrypt.lib','user32.lib','advapi32.lib')
        & "$($tools.Bin)\cl.exe" @linkArgs
        if($LASTEXITCODE) { throw "Build failed for $name.dll with exit $LASTEXITCODE." }
        $destDll=Join-Path $binDir ("$name.dll")
        Copy-Item -LiteralPath $outDll -Destination $destDll -Force
        $built += (Get-Item -LiteralPath $destDll)
    }
    $built
} finally { Pop-Location }
