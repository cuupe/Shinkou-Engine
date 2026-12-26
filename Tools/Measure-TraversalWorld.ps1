# Run from the repository root. Each invocation records six startup frames,
# then one uninterrupted traversal. Keep builds and other GPU work separate.
# Example: ./Tools/Measure-TraversalWorld.ps1 -Frames 90 -Rounds 1 -Reference out/render-perf/t03
# Reference accepts a capture stem (<stem>-<api>.rgba and .log) or a previous output directory.
[CmdletBinding()]
param(
    [string]$Build = "out/build/locomotion-release",
    [string]$Models = "out/vendor/ufbx/data",
    [string]$Output = ("out/render-perf/traversal-" + (Get-Date -Format "yyyyMMdd-HHmmss")),
    [ValidateRange(1,540)][int]$Frames = 300,
    [ValidateRange(1,100)][int]$Rounds = 3,
    [string]$Reference = ""
)
$ErrorActionPreference = "Stop"
$exe = (Resolve-Path -LiteralPath (Join-Path $Build "shinkou_static_world_benchmarks.exe")).Path
if (!(Test-Path -LiteralPath $Models -PathType Container)) { throw "Missing OBJ directory $Models" }
$apis = "vulkan","dx12","dx11"
$checks = @{}
$fields = @(
    "frames","drained_mean_ms","fps","frame_p50_ms","frame_p95_ms","frame_p99_ms","max_ms","over_60hz",
    "setup_ms","first_submit_ms","first_build_ms","first_drained_ms","initial_probe_rays","startup_ms","startup_drained_ms",
    "build_p50_ms","build_p95_ms","submit_p50_ms","submit_p95_ms","graph_gpu_p50_ms","graph_gpu_p95_ms",
    "extract_p50_ms","extract_p95_ms","ray_submit_p50_ms","ray_submit_p95_ms","shadow_p50_ms","shadow_p95_ms",
    "opaque_p50_ms","opaque_p95_ms","motion_p50_ms","motion_p95_ms","history_p50_ms","history_p95_ms",
    "traversal_mps","moving","districts","imported_triangles","read","uploaded","published","resident",
    "failures","dynamic_triangles","reused_static","grid","page_bytes","far","materials","frame_thread_requested",
    "native","msaa","spp","hardware","ray_objects","lights","particles","passes","visible","draws","triangles",
    "primary","hits","reflected","indirect","probes_reused","visibility","gpu_transfer","reused","filtered",
    "pages","rgba8","varied"
)

function Read-TraversalReport([string]$Stem, [string]$Backend) {
    $metrics = @{}
    foreach ($line in Get-Content -LiteralPath "$Stem.log") {
        if ($line.StartsWith("pass=")) { continue }
        foreach ($token in [regex]::Matches($line,'(\w+)=([^\s]+)')) {
            $metrics[$token.Groups[1].Value] = $token.Groups[2].Value
        }
    }
    if ($metrics.backend -ne $Backend -or [int]$metrics.frames -ne $Frames -or
        !$metrics.traversal_mps -or $metrics.native -ne "2560x1440" -or
        (Get-Item -LiteralPath "$Stem.rgba").Length -ne (2560 * 1440 * 4)) {
        throw "Expected a $Backend traversal with $Frames measured frames and a 2560x1440 RGBA capture at $Stem"
    }
    return $metrics
}

# Verify metadata before any run. A raw 1440p image alone cannot identify
# the API or the camera position reached after the requested frame count.
if ($Reference) {
    $prefix = if (Test-Path -LiteralPath $Reference -PathType Container) {
        Join-Path $Reference "r1"
    } else { $Reference }
    foreach ($api in $apis) {
        $source = "$prefix-$api"
        $null = Read-TraversalReport $source $api
        $checks[$api] = (Get-FileHash -Algorithm SHA256 -LiteralPath "$source.rgba").Hash
    }
}

