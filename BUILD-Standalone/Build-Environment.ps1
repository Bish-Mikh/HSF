function Use-ArchiveBuildEnvironment {
    param([string]$ToolchainRoot, [string]$Work)
    foreach ($directory in $ToolchainRoot,$Work) {
        if ([IO.Path]::GetPathRoot([IO.Path]::GetFullPath($directory)) -ne 'D:\') {
            throw 'Use D: for the archive toolchain and build output.'
        }
    }
    $vc=Join-Path $ToolchainRoot 'Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC\14.44.35207'
    $sdk=Join-Path $ToolchainRoot 'Program Files\Windows Kits\10'
    $version='10.0.26100.0'
    $bin=Join-Path $vc 'bin\Hostx64\x64'
    $cmake=Join-Path $ToolchainRoot 'PortableToolchain\CMake\bin\cmake.exe'
    $ninja=Join-Path $ToolchainRoot 'PortableToolchain\Ninja\bin\ninja.exe'
    if (!(Test-Path -LiteralPath "$bin\cl.exe")) { throw "MSVC 14.44.35207 is missing from $ToolchainRoot." }
    New-Item -ItemType Directory -Force -Path $Work | Out-Null
    $env:TEMP=$env:TMP=$env:LOCALAPPDATA=$env:APPDATA=$Work
    $env:CL=''; $env:LINK=''
    $env:PATH="$bin;$sdk\bin\$version\x64;$env:PATH"
    $env:INCLUDE="$vc\include;$sdk\Include\$version\ucrt;$sdk\Include\$version\shared;$sdk\Include\$version\um;$sdk\Include\$version\winrt"
    $env:LIB="$vc\lib\x64;$sdk\Lib\$version\ucrt\x64;$sdk\Lib\$version\um\x64"
    [pscustomobject]@{ Bin=$bin; CMake=$cmake; Ninja=$ninja }
}
