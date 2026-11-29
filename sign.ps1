param(
    [Parameter(Mandatory)]
    [ValidatePattern('^[0-9a-fA-F]{40}$')]
    [string]$CertificateThumbprint,
    [switch]$MachineStore,
    [string]$SignToolPath = 'signtool.exe',
    [uri]$TimestampServer = 'http://timestamp.digicert.com',
    [string]$Executable = (Join-Path $PSScriptRoot 'dist\PathRoost.exe')
)

$ErrorActionPreference = 'Stop'
$file = Get-Item -LiteralPath $Executable
if ($file.Extension -ne '.exe' -or $file.VersionInfo.ProductName -ne 'PathRoost') {
    throw 'Select a PathRoost executable to sign.'
}
if (-not $TimestampServer.IsAbsoluteUri -or $TimestampServer.Scheme -notin 'http', 'https') {
    throw 'Provide an absolute HTTP or HTTPS URL for an RFC 3161 timestamp server.'
}

$store = if ($MachineStore) { 'Cert:\LocalMachine\My' } else { 'Cert:\CurrentUser\My' }
$now = Get-Date
$certificate = Get-ChildItem -Path $store -CodeSigningCert | Where-Object {
    $_.Thumbprint -eq $CertificateThumbprint -and $_.HasPrivateKey -and
    $_.NotBefore -le $now -and $_.NotAfter -gt $now
} | Select-Object -First 1
if (-not $certificate) {
    throw 'The selected certificate store has no valid code-signing certificate with that thumbprint and a private key.'
}
$signTool = (Get-Command -Name $SignToolPath -CommandType Application -ErrorAction Stop).Source

$candidate = Join-Path $file.Directory.FullName ('.PathRoost-signing-' + [guid]::NewGuid().ToString('N') + '.exe')
$before = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash
try {
    Copy-Item -LiteralPath $file.FullName -Destination $candidate
    $signArgs = @('sign', '/sha1', $CertificateThumbprint, '/fd', 'SHA256',
        '/tr', $TimestampServer.AbsoluteUri, '/td', 'SHA256', '/d', 'PathRoost')
    if ($MachineStore) { $signArgs += '/sm' }
    & $signTool @signArgs $candidate
    if ($LASTEXITCODE -ne 0) { throw "SignTool signing failed (exit $LASTEXITCODE)." }

    & $signTool verify /pa /tw $candidate
    if ($LASTEXITCODE -ne 0) { throw "SignTool verification failed (exit $LASTEXITCODE)." }
    $signature = Get-AuthenticodeSignature -LiteralPath $candidate
    if ($signature.Status -ne 'Valid' -or $signature.SignatureType -ne 'Authenticode' -or
        $signature.SignerCertificate.Thumbprint -ne $CertificateThumbprint -or -not $signature.TimeStamperCertificate) {
        throw 'The signed copy did not verify with the requested publisher certificate and timestamp.'
    }
    if ((Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash -ne $before) {
        throw 'The original executable changed during signing. Sign the current build again.'
    }
    [IO.File]::Replace($candidate, $file.FullName, [NullString]::Value)
    Get-AuthenticodeSignature -LiteralPath $file.FullName | Select-Object Path, Status, SignerCertificate
} finally {
    if (Test-Path -LiteralPath $candidate) { Remove-Item -LiteralPath $candidate -Force }
}
