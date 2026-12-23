# Fetch the optional SDKs from pinned upstream commits without changing the machine.
[CmdletBinding()]
param(
    [string]$BuildDirectory = 'out/build/editor',
    [ValidateSet('amd','intel','both')][string]$Provider = 'both'
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$dest = Join-Path $root 'out/sr-sdk'
if (-not $PSBoundParameters.ContainsKey('BuildDirectory') -and
    -not (Test-Path -LiteralPath (Join-Path $root 'out/build/editor/CMakeCache.txt')) -and
    (Test-Path -LiteralPath (Join-Path $root 'out/build/mingw-debug/CMakeCache.txt'))) {
    $BuildDirectory = 'out/build/mingw-debug'
}
$bin = Join-Path $root $BuildDirectory
$bases = @{
    amd = 'https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX'
    intel = 'https://raw.githubusercontent.com/intel/xess/de0fb9c1c510661c571164e1418ceca8101dab69'
}
$files = @{
    'amd/api/include/ffx_api_types.h' = '53F07C113A9BA493F297656E4481B6539AED0AFC9F3CC8DA682AA477D270C46C'
    'amd/api/include/ffx_api.h' = '4D9DCF243EF5EFBF03340A02F16B51A22053243A22E8A9A0B3CE91C26982B4BF'
    'amd/api/include/dx12/ffx_api_dx12.h' = 'C9AFBC3C4C673723E9E5369A666F0FF54560543B5A93537F8FF453BF1C3BF530'
    'amd/signedbin/amd_fidelityfx_upscaler_dx12.dll' = 'AAD4FCCCCB29084A655F9A4F9F613BD22C8C03FB4A0F8840148CC6543B4CCACE'
    'amd/upscalers/include/ffx_upscale.h' = '13091E7FE5FD9C82B1FB7C044B9F08F664D9653F599D2EA500738709236FCA4D'
    'intel/LICENSE.txt' = '784BE42C39A4A4D03CF85D88E15E59D75828FCA773CE45B8DBFFFBD7EAF208DF'
    'intel/bin/libxess.dll' = '251659DD84A3E84DE67C886A4186E01F3ECA49B00641906FE38BB6B807E5D5B7'
    'intel/inc/xess/xess_d3d12.h' = 'E740A3FC97E3E42FAF7B3CBF23D64C5484A297E70523FC44B98433D31774FB98'
    'intel/inc/xess/xess.h' = 'D6F09F2DFA7050C09C679FBADA2281CEF421CDB14A51AFD94EFD9AC366D71677'
}
New-Item -ItemType Directory -Path $bin -Force | Out-Null
foreach ($entry in $files.GetEnumerator()) {
    $vendor, $path = $entry.Key.Split('/', 2)
    if ($Provider -ne 'both' -and $Provider -ne $vendor) { continue }
    $target = Join-Path $dest $entry.Key
    if (!(Test-Path -LiteralPath $target) -or (Get-FileHash -LiteralPath $target).Hash -ne $entry.Value) {
        New-Item -ItemType Directory -Path (Split-Path $target) -Force | Out-Null
        $url = "$($bases[$vendor])/$path"
        Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile "$target.partial"
        if ((Get-FileHash -LiteralPath "$target.partial").Hash -ne $entry.Value) {
            throw "SDK checksum mismatch for $url"
        }
        Move-Item -LiteralPath "$target.partial" -Destination $target -Force
    }
    if ($path.EndsWith('.dll')) {
        Copy-Item -LiteralPath $target -Destination $bin -Force
    }
}
Write-Output "Render SDK ready in $dest. Reconfigure CMake and rebuild the DX12 backend."
