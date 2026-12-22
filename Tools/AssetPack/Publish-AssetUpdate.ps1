#Requires -Version 7.4
[CmdletBinding(DefaultParameterSetName = 'Publish')]
param(
    [Parameter(Mandatory, ParameterSetName = 'Key')]
    [switch] $GenerateKey,
    [Parameter(Mandatory)]
    [string] $SigningKey,
    [securestring] $Password,
    [Parameter(Mandatory, ParameterSetName = 'Publish')]
    [string] $Pack,
    [Parameter(Mandatory, ParameterSetName = 'Publish')]
    [string] $AssetPackTool,
    [Parameter(Mandatory, ParameterSetName = 'Publish')]
    [string] $OutputDirectory,
    [Parameter(Mandatory, ParameterSetName = 'Publish')]
    [ValidatePattern('\A[A-Za-z0-9_-]{1,63}\z')]
    [string] $Scheme,
    [Parameter(Mandatory, ParameterSetName = 'Publish')]
    [ValidatePattern('\A[A-Za-z0-9_-]{1,63}\z')]
    [string] $Channel,
    [Parameter(Mandatory, ParameterSetName = 'Publish')]
    [ValidatePattern('\A[A-Za-z0-9_-]{1,63}\z')]
    [string] $Compatibility,
    [Parameter(Mandatory, ParameterSetName = 'Publish')]
    [ValidateRange(1, [uint64]::MaxValue)]
    [uint64] $Version,
    [Parameter(ParameterSetName = 'Publish')]
    [ValidateRange(1, 90)]
    [int] $ValidDays = 14
)

$ErrorActionPreference = 'Stop'
$keyPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($SigningKey)
if ($null -eq $Password) {
    $Password = Read-Host 'Signing key password' -AsSecureString
}
if ($Password.Length -eq 0) { throw 'A signing key password is required.' }
$keyPassword = [System.Net.NetworkCredential]::new('', $Password).Password

if ($GenerateKey) {
    $key = [System.Security.Cryptography.ECDsa]::Create(
        [System.Security.Cryptography.ECCurve+NamedCurves]::nistP256)
    try {
        $request = [System.Security.Cryptography.X509Certificates.CertificateRequest]::new(
            'CN=Shinkou Asset Update Signing', $key, [System.Security.Cryptography.HashAlgorithmName]::SHA256)
        $now = [DateTimeOffset]::UtcNow
        $certificate = $request.CreateSelfSigned($now.AddMinutes(-5), $now.AddYears(10))
        try {
            $pfx = $certificate.Export('Pfx', $keyPassword)
            $stream = [System.IO.File]::Open($keyPath, 'CreateNew', 'Write', 'None')
            try { $stream.Write($pfx, 0, $pfx.Length) } finally { $stream.Dispose() }
        } finally { $certificate.Dispose() }
        $point = $key.ExportParameters($false).Q
        [Convert]::ToHexString([byte[]]($point.X + $point.Y)).ToLowerInvariant()
    } finally { $key.Dispose() }
    return
}

$packPath = (Resolve-Path -LiteralPath $Pack).ProviderPath
$toolPath = (Resolve-Path -LiteralPath $AssetPackTool).ProviderPath
$output = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDirectory)
$outputPrefix = $output.TrimEnd([System.IO.Path]::DirectorySeparatorChar) + [System.IO.Path]::DirectorySeparatorChar
if ($keyPath.StartsWith($outputPrefix, [StringComparison]::OrdinalIgnoreCase)) {
    throw 'Keep the signing key outside the repository output directory.'
}

$certificate = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new(
    $keyPath, $keyPassword, 'EphemeralKeySet')
try {
    $key = [System.Security.Cryptography.X509Certificates.ECDsaCertificateExtensions]::GetECDsaPrivateKey($certificate)
    if ($null -eq $key) { throw 'The signing key has no ECDSA private key.' }
    try {
        if ($key.ExportParameters($false).Curve.Oid.Value -ne '1.2.840.10045.3.1.7') {
            throw 'The signing key must use the P-256 curve.'
        }
        [System.IO.Directory]::CreateDirectory($output) | Out-Null
        $stage = Join-Path $output ('.' + [Guid]::NewGuid().ToString('N'))
        try {
            $stagedPackage = $stage + '.shpak'
            [System.IO.File]::Copy($packPath, $stagedPackage)
            & $toolPath verify $stagedPackage
            if ($LASTEXITCODE -ne 0) { throw 'The asset pack failed verification.' }
            $size = (Get-Item -LiteralPath $stagedPackage).Length
            $digest = (Get-FileHash -LiteralPath $stagedPackage -Algorithm SHA256).Hash.ToLowerInvariant()
            $expires = [DateTimeOffset]::UtcNow.AddDays($ValidDays).ToUnixTimeSeconds()
            $invariant = [System.Globalization.CultureInfo]::InvariantCulture
            $versionText = $Version.ToString($invariant)
            $body = [Text.Encoding]::ASCII.GetBytes((@(
                'SHKUPDATE1', $Scheme, $Channel, $Compatibility, $versionText,
                $expires.ToString($invariant), $size.ToString($invariant), $digest, ''
            ) -join "`n"))
            $signature = $key.SignData($body, [System.Security.Cryptography.HashAlgorithmName]::SHA256,
                [System.Security.Cryptography.DSASignatureFormat]::IeeeP1363FixedFieldConcatenation)
            $packageName = "pack-$versionText-$digest.shpak"
            $packageOutput = Join-Path $output $packageName
            if ([System.IO.File]::Exists($packageOutput)) {
                if ((Get-FileHash -LiteralPath $packageOutput -Algorithm SHA256).Hash -ine $digest) {
                    throw 'The existing repository package has a different digest.'
                }
            } else {
                [System.IO.File]::Move($stagedPackage, $packageOutput)
            }
            [System.IO.File]::WriteAllBytes($stage, [byte[]]($signature + $body))
            [System.IO.File]::Move($stage, (Join-Path $output 'manifest.shupdate'), $true)
            $packageName
        } finally {
            [System.IO.File]::Delete($stage)
            [System.IO.File]::Delete($stage + '.shpak')
        }
    } finally { $key.Dispose() }
} finally { $certificate.Dispose() }
