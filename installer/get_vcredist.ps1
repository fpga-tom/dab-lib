param(
    [Parameter(Mandatory = $true)]
    [string]$DestinationDir,
    [string]$LocalPath = ""
)

$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force -Path $DestinationDir | Out-Null
$DestinationDir = (Resolve-Path -LiteralPath $DestinationDir).Path
$target = Join-Path $DestinationDir 'vc_redist.x64.exe'

if ($LocalPath) {
    $source = (Resolve-Path -LiteralPath $LocalPath).Path
    if ($source -ne $target) {
        Copy-Item -LiteralPath $source -Destination $target -Force
    }
} else {
    Invoke-WebRequest -UseBasicParsing -Uri 'https://aka.ms/vc14/vc_redist.x64.exe' -OutFile $target
}

$signature = Get-AuthenticodeSignature -LiteralPath $target
if ($signature.Status -ne 'Valid' -or
    $signature.SignerCertificate.Subject -notmatch '(^|,\s*)CN=Microsoft Corporation(,|$)') {
    throw "VC++ redistributable does not have a valid Microsoft signature ($($signature.Status))."
}

$version = (Get-Item -LiteralPath $target).VersionInfo
if ($version.OriginalFilename -ine 'VC_redist.x64.exe' -or $version.FileMajorPart -ne 14) {
    throw "Expected Microsoft's x64 v14 VC++ Redistributable, not $($version.OriginalFilename) $($version.FileVersion)."
}

$hash = (Get-FileHash -LiteralPath $target -Algorithm SHA256).Hash
Write-Host "Verified Microsoft x64 VC++ Redistributable $($version.FileVersion), SHA-256 $hash"
Write-Output $target
