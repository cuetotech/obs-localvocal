# Local resource capture; Ctrl+C ends. CPU values are cumulative process CPU seconds.
param([Parameter(Mandatory)][string]$Out, [ValidateRange(1,10)][int]$IntervalSeconds=1)
$ErrorActionPreference = 'Stop'
if (Test-Path -LiteralPath $Out) { throw 'Choose a new output file.' }
while ($true) {
    $stamp = [DateTimeOffset]::UtcNow.ToString('o')
    $processes = @(Get-Process -Name obs64,nemo-speech -ErrorAction SilentlyContinue)
    $gpu = & nvidia-smi --query-gpu=index,utilization.gpu,memory.used,memory.total --format=csv,noheader,nounits
    if ($LASTEXITCODE -ne 0) { throw 'nvidia-smi failed' }
    foreach ($line in $gpu) {
        $g = $line.Split(',').Trim()
        if ($g.Count -ne 4) { throw 'Unexpected GPU telemetry format' }
        foreach ($proc in $processes) {
            [pscustomobject]@{
                utc=$stamp; gpu_index=$g[0]; gpu_util_pct=$g[1]; gpu_used_mib=$g[2]; gpu_total_mib=$g[3]
                pid=$proc.Id; process=$proc.ProcessName; cpu_seconds=$proc.CPU; working_set_bytes=$proc.WorkingSet64
            } | Export-Csv -Path $Out -NoTypeInformation -Append
        }
    }
    Start-Sleep -Seconds $IntervalSeconds
}
