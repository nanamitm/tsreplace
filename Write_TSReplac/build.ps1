param(
    [ValidateSet('x64', 'x86')][string]$Architecture = 'x64',
    [ValidateSet('Release', 'Debug')][string]$Configuration = 'Release',
    [switch]$SkipTests,
    [string]$FFmpegRoot
)
$ErrorActionPreference = 'Stop'
$cmakeCommand = Get-Command cmake -ErrorAction SilentlyContinue
if ($cmakeCommand) {
    $cmakePath = $cmakeCommand.Source
} else {
    $vswherePath = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vsPath = & $vswherePath -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    $cmakePath = Join-Path $vsPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
}
if (!(Test-Path -LiteralPath $cmakePath)) { throw 'Install CMake and Visual Studio C++ build tools.' }
$platform = if ($Architecture -eq 'x64') { 'x64' } else { 'Win32' }
$buildPath = Join-Path $PSScriptRoot "build\$Architecture"
$arguments = @('-S', $PSScriptRoot, '-B', $buildPath, '-A', $platform)
if ($FFmpegRoot) { $arguments += "-DFFMPEG_STATIC_ROOT=$FFmpegRoot" }
& $cmakePath @arguments
if ($LASTEXITCODE) { throw 'CMake configure failed.' }
& $cmakePath --build $buildPath --config $Configuration
if ($LASTEXITCODE) { throw 'Build failed.' }
if (!$SkipTests) {
    $ctestPath = Join-Path (Split-Path $cmakePath) 'ctest.exe'
    & $ctestPath --test-dir $buildPath -C $Configuration --output-on-failure
    if ($LASTEXITCODE) { throw 'Tests failed.' }
}
Write-Output (Join-Path $buildPath "$Configuration\Write_TSReplac.dll")
Write-Output (Join-Path $buildPath "$Configuration\TSReplacHost.exe")
