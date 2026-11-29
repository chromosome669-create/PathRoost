param(
    [switch]$RequireSignature,
    [string]$SignedExecutable
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$dist = Join-Path $root 'dist'

function Export-Archive([string]$Destination, [string[]]$Entries, [string]$ExecutablePath) {
    $temp = $Destination + '.' + [guid]::NewGuid().ToString('N') + '.tmp'
    try {
        $archive = [IO.Compression.ZipFile]::Open($temp, [IO.Compression.ZipArchiveMode]::Create)
        try {
            foreach ($relative in $Entries) {
                $source = Join-Path $root $relative
                $name = $relative
                if ($relative -eq 'dist/PathRoost.exe') {
                    $source = $ExecutablePath
                    $name = 'PathRoost.exe'
                }
                [IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                    $archive, $source, $name,
                    [IO.Compression.CompressionLevel]::Optimal) | Out-Null
            }
        } finally {
            $archive.Dispose()
        }
        Move-Item -LiteralPath $temp -Destination $Destination -Force
    } finally {
        if (Test-Path -LiteralPath $temp) { Remove-Item -LiteralPath $temp -Force }
    }
}

$inputPath = if ($SignedExecutable) { $SignedExecutable } else { Join-Path $dist 'PathRoost.exe' }
$exe = Get-Item -LiteralPath $inputPath
$output = $dist
$stagedExe = $null
try {
    if ($RequireSignature -or $SignedExecutable) {
        New-Item -Path $dist -ItemType Directory -Force | Out-Null
        $stagedExe = Join-Path $dist ('.PathRoost-package-' + [guid]::NewGuid().ToString('N') + '.exe')
        Copy-Item -LiteralPath $exe.FullName -Destination $stagedExe
        $exe = Get-Item -LiteralPath $stagedExe
        $signature = Get-AuthenticodeSignature -LiteralPath $exe.FullName
        if ($signature.Status -ne 'Valid' -or $signature.SignatureType -ne 'Authenticode' -or
            -not $signature.TimeStamperCertificate) {
            throw "PathRoost.exe needs a valid embedded Authenticode signature and timestamp. Status: $($signature.Status)."
        }
        $output = Join-Path $dist 'signed'
    }

    $version = $exe.VersionInfo.ProductVersion
    if ($exe.VersionInfo.ProductName -ne 'PathRoost' -or $version -notmatch '^\d+\.\d+\.\d+$') {
        throw 'Select a PathRoost executable with a three-part product version. Run build.ps1 first.'
    }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    if ($stagedExe) { New-Item -Path $output -ItemType Directory -Force | Out-Null }

    $notices = 'LICENSE', 'THIRD_PARTY_NOTICES.md', 'licenses/LLVM.txt', 'licenses/MinGW-w64.txt'
    $windows = Join-Path $output "PathRoost-v$version-windows-x64.zip"
    $sources = Join-Path $output "PathRoost-v$version-source.zip"
    Export-Archive $windows (@('dist/PathRoost.exe') + $notices) $exe.FullName
    Export-Archive $sources (@(
        '.gitignore', '.github/workflows/windows.yml', 'README.md', 'CONTRIBUTING.md', 'build.ps1', 'package.ps1', 'sign.ps1',
        'docs/preview.png', 'src/app.ico', 'src/app.manifest', 'src/app.rc', 'src/filesystem.cpp',
        'src/main.cpp', 'src/workspace.h', 'src/workspaces.cpp', 'tests/smoke.cpp'
    ) + $notices)

    $checksums = Join-Path $output 'SHA256SUMS.txt'
    $hash = (Get-FileHash -LiteralPath $exe.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    $lines = @("$hash  PathRoost.exe")
    $lines += foreach ($file in @($windows, $sources)) {
        $hash = (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash.ToLowerInvariant()
        "$hash  $(Split-Path -Leaf $file)"
    }
    $lines | Set-Content -LiteralPath $checksums -Encoding ascii
    Get-Item -LiteralPath $windows, $sources, $checksums | Select-Object FullName, Length
} finally {
    if ($stagedExe -and (Test-Path -LiteralPath $stagedExe)) { Remove-Item -LiteralPath $stagedExe -Force }
}
