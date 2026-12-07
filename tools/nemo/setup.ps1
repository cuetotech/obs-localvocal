# Explicit setup only; nothing is downloaded when OBS starts.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidateSet('Build','Download','Serve')][string]$Action,
    [Parameter(Mandatory)][string]$Root,
    [ValidateRange(1024,65535)][int]$Port = 8080,
    [ValidateSet(0,1,3,6,13)][int]$RightContext = 1,
    [ValidateRange(200,2000)][int]$EndpointMs = 800
)
$ErrorActionPreference = 'Stop'
$runtimeRevision = 'abb0523d8c9cd47737ebf0f6cbe389e5537ff0f8'
$modelRevision = '1c8deaecc64b91f034d73e08dd8b64625eb3395d'
$modelName = 'nemotron-3.5-asr-streaming-0.6b.q8_0.gguf'
$modelHash = 'a5c435f294eea8f88ce68dd27b8c3bfea7f777cb2fbba04fcd30eaa555f429ae'
$Root = [IO.Path]::GetFullPath($Root)
$source = Join-Path $Root 'source'
$build = Join-Path $Root 'runtime-build'
$model = Join-Path $Root $modelName
function Assert-Model {
    if (-not (Test-Path -LiteralPath $model -PathType Leaf)) { throw 'Run explicit Download first.' }
    if ((Get-Item -LiteralPath $model).Length -ne 741548352) { throw 'Model size mismatch' }
    if ((Get-FileHash -LiteralPath $model -Algorithm SHA256).Hash.ToLowerInvariant() -ne $modelHash) {
        throw 'Model SHA256 mismatch'
    }
}
function Assert-Source {
    if (-not (Test-Path -LiteralPath (Join-Path $source '.git'))) { throw 'Run explicit Build first.' }
    $actual = & git -C $source rev-parse HEAD
    if ($LASTEXITCODE -ne 0 -or $actual -ne $runtimeRevision) { throw 'Runtime revision mismatch; use a fresh Root.' }
    # The pinned build driver applies upstream patches inside llama.cpp.
    # Do not accept unexpected edits in the parent source tree.
    & git -C $source diff --quiet --ignore-submodules=all HEAD --
    if ($LASTEXITCODE -ne 0) { throw 'Unexpected runtime source edits' }
}
switch ($Action) {
    'Build' {
        New-Item -ItemType Directory -Path $Root -Force | Out-Null
        if (-not (Test-Path -LiteralPath $source)) {
            & git clone --no-checkout 'https://github.com/NVIDIA/NeMo-Speech.cpp.git' $source
            if ($LASTEXITCODE -ne 0) { throw 'git clone failed' }
            & git -C $source checkout --detach $runtimeRevision
            if ($LASTEXITCODE -ne 0) { throw 'git checkout failed' }
        }
        Assert-Source
        Push-Location $source
        try {
            & .\scripts\windows\build.ps1 -Backend cuda -Profile asr -Http -Architecture x64 -CudaArch 89 -BuildDir $build -Config Release
            if ($LASTEXITCODE -ne 0) { throw 'NeMo build failed' }
        } finally { Pop-Location }
        if (-not (Test-Path -LiteralPath (Join-Path $build 'bin\nemo-speech.exe'))) { throw 'Runtime executable missing' }
    }
    'Download' {
        New-Item -ItemType Directory -Path $Root -Force | Out-Null
        if (Test-Path -LiteralPath $model) { Assert-Model; break }
        Write-Host 'Model license: https://huggingface.co/nvidia/nemotron-3.5-asr-streaming-0.6b'
        $temp = "$model.partial"
        try {
            $url = "https://huggingface.co/nvidia/nemotron-3.5-asr-streaming-0.6b/resolve/$modelRevision/$modelName"
            Invoke-WebRequest -Uri $url -OutFile $temp
            if ((Get-Item -LiteralPath $temp).Length -ne 741548352 -or
                (Get-FileHash -LiteralPath $temp -Algorithm SHA256).Hash.ToLowerInvariant() -ne $modelHash) {
                throw 'Pinned model integrity check failed'
            }
            Move-Item -LiteralPath $temp -Destination $model
        } finally {
            if (Test-Path -LiteralPath $temp) { Remove-Item -LiteralPath $temp }
        }
        Assert-Model
    }
    'Serve' {
        Assert-Source
        Assert-Model
        $exe = Join-Path $build 'bin\nemo-speech.exe'
        if (-not (Test-Path -LiteralPath $exe)) { throw 'Run explicit Build first.' }
        if ($env:NEMO_SPEECH_HTTP_API_KEY) { throw 'Unset server API key for this keyless loopback experiment.' }
        # Absolute local model path, no alias-based model resolution or automatic download.
        # No API key and no remote bind; do not expose the service through a proxy.
        Push-Location (Split-Path -Parent $exe)
        try {
            & $exe serve --host 127.0.0.1 --port $Port --asr.model.path $model --asr.model.name somang-nemotron-3.5-q8 --gpu 0 --endpointing --stop-history-eou-ms $EndpointMs --asr.streaming.rnnt_right_context $RightContext
            if ($LASTEXITCODE -ne 0) { throw 'NeMo service failed' }
        } finally { Pop-Location }
    }
}
