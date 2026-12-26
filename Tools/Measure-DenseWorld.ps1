# Run serially, with a rotating backend order and no overlapping build jobs.
[CmdletBinding()]
param(
    [string]$Build = "out/build/locomotion-release",
    [string]$Output = ("out/render-perf/dense-" + (Get-Date -Format "yyyyMMdd-HHmmss")),
    [ValidateRange(1,540)][int]$Frames = 300,
    [ValidateRange(1,100)][int]$Rounds = 3,
    # Optional stem of the original 60-frame captures, e.g. out/render-perf/dense-orig
    [string]$Reference = ""
)
$ErrorActionPreference = "Stop"
$exe = (Resolve-Path -LiteralPath (Join-Path $Build "shinkou_static_world_benchmarks.exe")).Path
$apis = "vulkan","dx12","dx11"
$null = New-Item -ItemType Directory -Path $Output
$summary = Join-Path $Output "summary.csv"
$checks = @{}
$csvOptions = @{}
if ($PSVersionTable.PSVersion.Major -lt 6) { $csvOptions.NoTypeInformation = $true }
$misses = 0
$fields = @("frames","drained_mean_ms","fps","frame_p50_ms","frame_p95_ms","frame_p99_ms","max_ms",
    "over_60hz","first_drained_ms","build_p50_ms","submit_p50_ms","graph_gpu_p50_ms","extract_p50_ms",
    "shadow_p50_ms","opaque_p50_ms","motion_p50_ms","history_p50_ms","ray_submit_p50_ms","visible",
    "draws","passes","triangles","primary","hits","reflected","visibility","initial_probe_rays","rgba8")
for ($r = 0; $r -le $Rounds; ++$r) {
    $length = if ($r) { $Frames } else { 60 }
    for ($i = 0; $i -lt $apis.Count; ++$i) {
        $api = $apis[($i+$r) % $apis.Count]
        $stem = Join-Path $Output "r$r-$api"
        & $exe --gpu $api --million --dense --ultra --frames $length --dump "$stem.rgba" --timings "$stem.csv" *> "$stem.log"
        if ($LASTEXITCODE) {
            Get-Content -LiteralPath "$stem.log" -Tail 8
            throw "$api round $r failed with exit code $LASTEXITCODE"
        }
        $values = @{}
        foreach ($line in Get-Content -LiteralPath "$stem.log") {
            if ($line.StartsWith('pass=')) { continue }
            foreach ($m in [regex]::Matches($line,'(\w+)=([^\s]+)')) {
                $values[$m.Groups[1].Value] = $m.Groups[2].Value
            }
        }
        $row = [ordered]@{round=$r; backend=$api}
        foreach ($field in $fields) {
            if (!$values.ContainsKey($field) -and !($field -eq "graph_gpu_p50_ms" -and $api -eq "dx11")) {
                throw "Missing $field in $stem.log"
            }
            $row[$field] = $values[$field]
        }
        if ([int]$row.frames -ne $length -or [int]$row.passes -ne 54 -or [int]$row.triangles -ne 4194304 -or
            [int]$row.primary -ne 3686400 -or (Get-Item -LiteralPath "$stem.rgba").Length -ne 14745600) {
            throw "Unexpected workload or capture size in $stem.log"
        }
        $key = "$api-$length"
        $sha = (Get-FileHash -Algorithm SHA256 -LiteralPath "$stem.rgba").Hash
        if (!$r -and $Reference) {
            $checks[$key] = (Get-FileHash -Algorithm SHA256 -LiteralPath "$Reference-$api.rgba").Hash
        }
        if ($checks.ContainsKey($key) -and $checks[$key] -ne $sha) {
            throw "Capture differs for $key in $stem.rgba"
        }
        $checks[$key] = $sha
        $row["sha256"] = $sha
        [pscustomobject]$row | Export-Csv -Path $summary -Append -Encoding UTF8 @csvOptions
        Write-Output "r$r $api $length frames  $($row.fps) FPS  P99 $($row.frame_p99_ms) ms  max $($row.max_ms) ms  over $($row.over_60hz)"
        if ($r) { $misses += [int]$row.over_60hz }
    }
}
Write-Output "Measured budget misses across all backends (excluding reference runs) = $misses"
Write-Output $summary