$null = New-Item -ItemType Directory -Path $Output -Force
$summary = Join-Path $Output "summary.csv"
$warmup = Join-Path $Output "warmup.csv"
$measured = Join-Path $Output "frames.csv"
foreach ($path in $summary,$warmup,$measured) {
    if (Test-Path -LiteralPath $path) { throw "Select a fresh output path. Found $path" }
}
$csv = @{ Append = $true; Encoding = "UTF8" }
if ($PSVersionTable.PSVersion.Major -lt 6) { $csv.NoTypeInformation = $true }
$misses = 0
for ($round = 1; $round -le $Rounds; ++$round) {
    for ($i = 0; $i -lt $apis.Count; ++$i) {
        $api = $apis[($i + $round - 1) % $apis.Count]
        $stem = Join-Path $Output "r$round-$api"
        foreach ($ext in "csv","log","rgba") {
            if (Test-Path -LiteralPath "$stem.$ext") { throw "Capture already exists at $stem.$ext" }
        }
        $arguments = @("--gpu",$api,"--million","--dense","--traversal","--models",$Models,
                       "--ultra","--frames",$Frames,"--dump","$stem.rgba","--timings","$stem.csv")
        & $exe @arguments *> "$stem.log"
        if ($LASTEXITCODE) {
            Get-Content -LiteralPath "$stem.log" -Tail 8
            throw "$api round $round failed with exit code $LASTEXITCODE"
        }
        $values = Read-TraversalReport $stem $api
        $row = [ordered]@{round=$round; backend=$api}
        foreach ($field in $fields) {
            # GPU timestamps may be unavailable on DX11 or very short runs.
            if (!$values.ContainsKey($field) -and $field -notlike "graph_gpu_*") {
                throw "Missing $field in $stem.log"
            }
            $row[$field] = $values[$field]
        }
        if ([int]$row.grid -ne 1048576 -or [int]$row.msaa -ne 4 -or [int]$row.spp -ne 2 -or
            [int]$row.primary -ne 3686400 -or [int]$row.initial_probe_rays -ne 73728 -or
            [int]$row.moving -le 0 -or [int]$row.districts -le 0 -or [int]$row.failures -ne 0 -or
            [int]$row.dynamic_triangles -le 0 -or [int]$row.reused_static -ne 1) {
            throw "Incomplete traversal workload in $stem.log"
        }
        $startup = $values.startup_ms.TrimEnd(',').Split(',')
        $samples = @(Import-Csv -LiteralPath "$stem.csv")
        if ($startup.Count -ne 6 -or $samples.Count -ne $Frames) {
            throw "Incomplete startup or measured frame data at $stem"
        }
        for ($j = 0; $j -lt $samples.Count; ++$j) {
            if ([int]$samples[$j].frame -ne ($j + 1) -or !$samples[$j].frame_ms) {
                throw "Missing or unordered frame at row $($j + 1) in $stem.csv"
            }
        }
        1..6 | ForEach-Object {
            [pscustomobject]@{round=$round; backend=$api; frame=$_; frame_ms=$startup[$_ - 1]}
        } | Export-Csv -LiteralPath $warmup @csv
        $samples | Select-Object @{Name="round";Expression={$round}},@{Name="backend";Expression={$api}},* |
            Export-Csv -LiteralPath $measured @csv
        $sha = (Get-FileHash -Algorithm SHA256 -LiteralPath "$stem.rgba").Hash
        $row["sha256"] = $sha
        $row["reference_sha256"] = $checks[$api]
        [pscustomobject]$row | Export-Csv -LiteralPath $summary @csv
        if ($checks.ContainsKey($api) -and $checks[$api] -ne $sha) {
            throw "Final frame differs for $api at $Frames frames in $stem.rgba"
        }
        $checks[$api] = $sha
        $misses += [int]$row.over_60hz
        Write-Output "r$round $api $Frames frames  $($row.fps) FPS  P99 $($row.frame_p99_ms) ms  max $($row.max_ms) ms  over $($row.over_60hz)"
    }
}
Write-Output "Measured budget misses across all backends = $misses"
Write-Output $summary
