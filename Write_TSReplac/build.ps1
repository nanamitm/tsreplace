param(
    [ValidateSet('x64', 'x86')][string]$Architecture = 'x64',
    [ValidateSet('Release', 'Debug')][string]$Configuration = 'Release',
    [switch]$SkipTests,
    [switch]$CLIOnly,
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
$buildArguments = @('--build', $buildPath, '--config', $Configuration)
if ($CLIOnly) { $buildArguments += @('--target', 'tsreplace') }
& $cmakePath @buildArguments
if ($LASTEXITCODE) { throw 'Build failed.' }
if (!$SkipTests) {
    $ctestPath = Join-Path (Split-Path $cmakePath) 'ctest.exe'
    $testArguments = @('--test-dir', $buildPath, '-C', $Configuration, '--output-on-failure')
    if ($CLIOnly) { $testArguments += @('-R', '^cli_static_') }
    & $ctestPath @testArguments
    if ($LASTEXITCODE) { throw 'Tests failed.' }
}
if (!$CLIOnly) {
    Write-Output (Join-Path $buildPath "$Configuration\Write_TSReplac.dll")
    Write-Output (Join-Path $buildPath "$Configuration\TSReplacHost.exe")
}
Write-Output (Join-Path $buildPath "$Configuration\tsreplace.exe")
