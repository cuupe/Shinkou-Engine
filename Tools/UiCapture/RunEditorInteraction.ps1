param(
    [string]$BuildDirectory = 'out/build/mingw-debug',
    [string]$OutputDirectory = ('out/qa/editor-' + (Get-Date -Format 'yyyyMMdd-HHmmss')),
    [ValidateSet('dark','light','high-contrast')][string]$Theme = 'dark',
    [ValidateSet('interaction','workload','animation','stage','game-ui','avatar','joints')][string]$Scenario = 'interaction',
    [ValidateSet("dx11","dx12","vulkan")][string]$Backend = "dx11",
    [string]$MotionFbx,
    [string]$AvatarVrm,
    [string]$StageAssets,
    [string]$SoloMotion,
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
$extra = @()
$startup = 5000
if ($Scenario -eq 'avatar') {
    if (!$MotionFbx -or !$AvatarVrm) { throw 'Supply -MotionFbx and -AvatarVrm for the humanoid transfer test' }
    $size = '1800x1080'
    Copy-Item -LiteralPath $MotionFbx -Destination (Join-Path $project 'assets/Action.fbx')
    Copy-Item -LiteralPath $AvatarVrm -Destination (Join-Path $project 'assets/Vrm1.vrm')
    $scriptPath = Join-Path $PSScriptRoot 'EditorAvatar.txt'
} elseif ($Scenario -eq 'joints') {
    $startup = 18000
    $size = '1680x1000'
    $scriptPath = Join-Path $PSScriptRoot 'EditorJoints.txt'
    $extra += @('--example', 'everybody')
    if ($StageAssets) { $extra += @('--stage-assets', $StageAssets) }
} elseif ($Scenario -eq 'stage' -or $Scenario -eq 'game-ui') {
    $size = '1800x1080'
    $scriptPath = Join-Path $PSScriptRoot $(if ($Scenario -eq 'stage') { 'EditorStage.txt' } else { 'EditorGameUI.txt' })
    if ($StageAssets) { $extra += @('--stage-assets', $StageAssets) }
    if ($SoloMotion) { $extra += @('--solo-motion', $SoloMotion) }
} elseif ($Scenario -eq 'workload') {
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
} elseif ($Scenario -eq 'animation') {
    # A triangle, three indices plus padding, three key times, and three unit quaternions.
    $writer = [IO.BinaryWriter]::new([IO.File]::Create((Join-Path $project 'assets/clip.bin')))
    try {
        foreach ($n in @(-1,-1,0, 1,-1,0, 0,1,0)) { $writer.Write([single]$n) }
        foreach ($i in @(0,1,2,0)) { $writer.Write([uint16]$i) }
        foreach ($n in @(0,1,2, 0,0,0,1, 0,0,0.70710678,0.70710678, 0,0,1,0)) { $writer.Write([single]$n) }
    } finally { $writer.Dispose() }
    $model = @"
{
  "asset": {"version":"2.0"},
  "buffers": [{"byteLength":104,"uri":"clip.bin"}],
  "bufferViews": [
    {"buffer":0,"byteOffset":0,"byteLength":36},
    {"buffer":0,"byteOffset":36,"byteLength":6},
    {"buffer":0,"byteOffset":44,"byteLength":12},
    {"buffer":0,"byteOffset":56,"byteLength":48}
  ],
  "accessors": [
    {"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[-1,-1,0],"max":[1,1,0]},
    {"bufferView":1,"componentType":5123,"count":3,"type":"SCALAR"},
    {"bufferView":2,"componentType":5126,"count":3,"type":"SCALAR","min":[0],"max":[2]},
    {"bufferView":3,"componentType":5126,"count":3,"type":"VEC4"}
  ],
  "meshes": [{"primitives":[{"attributes":{"POSITION":0},"indices":1}]}],
  "nodes": [{"name":"Rotor","mesh":0}],
  "animations": [{"name":"Spin","samplers":[{"input":2,"output":3,"interpolation":"LINEAR"}],"channels":[{"sampler":0,"target":{"node":0,"path":"rotation"}}]}],
  "scenes": [{"nodes":[0]}],
  "scene": 0
}
"@
    [IO.File]::WriteAllText((Join-Path $project 'assets/Animated.gltf'), $model)
    $scriptPath = Join-Path $PSScriptRoot 'EditorAnimation.txt'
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
& (Join-Path $build 'shinkou_ui_capture.exe') (Join-Path $build 'shinkou_editor.exe') (Join-Path $output 'interactive.bmp') $startup --client-size $size --require-gpu --queued-keyboard --script $scriptPath --editor $Backend --project $project --theme $Theme @extra *> (Join-Path $output 'run.log')
$result = $LASTEXITCODE
Get-Content -LiteralPath (Join-Path $output 'run.log') -Tail 12
Write-Output ('Evidence: ' + $output)
if ($result -ne 0) { throw ('Native editor interaction failed with exit code ' + $result) }
