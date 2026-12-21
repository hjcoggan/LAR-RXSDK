<#
.SYNOPSIS
    Publishes the prebuilt SDKs of one commit as the release sdk-<12 digits> of mzzvxm/LAR-RXSDK, the way the
    workflow's "prepare", build and "manifest" jobs do (Windows PowerShell 5.1 and the GitHub CLI, gh).

.DESCRIPTION
    This writes to GitHub: it makes a release (a pre-release, not the latest one) and uploads files to it. Run it
    on purpose, after build-windows.ps1 / build-linux.sh and manifest.py. Use -DryRun first to see what it would do.

    Order, as in the workflow:
      1. the commit must exist on GitHub (the release's tag is made on it)
      2. the release sdk-<12> is made if it is not there; if it exists its live sdk-prebuilt-<12>.json is read first
         and a local json that would drop any entry it has is refused
      3. every new file is validated before anything on the release is touched
      4. the archives and their .sha256 files are uploaded (only new/changed ones; --clobber replaces files of an
         earlier try); when an entry the live json names changes, the old json is taken away just before this
      5. sdk-prebuilt-<12>.json is uploaded LAST; the live json before the upload and the local json are kept on
         disk, the recovery command is printed, and a failed rerun can upload just the json when the archives are
         already on the release
      6. the release and its json are read back and compared with the local files byte for byte

    Before anything live is touched the files are checked: the json's entries against the archives (size, SHA-256,
    the .sha256 files, the commit, the url the launcher will use).

.PARAMETER Commit
    The full 40-digit hash of the commit the SDKs were built from (or anything GitHub's commits API resolves).

.PARAMETER Out
    The folder with the archives and sdk-prebuilt-<12>.json (the -Out of build-windows.ps1, the <outdir> of
    build-linux.sh; both can write to the same folder, which is what manifest.py reads).

.PARAMETER Repo
    The repository that holds the release. Default mzzvxm/LAR-RXSDK, where the launcher looks.

.PARAMETER DryRun
    Show the commands that write, and run only the ones that read.

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File upload.ps1 -Commit '<40 digits>' -Out '<out folder>' -DryRun
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Commit,
    [Parameter(Mandatory = $true)][string]$Out,
    [string]$Repo = 'mzzvxm/LAR-RXSDK',
    [switch]$DryRun
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

function Resolve-Absolute([string]$Path) {
    if ([IO.Path]::IsPathRooted($Path)) { return [IO.Path]::GetFullPath($Path) }
    return [IO.Path]::GetFullPath((Join-Path (Get-Location).ProviderPath $Path))
}

function Get-Sha256([string]$Path) {
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        $stream = [IO.File]::OpenRead($Path)
        try { return ([BitConverter]::ToString($sha.ComputeHash($stream)) -replace '-', '').ToLowerInvariant() }
        finally { $stream.Dispose() }
    } finally { $sha.Dispose() }
}

# Runs gh and returns its stdout lines and exit code. Nothing is shown. (stderr lines are dropped: in Windows
# PowerShell 5.1 they would become errors.)
function Get-GhText {
    param([Parameter(Mandatory = $true)][string[]]$Arguments)
    $savedPreference = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try { $lines = @(& gh @Arguments 2>$null) } finally { $ErrorActionPreference = $savedPreference }
    return [pscustomobject]@{ Output = $lines; ExitCode = $LASTEXITCODE }
}

# The same, with stderr folded into Output, for the release lookup where the error text decides what happened.
function Get-GhTextWithErrors {
    param([Parameter(Mandatory = $true)][string[]]$Arguments)
    $savedPreference = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try { $lines = @(& gh @Arguments 2>&1 | ForEach-Object { $_.ToString() }) } finally { $ErrorActionPreference = $savedPreference }
    return [pscustomobject]@{ Output = $lines; ExitCode = $LASTEXITCODE }
}

# Tells a missing release (HTTP 404) from any other gh failure (rate limit, network, token): the others abort.
function Get-ReleaseInfo([string]$Tag) {
    $result = Get-GhTextWithErrors -Arguments @('api', "repos/$Repo/releases/tags/$Tag")
    if ($result.ExitCode -eq 0) {
        try { $release = ($result.Output -join "`n") | ConvertFrom-Json }
        catch { throw "GitHub returned a release description that could not be read: $($result.Output -join ' ')" }
        return [pscustomobject]@{ Exists = $true; Release = $release; Error = $null }
    }
    $text = ($result.Output -join ' ').Trim()
    if ($text -match 'HTTP 404|Not Found') {
        return [pscustomobject]@{ Exists = $false; Release = $null; Error = $text }
    }
    throw "Could not check whether release $Tag exists: $text"
}

