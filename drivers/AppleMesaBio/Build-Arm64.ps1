param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Debug",
    [string]$ArtifactDirectory = (Join-Path $PSScriptRoot "artifacts")
)

$ErrorActionPreference = "Stop"

$driverProject  = Join-Path $PSScriptRoot "AppleMesaBio.vcxproj"
$adapterProject = Join-Path $PSScriptRoot "adapters\AppleMesaBioAdapter.vcxproj"

if (-not (Get-Command msbuild.exe -ErrorAction SilentlyContinue)) {
    throw "msbuild.exe was not found. Run this from a Visual Studio Developer Command Prompt with the Windows 11 WDK installed."
}

# The adapter DLL first: the driver package copies it, and a stale DLL beside a
# fresh .sys is exactly the protocol-revision mismatch the adapters refuse to
# attach across.
foreach ($project in @($adapterProject, $driverProject)) {
    & msbuild.exe $project "/t:Clean;Build" /m `
        /p:Configuration=$Configuration `
        /p:Platform=ARM64 `
        /p:SignMode=TestSign
    if ($LASTEXITCODE -ne 0) {
        throw "ARM64 build failed for $project with exit code $LASTEXITCODE"
    }
}

$wanted = @(
    @{ BaseName = "AppleMesaBio";        Extensions = @(".sys", ".inf", ".cat", ".cer"); Required = @(".sys", ".inf", ".cat") },
    @{ BaseName = "AppleMesaBioAdapter"; Extensions = @(".dll");                          Required = @(".dll") }
)

$outputs = Get-ChildItem -Path $PSScriptRoot -Recurse -File |
    Where-Object { $_.FullName -notlike "$ArtifactDirectory*" } |
    Sort-Object LastWriteTime -Descending

foreach ($group in $wanted) {
    foreach ($extension in $group.Required) {
        $hit = $outputs | Where-Object { $_.BaseName -eq $group.BaseName -and $_.Extension -eq $extension }
        if (-not $hit) {
            throw "The WDK build did not produce a $($group.BaseName)$extension file"
        }
    }
}

Remove-Item -Path $ArtifactDirectory -Recurse -Force -ErrorAction SilentlyContinue
New-Item -Path $ArtifactDirectory -ItemType Directory | Out-Null

foreach ($group in $wanted) {
    foreach ($extension in $group.Extensions) {
        $source = $outputs |
            Where-Object { $_.BaseName -eq $group.BaseName -and $_.Extension -eq $extension } |
            Select-Object -First 1
        if ($source) {
            Copy-Item -Path $source.FullName -Destination $ArtifactDirectory
        }
    }
}

$inf = Join-Path $ArtifactDirectory "AppleMesaBio.inf"
if (Get-Command infverif.exe -ErrorAction SilentlyContinue) {
    & infverif.exe /w $inf
    if ($LASTEXITCODE -ne 0) {
        throw "InfVerif failed with exit code $LASTEXITCODE"
    }
}

Get-ChildItem -Path $ArtifactDirectory -File |
    Sort-Object Name |
    ForEach-Object {
        $hash = Get-FileHash -Path $_.FullName -Algorithm SHA256
        "{0}  {1}" -f $hash.Hash.ToLowerInvariant(), $_.Name
    } | Set-Content -Path (Join-Path $ArtifactDirectory "SHA256SUMS.txt") -Encoding Ascii

Write-Host "ARM64 biometric package ready at $ArtifactDirectory"
Get-Content (Join-Path $ArtifactDirectory "SHA256SUMS.txt")
