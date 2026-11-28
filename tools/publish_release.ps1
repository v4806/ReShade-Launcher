[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$Tag,
    [Parameter(Mandatory = $true)]
    [string]$NotesFile,
    [string]$Title = $Tag,
    [string]$Repository = "v4806/ReShade-Launcher",
    [string]$TargetCommitish = "main",
    [switch]$DryRun
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$releaseDir = Join-Path $root "dist\release"
$notesPath = (Resolve-Path -LiteralPath $NotesFile).Path
$notes = [IO.File]::ReadAllText($notesPath, [Text.Encoding]::UTF8)

function Get-GitHubToken {
    foreach ($name in @("GH_TOKEN", "GITHUB_TOKEN")) {
        $value = [Environment]::GetEnvironmentVariable($name)
        if (-not [string]::IsNullOrWhiteSpace($value)) {
            return $value
        }
    }
    $credential = "protocol=https`nhost=github.com`n`n" | git credential fill 2>$null
    $token = ($credential |
        Where-Object { $_ -like "password=*" } |
        Select-Object -First 1) -replace "^password=", ""
    if ([string]::IsNullOrWhiteSpace($token)) {
        throw "No GitHub token is available through git credential."
    }
    return $token
}

function Get-ReleaseAssetPath {
    param([string]$Name)
    $releasePath = Join-Path $releaseDir $Name
    if (Test-Path -LiteralPath $releasePath -PathType Leaf) {
        return $releasePath
    }
    $rootPath = Join-Path $root $Name
    if (Test-Path -LiteralPath $rootPath -PathType Leaf) {
        return $rootPath
    }
    throw "Release asset was not found: $Name"
}

$version = $Tag.TrimStart("v", "V")
$installerName = "ReShade-Launcher-installer-v$version.exe"
$portableName = "ReShade-Launcher-portable-v$version.zip"
$fullShaders = @(
    Get-ChildItem -LiteralPath $releaseDir -File |
        Where-Object { $_.Name -like "ReShade-Launcher-shaders-full-*.zip" }
)
if ($fullShaders.Count -ne 1) {
    throw "Expected exactly one full shader asset, found $($fullShaders.Count)."
}

$assetNames = @(
    $installerName,
    $portableName,
    $fullShaders[0].Name,
    "AzurPromilia.zip",
    "Client-Win64-Shipping.zip",
    "Endfield.zip",
    "ZenlessZoneZero.zip",
    "update_manifest.json",
    "version.json"
)
$assets = @(
    $assetNames | ForEach-Object {
        $path = Get-ReleaseAssetPath $_
        [pscustomobject]@{
            Name = $_
            Path = $path
            Size = (Get-Item -LiteralPath $path).Length
            Digest = "sha256:" + (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
        }
    }
)

if ($DryRun) {
    $assets | Select-Object Name, Size, Digest | Format-Table -AutoSize
    Write-Host "Release preflight passed for $Tag."
    return
}

$token = Get-GitHubToken
$headers = @{
    "User-Agent" = "ReShade-Launcher-Release"
    "Accept" = "application/vnd.github+json"
    "Authorization" = "Bearer $token"
    "X-GitHub-Api-Version" = "2022-11-28"
}
$releaseApi = "https://api.github.com/repos/$Repository/releases"
$release = $null
try {
    $release = Invoke-RestMethod -Headers $headers -Uri "$releaseApi/tags/$Tag"
} catch {
    $status = $_.Exception.Response.StatusCode.value__
    if ($status -ne 404) {
        throw
    }
}

if ($null -ne $release -and -not $release.draft) {
    throw "Release $Tag is already published. Refusing to replace a published release."
}

if ($null -eq $release) {
    $body = [ordered]@{
        tag_name = $Tag
        target_commitish = $TargetCommitish
        name = $Title
        body = $notes
        draft = $true
        prerelease = $false
    } | ConvertTo-Json -Depth 4
    $bodyBytes = [Text.Encoding]::UTF8.GetBytes($body)
    $release = Invoke-RestMethod `
        -Method Post `
        -Headers $headers `
        -ContentType "application/json; charset=utf-8" `
        -Body $bodyBytes `
        -Uri $releaseApi
    Write-Host "Created draft release $Tag."
} else {
    $body = [ordered]@{
        name = $Title
        body = $notes
        draft = $true
        prerelease = $false
    } | ConvertTo-Json -Depth 4
    $bodyBytes = [Text.Encoding]::UTF8.GetBytes($body)
    $release = Invoke-RestMethod `
        -Method Patch `
        -Headers $headers `
        -ContentType "application/json; charset=utf-8" `
        -Body $bodyBytes `
        -Uri "$releaseApi/$($release.id)"
    Write-Host "Reused draft release $Tag."
}

foreach ($asset in $assets) {
    $existing = $release.assets |
        Where-Object { $_.name -eq $asset.Name } |
        Select-Object -First 1
    if ($null -ne $existing) {
        if ($existing.size -eq $asset.Size -and $existing.digest -eq $asset.Digest) {
            Write-Host "Asset already current: $($asset.Name)"
            continue
        }
        Invoke-RestMethod `
            -Method Delete `
            -Headers $headers `
            -Uri "https://api.github.com/repos/$Repository/releases/assets/$($existing.id)" |
            Out-Null
        Write-Host "Deleted outdated draft asset: $($asset.Name)"
    }

    $escapedName = [Uri]::EscapeDataString($asset.Name)
    $uploadUri = "https://uploads.github.com/repos/$Repository/releases/$($release.id)/assets?name=$escapedName"
    Write-Host "Uploading $($asset.Name) ($($asset.Size) bytes)..."
    Invoke-RestMethod `
        -Method Post `
        -Headers $headers `
        -ContentType "application/octet-stream" `
        -InFile $asset.Path `
        -Uri $uploadUri |
        Out-Null
}

$release = Invoke-RestMethod -Headers $headers -Uri "$releaseApi/$($release.id)"
$uploadedNames = @($release.assets | ForEach-Object { $_.name })
foreach ($asset in $assets) {
    if ($uploadedNames -notcontains $asset.Name) {
        throw "Draft release is missing uploaded asset: $($asset.Name)"
    }
    $uploaded = $release.assets | Where-Object { $_.name -eq $asset.Name } | Select-Object -First 1
    if ($uploaded.size -ne $asset.Size) {
        throw "Uploaded size mismatch: $($asset.Name)"
    }
    if (-not [string]::IsNullOrWhiteSpace($uploaded.digest) -and $uploaded.digest -ne $asset.Digest) {
        throw "Uploaded digest mismatch: $($asset.Name)"
    }
}

$publishBody = [Text.Encoding]::UTF8.GetBytes(
    (@{ draft = $false } | ConvertTo-Json)
)
$release = Invoke-RestMethod `
    -Method Patch `
    -Headers $headers `
    -ContentType "application/json; charset=utf-8" `
    -Body $publishBody `
    -Uri "$releaseApi/$($release.id)"

if ($release.draft) {
    throw "Release $Tag is still a draft after publishing."
}

Write-Host "Published $($release.html_url) with $($release.assets.Count) assets."