# Runs gh to write something: shown, stops the script on a failure; with -DryRun it only prints the command.
function Invoke-GhWrite {
    param([Parameter(Mandatory = $true)][string[]]$Arguments, [Parameter(Mandatory = $true)][string]$What)
    if ($DryRun) {
        Write-Host ('[dry run] gh ' + ($Arguments -join ' '))
        return
    }
    $savedPreference = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try { & gh @Arguments | Out-Host } finally { $ErrorActionPreference = $savedPreference }
    if ($LASTEXITCODE -ne 0) { throw ('{0} failed (exit code {1}).' -f $What, $LASTEXITCODE) }
}

$OutRoot = (Resolve-Absolute $Out).TrimEnd('\')
if (-not (Test-Path -LiteralPath $OutRoot)) { throw "$OutRoot does not exist." }
if ($null -eq (Get-Command gh -ErrorAction SilentlyContinue)) { throw 'The GitHub CLI (gh) is not on PATH.' }
$env:GH_REPO = $Repo
$env:GH_PROMPT_DISABLED = '1'

# ---- Who is acting, and may they write to the repository ----
$auth = Get-GhText -Arguments @('auth', 'status')
if ($auth.ExitCode -ne 0) { throw 'gh is not signed in (gh auth login).' }
$login = (Get-GhText -Arguments @('api', 'user', '--jq', '.login')).Output
$canPush = (Get-GhText -Arguments @('api', "repos/$Repo", '--jq', '.permissions.push')).Output
Write-Host ("gh user: {0}; push access to {1}: {2}" -f ($login -join ''), $Repo, ($canPush -join ''))
if (($canPush -join '') -ne 'true') {
    if ($DryRun) { Write-Warning "No push access to ${Repo}: a real run would stop here." }
    else { throw "No push access to $Repo (a release needs it)." }
}

# ---- The commit ----
$shaReply = Get-GhText -Arguments @('api', "repos/$Repo/commits/$Commit", '--jq', '.sha')
$sha = ($shaReply.Output -join '').Trim().ToLowerInvariant()
if ($shaReply.ExitCode -ne 0 -or $sha -notmatch '^[0-9a-f]{40}$') {
    throw "The commit $Commit is not in $Repo on GitHub. Push the commit first: the release's tag is made on it."
}
if ($Commit -match '^[0-9a-f]{40}$' -and $Commit.ToLowerInvariant() -ne $sha) { throw "GitHub resolved $Commit to $sha." }
$short = $sha.Substring(0, 12)
$tag = "sdk-$short"
$manifestName = "sdk-prebuilt-$short.json"
$manifestPath = Join-Path $OutRoot $manifestName
$liveBackupPath = Join-Path $OutRoot ("live-" + $manifestName)
Write-Host "Commit $sha -> release $tag of $Repo"

# ---- The files: the json, and every archive it names, checked against each other ----
if (-not (Test-Path -LiteralPath $manifestPath)) { throw "$manifestPath is missing: run manifest.py $sha $OutRoot first." }
$manifest = [IO.File]::ReadAllText($manifestPath) | ConvertFrom-Json
$entries = @()
foreach ($key in 'sdkPrebuilt', 'sdkPrebuiltLinux', 'sdkPrebuiltMac', 'sdkPrebuiltMacDxc') {
    $entry = $manifest.$key
    if ($null -ne $entry) { $entries += [pscustomobject]@{ Key = $key; Entry = $entry } }
}
if ($entries.Count -eq 0) { throw "$manifestName has no entry." }

$attempt = 0
$releaseExists = $false
$live = $null
$liveAssets = @{}
$deleteOldJson = $false
$assetFiles = @()
$expectedListing = @()

while ($true) {
    $attempt++
    $releaseInfo = Get-ReleaseInfo $tag
    $releaseExists = $releaseInfo.Exists
    $live = $null
    $liveAssets = @{}
    $deleteOldJson = $false
    $assetFiles = @()
    $expectedListing = @()

    # ---- The release's live json: never drop an entry the release already publishes ----
    if ($releaseExists) {
        $existing = $releaseInfo.Release
        foreach ($asset in @($existing.assets)) {
            if ($null -ne $asset) { $liveAssets[[string]$asset.name] = [int64]$asset.size }
        }
        if ($liveAssets.ContainsKey($manifestName)) {
            $liveDir = Join-Path ([IO.Path]::GetTempPath()) ("lar-live-$short-" + [guid]::NewGuid().ToString('N'))
            New-Item -ItemType Directory -Path $liveDir | Out-Null
            $livePath = Join-Path $liveDir $manifestName
            try {
                $download = Get-GhText -Arguments @('release', 'download', $tag, '--pattern', $manifestName, '--dir', $liveDir, '--clobber')
                if ($download.ExitCode -ne 0) { throw "Could not read the live $manifestName to compare with: $($download.Output -join ' ')" }
                if (-not (Test-Path -LiteralPath $livePath)) { throw "The live manifest download did not write $livePath." }
                $liveBytes = [IO.File]::ReadAllBytes($livePath)
                $live = [Text.Encoding]::UTF8.GetString($liveBytes) | ConvertFrom-Json
            } finally { Remove-Item -LiteralPath $liveDir -Recurse -Force -ErrorAction SilentlyContinue }
            if (-not $DryRun) {
                [IO.File]::WriteAllBytes($liveBackupPath, $liveBytes)
                Write-Host "The live json from before this upload is kept at $liveBackupPath"
            }
            foreach ($prop in $live.PSObject.Properties) {
                if ($null -eq $manifest.($prop.Name)) {
                    throw "The live $manifestName lists $($prop.Name), which this $manifestName would drop. Merge the live entries first (manifest.py $sha $OutRoot --merge-existing <downloaded $manifestName>); nothing was uploaded."
                }
            }
            $allKeys = New-Object System.Collections.Generic.List[string]
            foreach ($prop in $live.PSObject.Properties) { if (-not $allKeys.Contains($prop.Name)) { $allKeys.Add($prop.Name) } }
            foreach ($item in $entries) { if (-not $allKeys.Contains($item.Key)) { $allKeys.Add($item.Key) } }
            foreach ($key in ($allKeys | Sort-Object)) {
                $liveEntry = $live.($key)
                $localEntry = $manifest.($key)
                if ($null -eq $liveEntry) {
                    Write-Host "adding $key`: $($localEntry.asset) sha256 $($localEntry.sha256)"
                } elseif ($null -eq $localEntry) {
                    Write-Host "removing $key`: $($liveEntry.asset) sha256 $($liveEntry.sha256)"
                } elseif (($liveEntry | ConvertTo-Json -Depth 8 -Compress) -eq ($localEntry | ConvertTo-Json -Depth 8 -Compress)) {
                    Write-Host "keeping $key`: $($localEntry.asset) sha256 $($localEntry.sha256)"
                } else {
                    Write-Host "replacing $key`: $($liveEntry.asset) sha256 $($liveEntry.sha256) -> $($localEntry.asset) sha256 $($localEntry.sha256)"
                }
            }
            $replacing = $false
            foreach ($prop in $live.PSObject.Properties) {
                if ($null -eq $prop.Value) { continue }
                $localEntry = $manifest.($prop.Name)
                if ($null -ne $localEntry -and
                    (($prop.Value | ConvertTo-Json -Depth 8 -Compress) -ne ($localEntry | ConvertTo-Json -Depth 8 -Compress))) {
                    $replacing = $true
                }
            }
            Write-Host "The release $tag exists with $manifestName; every entry it names is kept in this upload."
            if ($replacing) {
                $deleteOldJson = $true
                Write-Host 'This upload replaces an entry the live json names; the old json is taken away just before the archive upload, after every file is validated.'
            }
        } else {
            Write-Host "The release $tag exists; it has no $manifestName yet, so the new one is added last."
            # No live json: do not let a json that leaves archives already on the release unlisted go up
            # (the state after a failed json upload or a failed replacement).
            $listedOnRelease = @{}
            foreach ($item in $entries) {
                $listedOnRelease[[string]$item.Entry.asset] = $true
                $listedOnRelease[[string]$item.Entry.asset + '.sha256'] = $true
            }
            $unlisted = @()
            foreach ($name in $liveAssets.Keys) {
                if ([string]$name -eq $manifestName) { continue }
                if (-not $listedOnRelease.ContainsKey([string]$name)) { $unlisted += [string]$name }
            }
            $matchesBackup = $false
            if (Test-Path -LiteralPath $liveBackupPath) {
                try {
                    $backup = [IO.File]::ReadAllText($liveBackupPath) | ConvertFrom-Json
                    $matchesBackup = $true
                    foreach ($prop in $backup.PSObject.Properties) {
                        $localEntry = $manifest.($prop.Name)
                        if ($null -eq $localEntry -or
                            (($prop.Value | ConvertTo-Json -Depth 8 -Compress) -ne ($localEntry | ConvertTo-Json -Depth 8 -Compress))) {
                            $matchesBackup = $false
                            break
                        }
                    }
                } catch { $matchesBackup = $false }
            }
            if (-not $matchesBackup -and $unlisted.Count -gt 0) {
                throw "The release $tag has no $manifestName but holds $($unlisted -join ', '), which this $manifestName does not list. Merge those platforms first or restore the saved live json ($liveBackupPath); nothing was uploaded."
            }
        }
    }

    # ---- Validate every new file before anything live is touched ----
    foreach ($item in $entries) {
        $entry = $item.Entry
        $label = if ($item.Key -eq 'sdkPrebuiltMacDxc') { "dxc $($entry.dxcCommit)" } else { "toolchain $($entry.toolchain)" }
        $onReleaseSameSize = $liveAssets.ContainsKey([string]$entry.asset) -and $liveAssets[[string]$entry.asset] -eq [int64]$entry.size
        $liveEntry = $null
        if ($null -ne $live) { $liveEntry = $live.($item.Key) }
        if ($null -ne $live -and $null -ne $liveEntry -and
            (($liveEntry | ConvertTo-Json -Depth 8 -Compress) -eq ($entry | ConvertTo-Json -Depth 8 -Compress)) -and $onReleaseSameSize) {
            Write-Host ('{0}: {1}  {2}  is already on the release; not uploaded again' -f $item.Key, $entry.asset, $label)
            continue
        }
        if ($null -eq $live -and $onReleaseSameSize) {
            # No live json (a rerun after a failed json upload, or a release whose json was not added yet): an archive
            # already on the release with the entry's size needs no local copy.
            $expectedUrl = "https://github.com/$Repo/releases/download/$tag/$($entry.asset)"
            if ([string]$entry.url -ne $expectedUrl) { throw "$($entry.asset) has the url $($entry.url), expected $expectedUrl." }
            Write-Host ('{0}: {1}  {2}  is already on the release; not uploaded again' -f $item.Key, $entry.asset, $label)
            continue
        }
        $archive = Join-Path $OutRoot $entry.asset
        $shaFile = $archive + '.sha256'
        foreach ($needed in @($archive, $shaFile)) {
            if (-not (Test-Path -LiteralPath $needed)) { throw "$needed is missing ($($item.Key) names it)." }
        }
        $actualSha = Get-Sha256 $archive
        $actualSize = (Get-Item -LiteralPath $archive).Length
        $shaFileText = ([IO.File]::ReadAllText($shaFile)).Trim()
        $expectedUrl = "https://github.com/$Repo/releases/download/$tag/$($entry.asset)"
        $problems = @()
        if ($actualSha -ne [string]$entry.sha256) { $problems += "SHA-256 is $actualSha, the json says $($entry.sha256)" }
        if ($actualSize -ne [int64]$entry.size) { $problems += "size is $actualSize, the json says $($entry.size)" }
        if (-not $shaFileText.StartsWith($actualSha)) { $problems += "the .sha256 file does not start with $actualSha" }
        if ([string]$entry.url -ne $expectedUrl) { $problems += "the url is $($entry.url), expected $expectedUrl" }
        if ($item.Key -eq 'sdkPrebuiltMacDxc') {
            if ([string]$entry.dxcCommit -notmatch '^[0-9a-f]{40}$') { $problems += "the json says DXC commit $($entry.dxcCommit)" }
            if ([string]$entry.architecture -ne 'arm64') { $problems += "the json says architecture $($entry.architecture)" }
            if ([string]$entry.macosDeploymentTarget -ne '26.0') { $problems += "the json says macOS target $($entry.macosDeploymentTarget)" }
            if ($entry.asset -notmatch "^lar-rxsdk-mac-dxc-$short-v[0-9.]+\.tar\.gz$") { $problems += 'the asset name does not carry the commit and DXC version' }
            if ([string]$entry.appleClangMajor -notmatch '^[0-9]+$') { $problems += 'the json names no Apple clang major' }
        } else {
            if ([string]$entry.sdkCommit -ne $sha) { $problems += "the json says commit $($entry.sdkCommit)" }
            if (-not $entry.asset.StartsWith("lar-rxsdk-prebuilt-$short-") -or -not $entry.asset.Contains($entry.toolchain)) { $problems += 'the asset name does not carry the commit and the toolchain' }
            if ($item.Key -eq 'sdkPrebuiltMac') {
                if ([string]$entry.toolchain -ne 'macos-arm64' -or [string]$entry.architecture -ne 'arm64' -or [string]$entry.macosDeploymentTarget -ne '26.0') { $problems += 'the Mac entry is not arm64 / macOS 26.0 with the macos-arm64 toolchain' }
                if ([string]$entry.appleClangMajor -notmatch '^[0-9]+$') { $problems += 'the json names no Apple clang major' }
            }
        }
        if ($problems.Count -gt 0) { throw ("$($entry.asset) does not agree with $manifestName`:`n  " + ($problems -join "`n  ")) }
        Write-Host ('{0}: {1}  {2:N1} MB  sha256 {3}  {4}' -f $item.Key, $entry.asset, ($actualSize / 1MB), $actualSha, $label)
        $assetFiles += [pscustomobject]@{ Name = $entry.asset; Path = $archive; Size = $actualSize }
        $assetFiles += [pscustomobject]@{ Name = $entry.asset + '.sha256'; Path = $shaFile; Size = (Get-Item -LiteralPath $shaFile).Length }
    }

    # ---- The release (the workflow's "Make the release if it is not there") ----
    if (-not $releaseExists) {
        # The workflow's release text, word for word.
        $notes = (@(
                "Prebuilt LAR-RXSDK, built from commit $sha.",
                '',
                "The LARecomp launcher downloads this SDK instead of building it on the player's PC. It is not meant to be downloaded by hand.",
                '',
                "Windows: built with llvm-mingw (a .zip). Linux: built with the launcher's Linux build kit (a .tar.br). macOS: built with Apple clang for macOS 26.0 on Apple silicon (a .tar.gz), with the pinned DirectXShaderCompiler library (a .tar.gz) in the same release. Each file has a .sha256 beside it.",
                '',
                "$manifestName lists the files with their SHA-256 and size. It is added when the builds are done: a release without it is not finished yet.") -join "`n")
        $notesFile = Join-Path ([IO.Path]::GetTempPath()) ("lar-release-notes-$short.txt")
        [IO.File]::WriteAllText($notesFile, $notes, (New-Object Text.UTF8Encoding($false)))
        try {
            # --target makes the new tag sdk-<12> point at the commit.
            $createArguments = @('release', 'create', $tag, '--target', $sha, '--title', "Prebuilt SDK $short", '--notes-file', $notesFile, '--prerelease', '--latest=false')
            if ($DryRun) {
                Write-Host ('[dry run] gh ' + ($createArguments -join ' '))
            } else {
                $savedPreference = $ErrorActionPreference
                $ErrorActionPreference = 'Continue'
                try { & gh @createArguments | Out-Host } finally { $ErrorActionPreference = $savedPreference }
                if ($LASTEXITCODE -ne 0) {
                    # Another run may have made it a moment ago: look again and re-enter the live-json guard with it.
                    $afterCreate = Get-ReleaseInfo $tag
                    if (-not $afterCreate.Exists) { throw "gh release create $tag failed, and the release is not there." }
                    if ($attempt -ge 2) { throw "gh release create $tag failed, and the release is there now." }
                    continue
                }
            }
        } finally { Remove-Item -LiteralPath $notesFile -Force -ErrorAction SilentlyContinue }
    }
    break
}

# Build the expected listing for the read-back: every entry's archive, the uploaded .sha256 files and the json.
foreach ($item in $entries) {
    $entry = $item.Entry
    $expectedListing += [pscustomobject]@{ Name = [string]$entry.asset; Size = [int64]$entry.size }
}
foreach ($file in $assetFiles) {
    if ($file.Name.EndsWith('.sha256')) { $expectedListing += [pscustomobject]@{ Name = $file.Name; Size = [int64]$file.Size } }
}
$manifestFile = [pscustomobject]@{ Name = $manifestName; Path = $manifestPath; Size = (Get-Item -LiteralPath $manifestPath).Length }
$expectedListing += [pscustomobject]@{ Name = $manifestName; Size = [int64]$manifestFile.Size }
$evaluated = @()
foreach ($file in $expectedListing) {
    if ($evaluated | Where-Object { $_.Name -eq $file.Name }) { continue }
    $evaluated += $file
}
$expectedListing = $evaluated

# ---- The archives and their .sha256 files, then the json last ----
$recovery = "gh release upload $tag `"$manifestPath`" --clobber"
$liveRecovery = if (Test-Path -LiteralPath $liveBackupPath) { "gh release upload $tag `"$liveBackupPath`" --clobber" } else { $null }
# When an entry the live json names changes, its json goes away only now, after everything was validated.
if ($deleteOldJson) {
    Invoke-GhWrite -What 'gh release delete-asset' -Arguments @('release', 'delete-asset', $tag, $manifestName, '--yes')
}
if ($assetFiles.Count -gt 0) {
    $archiveArguments = @('release', 'upload', $tag)
    foreach ($file in $assetFiles) { $archiveArguments += $file.Path }
    $archiveArguments += '--clobber'
    try {
        Invoke-GhWrite -What 'Uploading the archives' -Arguments $archiveArguments
    } catch {
        Write-Host 'An archive upload failed.'
        if ($deleteOldJson) {
            Write-Host "The old $manifestName was already taken away; the release has no $manifestName now."
            if ($liveRecovery) { Write-Host "Restore the previous json with: $liveRecovery" }
        } else {
            Write-Host "The live $manifestName is still in place."
        }
        Write-Host "Recovery: fix the archive upload and rerun, or put the local json back with: $recovery"
        throw
    }
} else {
    Write-Host 'No archive changed; only the json is uploaded.'
}
Write-Host "If the json upload fails, put $manifestName back with: $recovery"
if (Test-Path -LiteralPath $liveBackupPath) { Write-Host "The live json from before this upload is kept at $liveBackupPath (the local json is at $manifestPath)." }
try {
    Invoke-GhWrite -What "Uploading $manifestName" -Arguments @('release', 'upload', $tag, $manifestPath, '--clobber')
} catch {
    Write-Host "Recovery: $recovery"
    Write-Host "The local json is kept at $manifestPath."
    if (Test-Path -LiteralPath $liveBackupPath) { Write-Host "The live json from before this upload is kept at $liveBackupPath." }
    throw
}

# ---- Read it back ----
if ($DryRun) {
    Write-Host '[dry run] nothing was written; the release was not read back.'
    exit 0
}
$afterInfo = Get-ReleaseInfo $tag
if (-not $afterInfo.Exists) { throw "Could not read the release $tag back." }
$release = $afterInfo.Release
$listed = @{}
foreach ($asset in @($release.assets)) { if ($null -ne $asset) { $listed[[string]$asset.name] = [int64]$asset.size } }
$missing = @()
foreach ($file in $expectedListing) {
    if (-not $listed.ContainsKey($file.Name)) { $missing += "$($file.Name) is not on the release" }
    elseif ($listed[$file.Name] -ne [int64]$file.Size) { $missing += "$($file.Name) is $($listed[$file.Name]) bytes on the release, $($file.Size) here" }
}
if ($missing.Count -gt 0) { throw ("The release does not match the local files:`n  " + ($missing -join "`n  ")) }
$readDir = Join-Path ([IO.Path]::GetTempPath()) ("lar-read-" + $short + "-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $readDir | Out-Null
$readPath = Join-Path $readDir $manifestName
try {
    $readBack = Get-GhText -Arguments @('release', 'download', $tag, '--pattern', $manifestName, '--dir', $readDir, '--clobber')
    if ($readBack.ExitCode -ne 0 -or -not (Test-Path -LiteralPath $readPath)) { throw "Could not download $manifestName back from the release." }
    $onRelease = [IO.File]::ReadAllBytes($readPath)
    $localBytes = [IO.File]::ReadAllBytes($manifestPath)
    $same = $onRelease.Length -eq $localBytes.Length
    if ($same) {
        for ($i = 0; $i -lt $localBytes.Length; $i++) {
            if ($onRelease[$i] -ne $localBytes[$i]) { $same = $false; break }
        }
    }
    if (-not $same) { throw "$manifestName on the release is not the local file byte for byte. Recovery: $recovery" }
} finally { Remove-Item -LiteralPath $readDir -Recurse -Force -ErrorAction SilentlyContinue }
Write-Host ''
$releaseUrl = if ($null -ne $release.html_url) { $release.html_url } else { $release.url }
Write-Host "Done: $releaseUrl  (pre-release: $($release.prerelease))"
foreach ($file in $expectedListing) { Write-Host ('  {0,12:N0}  {1}' -f $file.Size, $file.Name) }
Write-Host "The launcher finds it by the tag $tag and the file $manifestName."
