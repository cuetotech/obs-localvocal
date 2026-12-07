param(
  [Parameter(Mandatory=$true)][string]$Stage
)
$ErrorActionPreference = 'Stop'
$pin = '60f6f8598257a6918ca54c8c703817e2b7ea85cf'
$repo = (Resolve-Path "$PSScriptRoot/../..").Path.Replace('\','/')
$root = Join-Path $env:RUNNER_TEMP 'lv-tc'
$source = Join-Path $root 'src'
New-Item -ItemType Directory -Path $root -Force | Out-Null
git clone --no-checkout https://github.com/handy-computer/transcribe.cpp.git $source
if ($LASTEXITCODE -ne 0) { throw 'transcribe.cpp clone failed' }
git -C $source checkout --detach $pin
if ($LASTEXITCODE -ne 0 -or (git -C $source rev-parse HEAD) -ne $pin) { throw 'Source pin mismatch' }
git -C $source submodule update --init --recursive
if ($LASTEXITCODE -ne 0) { throw 'Submodules failed' }
if (git -C $source status --porcelain) { throw 'Unexpected dirty upstream checkout' }
Add-Content -LiteralPath (Join-Path $source 'CMakeLists.txt') -Value 'include("${LOCALVOCAL_SOURCE}/tools/transcribe_cpp/worker.cmake")'
New-Item -ItemType Directory -Path $Stage -Force | Out-Null
$Stage = (Resolve-Path -LiteralPath $Stage).Path
$manifest = @{ protocol = 2; upstream_commit = $pin; source = $env:GITHUB_SHA; vulkan_sdk = '1.4.328.1'; binaries = @{} }
foreach ($device in @('cpu','vulkan')) {
  $vulkan = if ($device -eq 'vulkan') { 'ON' } else { 'OFF' }
  $build = Join-Path $root $device
  cmake -S $source -B $build -A x64 "-DLOCALVOCAL_SOURCE=$repo" "-DTRANSCRIBE_BUILD_SHARED=OFF" "-DTRANSCRIBE_BUILD_TESTS=OFF" "-DTRANSCRIBE_BUILD_EXAMPLES=OFF" "-DTRANSCRIBE_CUDA=OFF" "-DTRANSCRIBE_VULKAN=$vulkan" "-DGGML_NATIVE=OFF"
  if ($LASTEXITCODE -ne 0) { throw "transcribe.cpp $device configure failed" }
  cmake --build $build --config Release --target localvocal-transcribe-worker --parallel 2
  if ($LASTEXITCODE -ne 0) { throw "transcribe.cpp $device worker build failed" }
  $exe = Join-Path $build 'bin/Release/localvocal-transcribe-worker.exe'
  if (!(Test-Path -LiteralPath $exe)) { throw "Missing worker $device" }
  $name = "transcribe-worker-$device.exe"
  Copy-Item -LiteralPath $exe -Destination (Join-Path $Stage $name)
  $manifest.binaries[$name] = @{ sha256 = (Get-FileHash (Join-Path $Stage $name) -Algorithm SHA256).Hash.ToLowerInvariant(); backend = $device }
}
$probe = & (Join-Path $Stage 'transcribe-worker-cpu.exe') --probe
if ($LASTEXITCODE -ne 0 -or ($probe -join "`n") -notmatch 'LVTC2\|60f6f85[0-9a-f]*\|cpu') { throw 'Native CPU runtime ABI probe failed' }
$manifest | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $Stage 'runtime-manifest.json') -Encoding utf8
Copy-Item (Join-Path $source 'LICENSE') (Join-Path $Stage 'transcribe.cpp-LICENSE.txt')
$licenses = @(Get-ChildItem $source -Recurse -File | Where-Object { $_.Name -match '^(LICENSE|COPYING|NOTICE)(\.|$)' -and $_.FullName -notmatch '[\\/]\.git[\\/]' })
foreach ($file in $licenses) {
  $relative = [IO.Path]::GetRelativePath($source,$file.FullName)
  $target = Join-Path (Join-Path $Stage 'licenses') $relative
  New-Item -ItemType Directory -Force -Path (Split-Path $target) | Out-Null
  Copy-Item $file.FullName $target
}
