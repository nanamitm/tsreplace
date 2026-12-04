param(
    [ValidateSet('x64', 'x86')][string]$Architecture = 'x64',
    [ValidateSet('Release', 'Debug')][string]$Configuration = 'Release',
    [switch]$SkipTests,
    [string]$FFmpegRoot
)
$ErrorActionPreference = 'Stop'
& (Join-Path $PSScriptRoot 'Write_TSReplac\build.ps1') -Architecture $Architecture -Configuration $Configuration -CLIOnly -SkipTests:$SkipTests -FFmpegRoot $FFmpegRoot
