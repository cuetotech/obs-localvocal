# Build pinned upstream in a separate directory; no OBS installation or model downloads.
param(
  [Parameter(Mandatory=$true)][string]$Root,
  [ValidateSet('cpu','vulkan','cuda')][string]$Backend = 'vulkan'
)
$ErrorActionPreference = 'Stop'
$pin = '60f6f8598257a6918ca54c8c703817e2b7ea85cf'
if (Test-Path -LiteralPath $Root) { throw 'Choose a new empty runtime directory; no existing checkout overwritten.' }
New-Item -ItemType Directory -Path $Root | Out-Null
$Root = (Resolve-Path -LiteralPath $Root).Path
$source = Join-Path $Root 'source'
git clone https://github.com/handy-computer/transcribe.cpp.git $source
if ($LASTEXITCODE -ne 0) { throw 'Clone failed' }
git -C $source checkout --detach $pin
if ($LASTEXITCODE -ne 0 -or (git -C $source rev-parse HEAD) -ne $pin) { throw 'Source pin mismatch' }
git -C $source submodule update --init --recursive
if ($LASTEXITCODE -ne 0) { throw 'Submodule checkout failed' }
$vulkan = if ($Backend -eq 'vulkan') { 'ON' } else { 'OFF' }
$cuda = if ($Backend -eq 'cuda') { 'ON' } else { 'OFF' }
$build = Join-Path $source 'build-shared'
cmake -S $source -B $build -A x64 "-DTRANSCRIBE_BUILD_SHARED=ON" "-DTRANSCRIBE_BUILD_TESTS=OFF" "-DTRANSCRIBE_VULKAN=$vulkan" "-DTRANSCRIBE_CUDA=$cuda"
if ($LASTEXITCODE -ne 0) { throw 'Configure failed' }
cmake --build $build --config Release --target transcribe
if ($LASTEXITCODE -ne 0) { throw 'Runtime build failed' }
$libs = @(Get-ChildItem -LiteralPath $build -Recurse -File -Filter 'transcribe.dll' | Where-Object { $_.FullName -match '[\\/]Release[\\/]' })
if ($libs.Count -ne 1) { throw 'Cannot uniquely locate transcribe.dll; inspect build output.' }
$tokenPath = Join-Path $Root 'token.txt'
$token = [byte[]]::new(32)
[System.Security.Cryptography.RandomNumberGenerator]::Fill($token)
[System.IO.File]::WriteAllText($tokenPath, [Convert]::ToHexString($token).ToLowerInvariant())
$env:TRANSCRIBE_LIBRARY = $libs[0].FullName
$env:PYTHONPATH = Join-Path $source 'bindings/python/src'
$dirs = @(Get-ChildItem -LiteralPath $build -Recurse -File -Filter '*.dll' | ForEach-Object DirectoryName | Sort-Object -Unique)
$env:PATH = ($dirs -join ';') + ';' + $env:PATH
Write-Output "Runtime and token file prepared. Keep this PowerShell session open."
Write-Output "Token file: $tokenPath (keep local and private)"
python (Join-Path $PSScriptRoot 'service.py') --list-devices
if ($LASTEXITCODE -ne 0) { throw 'Pinned binding/device probe failed' }
