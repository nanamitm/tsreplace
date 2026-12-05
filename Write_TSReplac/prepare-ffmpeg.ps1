param(
    [ValidateSet('x64', 'x86')][string]$Architecture = 'x64',
    [string]$VcpkgRoot = $env:VCPKG_ROOT
)
$ErrorActionPreference = 'Stop'
if (!$VcpkgRoot) { $VcpkgRoot = 'C:\vcpkg' }
$vcpkgPath = Join-Path $VcpkgRoot 'vcpkg.exe'
if (!(Test-Path -LiteralPath $vcpkgPath)) { throw 'Specify -VcpkgRoot pointing to a bootstrapped vcpkg checkout.' }
$installRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\work\vcpkg-installed'))
$triplet = "$Architecture-windows-static"
# nvcodec and amf only add headers: the GPU driver DLLs are loaded at run time when they are used.
# qsv links the oneVPL dispatcher, which likewise loads the Intel runtime from the driver at run time.
# --recurse lets an installation made without them be rebuilt.
& $vcpkgPath install "ffmpeg[core,avcodec,avformat,avfilter,swscale,openh264,nvcodec,amf,qsv]:$triplet" --recurse "--x-install-root=$installRoot"
if ($LASTEXITCODE) { throw 'Static FFmpeg/OpenH264 build failed.' }
Write-Output (Join-Path $installRoot $triplet)
