param(
    [string]$BuildDirectory = 'out/build/mingw-debug',
    [string]$OutputDirectory = ('out/qa/editor-' + (Get-Date -Format 'yyyyMMdd-HHmmss')),
    [ValidateSet('dark','light','high-contrast')][string]$Theme = 'dark',
    [ValidateSet('interaction','workload')][string]$Scenario = 'interaction',
    [ValidateSet(100,125)][int]$ScalePercent = 100,
    [ValidateRange(50,500)][int]$MonitorPercent = 100
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).Path
$build = (Resolve-Path -LiteralPath (Join-Path $repo $BuildDirectory)).Path
$output = [IO.Path]::GetFullPath((Join-Path $repo $OutputDirectory))
if (-not $output.StartsWith($repo + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) { throw 'QA output must stay inside the workspace' }
if (Test-Path -LiteralPath $output) { throw 'Use a new output directory; existing evidence is preserved' }
$project = Join-Path $output 'project'
New-Item -ItemType Directory -Path (Join-Path $project 'assets') -Force | Out-Null
$size = '1440x900'
$scriptPath = Join-Path $PSScriptRoot 'EditorInteraction.txt'
if ($Scenario -eq 'workload') {
    if ($ScalePercent / $MonitorPercent -lt 0.5) { throw 'Requested scale is below the editor minimum on this monitor' }
    if ($ScalePercent -eq 100) { $size = '1280x720' } else { $size = '1600x900' }
    for ($i = 0; $i -lt 100; $i++) {
        [IO.File]::WriteAllText((Join-Path $project "assets/File$i.txt"), 'benchmark content')
    }
    $layouts = New-Item -ItemType Directory -Path (Join-Path $project 'Saved/Editor/Layouts') -Force
    $style = @{ schema = 'shinkou.ui-style'; version = 1; theme = $Theme; uiScale = $ScalePercent / $MonitorPercent }
    $style | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $layouts.FullName 'Default.json.style.json') -Encoding utf8
    $scriptPath = Join-Path $output 'workload.txt'
    $steps = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'EditorWorkload.txt') -Encoding utf8
    ($steps + "resize $size" + 'wait 250') | Set-Content -LiteralPath $scriptPath -Encoding utf8
} else {
    [IO.File]::WriteAllText((Join-Path $project 'assets/hello.txt'),'Editor asset preview works.')
    # High contrast uses a fixed palette and deliberately has no accent editor.
    if ($Theme -eq 'high-contrast') {
        $skip = $false
        $steps = foreach ($line in (Get-Content -LiteralPath $scriptPath -Encoding utf8)) {
            if ($line -eq '# accent-only') { $skip = $true }
            if (-not $skip) { $line }
            if ($line -eq '# end-accent') { $skip = $false }
        }
        $scriptPath = Join-Path $output 'high-contrast.txt'
        $steps | Set-Content -LiteralPath $scriptPath -Encoding utf8
    }
}
& (Join-Path $build 'shinkou_ui_capture.exe') (Join-Path $build 'shinkou_editor.exe') (Join-Path $output 'interactive.bmp') 5000 --client-size $size --require-gpu --queued-keyboard --script $scriptPath --editor dx11 --project $project --theme $Theme *> (Join-Path $output 'run.log')
$result = $LASTEXITCODE
Get-Content -LiteralPath (Join-Path $output 'run.log') -Tail 12
Write-Output ('Evidence: ' + $output)
if ($result -ne 0) { throw ('Native editor interaction failed with exit code ' + $result) }
