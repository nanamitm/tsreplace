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
& $vcpkgPath install "ffmpeg[core,avcodec,avformat,avfilter,swscale,openh264]:$triplet" "--x-install-root=$installRoot"
if ($LASTEXITCODE) { throw 'Static FFmpeg/OpenH264 build failed.' }
Write-Output (Join-Path $installRoot $triplet)
