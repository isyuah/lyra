param(
    [string] $InstallDir,
    [string] $Tag,
    [string] $Repository = 'isyuah/lyra',
    [string] $ArchivePath,
    [string] $Sha256,
    [switch] $NoPath,
    [string] $ExpectedVersion,
    [int] $WaitProcessId,
    [int] $ReleasePage,
    [string] $ReleaseOutput,
    [string] $PreparedPayload,
    [string] $ResultLog,
    [switch] $Help,
    [string] $DownloadProxy
)

$ErrorActionPreference = 'Stop'
if ($ExpectedVersion) { [Console]::OutputEncoding = [Text.UTF8Encoding]::new($false) }
if ($PSVersionTable.PSEdition -eq 'Desktop') { $env:PSModulePath = Join-Path $PSHOME 'Modules' }

$script:phaseLog = $null
$script:progress = $false
try { $script:progress = -not [Console]::IsOutputRedirected } catch { }

function Write-Phase([string] $Message) {
    $line = "==> $Message"
    if ($script:phaseLog) {
        '{0} {1}' -f (Get-Date -Format 'HH:mm:ss'), $line |
            Out-File -LiteralPath $script:phaseLog -Append -Encoding utf8
    }
    Write-Host $line
}

function Write-ByteProgress([string] $Activity, [long] $Written, [long] $Total) {
    if (-not $script:progress) { return }
    if ($Total -gt 0) {
        $percent = [int][Math]::Min(100, [Math]::Floor($Written * 100 / $Total))
        Write-Progress -Activity $Activity -Status ('{0:N1} / {1:N1} MB' -f ($Written / 1MB), ($Total / 1MB)) -PercentComplete $percent
    } else {
        Write-Progress -Activity $Activity -Status ('{0:N1} MB' -f ($Written / 1MB))
    }
}

function Write-CountProgress([string] $Activity, [int] $Done, [int] $Total, [string] $Unit) {
    if (-not $script:progress) { return }
    if ($Total -gt 0) {
        $percent = [int][Math]::Min(100, [Math]::Floor($Done * 100 / $Total))
        Write-Progress -Activity $Activity -Status ('{0} / {1} {2}' -f $Done, $Total, $Unit) -PercentComplete $percent
    } else {
        Write-Progress -Activity $Activity -Status ('{0} {1}' -f $Done, $Unit)
    }
}

function Clear-Progress([string] $Activity) {
    if ($script:progress) { Write-Progress -Activity $Activity -Completed }
}

if ($Help) {
    Write-Output 'Usage: install.ps1 [-InstallDir <directory>] [-Tag vX.Y.Z] [-DownloadProxy <https://host>]'
    Write-Output '       install.ps1 -InstallDir <directory> -Tag vX.Y.Z -ArchivePath <zip> -Sha256 <hash> [-NoPath]'
    exit 0
}

if (-not [Environment]::Is64BitOperatingSystem) { throw 'The Lyra SDK installer requires 64-bit Windows.' }
if ($Repository -notmatch '^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$') { throw "Invalid GitHub repository: $Repository" }
$releasesUri = "https://github.com/$Repository/releases"
if ($DownloadProxy) {
    if ($ArchivePath) { throw '-DownloadProxy requires a remote archive.' }
    if ($DownloadProxy -cnotmatch '\Ahttps://[A-Za-z0-9.-]+/?\z') { throw '-DownloadProxy requires an HTTPS origin.' }
    $DownloadProxy = $DownloadProxy.TrimEnd('/')
}
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

function Save-HttpsFile([uri] $Uri, [string] $Destination, [long] $MaxBytes, [int] $Redirects = 0,
                        [string] $Activity = 'Download', [switch] $ShowProgress) {
    try {
        for ($attempt = 0; $attempt -le $Redirects; ++$attempt) {
            if ($Uri.Scheme -cne 'https') { throw 'SDK release downloads require HTTPS.' }
            $request = [Net.WebRequest]::CreateHttp($Uri)
            $request.AllowAutoRedirect = $false
            $request.UserAgent = 'Lyra-SDK-Installer'
            $request.Accept = 'application/vnd.github+json, */*'
            $request.Timeout = 30000
            $request.ReadWriteTimeout = 30000
            $response = $request.GetResponse()
            try {
                if ([int] $response.StatusCode -eq 200) {
                    if ($response.ContentLength -gt $MaxBytes) { throw 'SDK download exceeds its size limit.' }
                    $total = [long] $response.ContentLength
                    $source = $response.GetResponseStream()
                    try {
                        $output = [IO.File]::Create($Destination)
                        try {
                            $buffer = [byte[]]::new(65536)
                            $written = [long] 0
                            $lastUpdate = [DateTime]::MinValue
                            while (($read = $source.Read($buffer, 0, $buffer.Length)) -gt 0) {
                                if ($output.Length + $read -gt $MaxBytes) { throw 'SDK download exceeds its size limit.' }
                                $output.Write($buffer, 0, $read)
                                $written += $read
                                if ($ShowProgress) {
                                    $now = [DateTime]::UtcNow
                                    if (($now - $lastUpdate).TotalMilliseconds -ge 100) {
                                        Write-ByteProgress $Activity $written $total
                                        $lastUpdate = $now
                                    }
                                }
                            }
                            if ($ShowProgress) { Write-ByteProgress $Activity $written $total }
                        } finally { $output.Dispose() }
                    } finally { $source.Dispose() }
                    return
                }
                if ([int] $response.StatusCode -notin @(301, 302, 303, 307, 308) -or -not $response.Headers['Location']) {
                    throw "Unexpected SDK download HTTP status: $($response.StatusCode)"
                }
                $Uri = [uri]::new($Uri, $response.Headers['Location'])
            } finally { $response.Dispose() }
        }
        throw 'Unexpected redirect while downloading SDK release data.'
    } finally {
        if ($ShowProgress) { Clear-Progress $Activity }
    }
}

function Test-ArchiveHash([string] $File, [string] $ExpectedHash) {
    Write-Phase 'Verifying the SDK archive SHA-256...'
    return (Get-FileHash -Algorithm SHA256 -LiteralPath $File).Hash -ieq $ExpectedHash
}

function Save-SdkArchive([string] $Uri, [string] $Destination, [string] $ExpectedHash) {
    $asset = [IO.Path]::GetFileName($Destination)
    $sources = if ($DownloadProxy) { $DownloadProxy }
        elseif ($Repository -ieq 'isyuah/lyra') { '', 'https://ghfast.top', 'https://gh-proxy.com', 'https://ghfile.geekertao.top' }
        else { '' }
    foreach ($proxy in $sources) {
        if ($proxy) {
            $source = "$proxy/$Uri"
            $activity = "Downloading $asset via $proxy"
        } else {
            $source = $Uri
            $activity = "Downloading $asset from GitHub"
        }
        Write-Phase "$activity..."
        try {
            Save-HttpsFile $source $Destination 1GB 5 -Activity $activity -ShowProgress
        } catch {
            Write-Phase "Download failed. $($_.Exception.Message)"
            continue
        }
        if (Test-ArchiveHash $Destination $ExpectedHash) { return }
        Write-Phase 'The downloaded SDK archive failed its SHA-256 check.'
    }
    throw "Could not download and verify $asset."
}

if ($ReleasePage -or $ReleaseOutput) {
    if ($ReleasePage -lt 1 -or -not $ReleaseOutput) { throw 'Supply a positive release page and an output path.' }
    Save-HttpsFile "https://api.github.com/repos/$Repository/releases?per_page=100&page=$ReleasePage" $ReleaseOutput 16MB
    exit 0
}

function Test-SdkDirectory([string] $Directory) {
    return (Test-Path -LiteralPath (Join-Path $Directory 'bin/lyra.exe') -PathType Leaf) -and
        (Test-Path -LiteralPath (Join-Path $Directory 'share/lyra/sdk-sha256.txt') -PathType Leaf)
}

function Find-ExistingSdk {
    $candidates = [Collections.Generic.List[string]]::new()
    foreach ($commandName in 'lyra.exe', 'lyra') {
        $command = Get-Command $commandName -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($command) { $candidates.Add((Split-Path (Split-Path $command.Source -Parent) -Parent)) }
    }
    foreach ($pathEntry in @($env:Path, [Environment]::GetEnvironmentVariable('Path', 'User'), [Environment]::GetEnvironmentVariable('Path', 'Machine'))) {
        foreach ($entry in ($pathEntry -split ';')) {
            if ([string]::IsNullOrWhiteSpace($entry)) { continue }
            $bin = $entry.Trim().Trim('"')
            if ((Split-Path $bin -Leaf) -ieq 'bin') { $candidates.Add((Split-Path $bin -Parent)) }
        }
    }
    foreach ($candidate in $candidates | Select-Object -Unique) {
        if ((Test-Path -LiteralPath $candidate -PathType Container) -and (Test-SdkDirectory $candidate)) {
            return [IO.Path]::GetFullPath($candidate)
        }
    }
    return $null
}

function Assert-SdkVersion([string] $Directory, [string] $Version) {
    $actualVersion = (& (Join-Path $Directory 'bin/lyra.exe') --version | Out-String).Trim()
    if ($LASTEXITCODE -ne 0 -or $actualVersion -ne "lyra $Version") {
        throw "Expected 'lyra $Version', got '$actualVersion'."
    }
}

function Test-RelativeSdkPath([string] $Path) {
    return $Path -and $Path -notmatch '[\\<>:"|?*\x00-\x1f\x7f]|[ .](/|$)|^/|//'
}

function Assert-SdkFiles([string] $Directory, [string] $Activity = 'Verifying SDK files') {
    $root = [IO.Path]::GetFullPath($Directory).TrimEnd('\') + '\'
    $manifest = Join-Path $Directory 'share/lyra/sdk-sha256.txt'
    $expected = @{}
    foreach ($line in Get-Content -Encoding UTF8 -LiteralPath $manifest) {
        if ($line -notmatch '^([0-9A-Fa-f]{64})  (.+)$') { throw 'The SDK file manifest is malformed.' }
        $relative = $Matches[2]
        $hash = $Matches[1]
        if (-not (Test-RelativeSdkPath $relative) -or $expected.ContainsKey($relative)) {
            throw "The SDK manifest contains an unsafe or duplicate path: $relative"
        }
        $expected.Add($relative, $hash)
    }
    if (-not $expected.ContainsKey('bin/lyra.exe')) { throw 'The SDK manifest does not cover bin/lyra.exe.' }
    $total = $expected.Count
    $done = 0
    $lastUpdate = [DateTime]::MinValue
    $directories = [Collections.Generic.Stack[string]]::new()
    $directories.Push($Directory)
    try {
        while ($directories.Count) {
            foreach ($entry in Get-ChildItem -LiteralPath ($directories.Pop()) -Force) {
                $relative = $entry.FullName.Substring($root.Length).Replace('\', '/')
                if ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "Unexpected SDK link: $relative" }
                if ($entry.PSIsContainer) { $directories.Push($entry.FullName); continue }
                if ($relative -ieq 'share/lyra/sdk-sha256.txt') { continue }
                if (-not $expected.ContainsKey($relative) -or (Get-FileHash -Algorithm SHA256 -LiteralPath $entry.FullName).Hash -ine $expected[$relative]) {
                    throw "The SDK file failed manifest verification: $relative"
                }
                $expected.Remove($relative)
                ++$done
                if ($script:progress) {
                    $now = [DateTime]::UtcNow
                    if (($now - $lastUpdate).TotalMilliseconds -ge 100) {
                        Write-CountProgress $Activity $done $total 'files'
                        $lastUpdate = $now
                    }
                }
            }
        }
    } finally {
        Clear-Progress $Activity
    }
    if ($expected.Count) { throw 'SDK files are missing from the extracted directory.' }
}

function Expand-SdkArchive([string] $File, [string] $Stage) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = [IO.Compression.ZipFile]::OpenRead($File)
    $paths = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    $activity = 'Extracting SDK'
    try {
        foreach ($entry in $zip.Entries) {
            $relative = $entry.FullName.TrimEnd('/')
            $kind = ($entry.ExternalAttributes -shr 16) -band 0xf000
            if (-not (Test-RelativeSdkPath $relative) -or -not $paths.Add($relative) -or $kind -notin @(0, 0x4000, 0x8000)) {
                throw "The SDK archive contains an unsafe path: $($entry.FullName)"
            }
        }
        $entries = @($zip.Entries)
        $total = $entries.Count
        $done = 0
        $lastUpdate = [DateTime]::MinValue
        foreach ($entry in $entries) {
            $relative = $entry.FullName.TrimEnd('/')
            $kind = ($entry.ExternalAttributes -shr 16) -band 0xf000
            $destination = Join-Path $Stage ($relative -replace '/', [IO.Path]::DirectorySeparatorChar)
            if ($kind -eq 0x4000 -or $entry.FullName.EndsWith('/')) {
                [IO.Directory]::CreateDirectory($destination) | Out-Null
            } else {
                [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($destination)) | Out-Null
                [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $destination, $false)
            }
            ++$done
            if ($script:progress) {
                $now = [DateTime]::UtcNow
                if (($now - $lastUpdate).TotalMilliseconds -ge 100) {
                    Write-CountProgress $activity $done $total 'entries'
                    $lastUpdate = $now
                }
            }
        }
        Write-CountProgress $activity $done $total 'entries'
    } finally {
        $zip.Dispose()
        Clear-Progress $activity
    }
    $payloads = @(Get-ChildItem -LiteralPath $Stage -Force)
    if ($payloads.Count -ne 1 -or -not $payloads[0].PSIsContainer) { throw 'The SDK archive must contain exactly one top-level directory.' }
    return $payloads[0].FullName
}

function Remove-GeneratedDirectory([string] $Directory, [string] $Parent, [string] $Prefix) {
    if (-not (Test-Path -LiteralPath $Directory -PathType Container)) { return }
    $item = Get-Item -Force -LiteralPath $Directory
    $resolved = (Resolve-Path -LiteralPath $item.FullName).Path
    if ([IO.Path]::GetDirectoryName($resolved) -ine $Parent -or
        -not [IO.Path]::GetFileName($resolved).StartsWith($Prefix, [StringComparison]::OrdinalIgnoreCase) -or
        ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Refusing to remove an unexpected SDK staging directory: $resolved"
    }
    Remove-Item -LiteralPath $resolved -Recurse -Force
}

function Add-UserPath([string] $Directory) {
    $bin = [IO.Path]::GetFullPath((Join-Path $Directory 'bin')).TrimEnd('\')
    $userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
    $entries = @($userPath -split ';' | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
    if ($entries | Where-Object { [IO.Path]::GetFullPath($_.Trim().Trim('"')).TrimEnd('\') -ieq $bin }) { return }
    $updated = (@($entries) + $bin) -join ';'
    [Environment]::SetEnvironmentVariable('Path', $updated, 'User')
    $env:Path = "$bin;$env:Path"
}

function Assert-InstallTarget([string] $Target) {
    if (Test-Path -LiteralPath $target -PathType Leaf) { throw "The SDK install path is a file: $target" }
    if (Test-Path -LiteralPath $target -PathType Container) {
        if ((Get-Item -LiteralPath $target -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) {
            throw "The SDK install directory is a reparse point: $target"
        }
        if (-not (Test-SdkDirectory $target)) { throw "The existing install directory is not a Lyra SDK: $target" }
    }
}

function Install-StagedSdk([string] $Payload, [string] $Stage, [string] $Target, [string] $Version) {
    $parent = [IO.Path]::GetDirectoryName($Target)
    $mutexHash = [Security.Cryptography.SHA256]::Create()
    try { $lockName = [BitConverter]::ToString($mutexHash.ComputeHash([Text.Encoding]::UTF8.GetBytes($Target.ToUpperInvariant()))).Replace('-', '') }
    finally { $mutexHash.Dispose() }
    $mutex = [Threading.Mutex]::new($false, "Global\LyraSdk-$lockName")
    $locked = $false

    try {
        try { $locked = $mutex.WaitOne(0) }
        catch [Threading.AbandonedMutexException] { $locked = $true }
        if (-not $locked) { throw "Another Lyra installation is using $Target." }
        Assert-InstallTarget $Target
        Write-Phase "Installing Lyra $Version to $Target..."
        foreach ($process in Get-Process -Name lyra -ErrorAction SilentlyContinue) {
            try { $runningPath = $process.Path } catch { $runningPath = $null }
            if ($runningPath -and $runningPath.StartsWith($Target + '\', [StringComparison]::OrdinalIgnoreCase)) {
                throw "Lyra is running from $Target. Close the Lyra language server or CLI and retry."
            }
        }
        if ($ExpectedVersion) { Assert-SdkVersion $Target $ExpectedVersion }

        $backup = Join-Path $parent ".lyra-backup-$([Guid]::NewGuid().ToString('N'))"
        $hadPrevious = Test-Path -LiteralPath $Target -PathType Container
        $movedPayload = $false
        if ($hadPrevious) { [IO.Directory]::Move($Target, $backup) }
        try {
            [IO.Directory]::Move($Payload, $Target)
            $movedPayload = $true
            Assert-SdkVersion $Target $Version
        } catch {
            $installError = $_
            try {
                if ($movedPayload) { [IO.Directory]::Move($Target, (Join-Path $Stage 'failed-install')) }
                if ($hadPrevious) { [IO.Directory]::Move($backup, $Target) }
            } catch {
                throw "SDK installation failed. The previous SDK remains at $backup. $($installError.Exception.Message) $($_.Exception.Message)"
            }
            throw $installError
        }
        if ($hadPrevious) {
            try {
                Assert-SdkFiles $backup 'Verifying the previous SDK'
                Remove-GeneratedDirectory $backup $parent '.lyra-backup-'
            } catch {
                Write-Phase "Warning: The previous SDK was preserved at $backup. $($_.Exception.Message)"
            }
        }
    } finally {
        if ($locked) { $mutex.ReleaseMutex() }
        $mutex.Dispose()
    }
}

if (-not $InstallDir) { $InstallDir = Find-ExistingSdk }
if (-not $InstallDir) { $InstallDir = Join-Path $env:LOCALAPPDATA 'Programs/Lyra' }
$targetPath = [IO.Path]::GetFullPath($InstallDir)
if ($targetPath -eq [IO.Path]::GetPathRoot($targetPath)) { throw "Unsafe SDK install directory: $targetPath" }
$target = $targetPath.TrimEnd('\')
$parent = [IO.Path]::GetDirectoryName($target)
New-Item -ItemType Directory -Path $parent -Force | Out-Null
$parentItem = Get-Item -LiteralPath $parent -Force
if (-not $parentItem.PSIsContainer -or ($parentItem.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
    throw 'The SDK install directory must not use a reparse-point parent.'
}
$parent = (Resolve-Path -LiteralPath $parent).Path
Write-Phase "Install directory: $target"

if ($PreparedPayload) {
    $stage = [IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($PreparedPayload))
    if ($stage -ine $PSScriptRoot -or [IO.Path]::GetDirectoryName($stage) -ine $parent -or
        -not [IO.Path]::GetFileName($stage).StartsWith('.lyra-stage-') -or -not $ResultLog -or
        [IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($ResultLog)) -ine $parent) {
        throw 'Invalid prepared update paths.'
    }
    $script:phaseLog = $ResultLog
    $status = 0
    try {
        $caller = Get-Process -Id $WaitProcessId -ErrorAction SilentlyContinue
        $binary = Join-Path $target 'bin\lyra.exe'
        if ($caller -and $caller.Path -ieq $binary -and -not $caller.WaitForExit(60000)) {
            throw 'The Lyra CLI did not exit in time to apply the update.'
        }
        Write-Phase 'Applying the prepared SDK update...'
        Install-StagedSdk $PreparedPayload $stage $target $Tag.Substring(1)
    } catch {
        $_.Exception.Message | Out-File -LiteralPath $ResultLog -Append -Encoding utf8
        $status = 1
    } finally {
        try { Remove-GeneratedDirectory $stage $parent '.lyra-stage-' }
        catch { $_.Exception.Message | Out-File -LiteralPath $ResultLog -Append -Encoding utf8 }
    }
    if ($status -eq 0) { "Installed Lyra $($Tag.Substring(1)) to $target" | Out-File -LiteralPath $ResultLog -Append -Encoding utf8 }
    else { 'SDK update failed.' | Out-File -LiteralPath $ResultLog -Append -Encoding utf8 }
    exit $status
}

$stage = Join-Path $parent ".lyra-stage-$([Guid]::NewGuid().ToString('N'))"
New-Item -ItemType Directory -Path $stage | Out-Null
$handedOff = $false
try {
    if ($ArchivePath) {
        if (-not $Tag -or $Sha256 -notmatch '^[0-9A-Fa-f]{64}$') { throw 'Local archives require both -Tag and a 64-character -Sha256 hash.' }
        $archive = [IO.Path]::GetFullPath($ArchivePath)
        Write-Phase "Using local archive: $archive"
    } else {
        if ($Sha256) { throw '-Sha256 is only used with -ArchivePath.' }
        if (-not $Tag) {
            Write-Phase 'Fetching the latest Lyra release...'
            $releaseList = Join-Path $stage 'releases.json'
            try {
                Save-HttpsFile "https://api.github.com/repos/$Repository/releases?per_page=1" $releaseList 16MB
                $release = @(Get-Content -LiteralPath $releaseList -Raw -Encoding UTF8 | ConvertFrom-Json)[0]
                if ($release -and -not $release.draft) { $Tag = $release.tag_name }
            } catch {
                Write-Phase "GitHub API query failed. $($_.Exception.Message)"
            }
            if (-not $Tag) {
                Write-Phase 'Trying the GitHub Releases feed...'
                try {
                    Save-HttpsFile "$releasesUri.atom" $releaseList 16MB 5
                    [xml] $feed = Get-Content -LiteralPath $releaseList -Raw -Encoding UTF8
                    $prefix = "$releasesUri/tag/"
                    $tagLink = $feed.feed.entry.link | Where-Object { $_.href -clike "$prefix*" } | Select-Object -First 1
                    if ($tagLink) { $Tag = $tagLink.href.Substring($prefix.Length) }
                } catch {
                    Write-Phase "GitHub Releases feed query failed. $($_.Exception.Message)"
                }
                if (-not $Tag) { throw 'Could not query GitHub releases. Use -Tag <version-tag> to install a known release directly.' }
            }
        }
    }
    if ($Tag -notmatch '^v(?<version>[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*)?)$') {
        throw "Invalid release tag: $Tag"
    }
    $Version = $Matches.version
    if (-not $ArchivePath) {
        $assetName = "lyra-$Version-windows-x64.zip"
        $baseUri = "$releasesUri/download/$Tag"
        $sums = Join-Path $stage 'SHA256SUMS'
        Write-Phase "Downloading Lyra $Version..."
        Save-HttpsFile "$baseUri/SHA256SUMS" $sums 1MB 5 -Activity 'Downloading SHA256SUMS'
        $sumLines = @(Get-Content -LiteralPath $sums | Where-Object { $_ -cmatch "^([0-9A-Fa-f]{64})\s+\*?$([Regex]::Escape($assetName))$" })
        if ($sumLines.Count -ne 1) { throw "SHA256SUMS must contain exactly one entry for $assetName." }
        $expectedHash = $sumLines[0].Substring(0, 64)
        $archive = Join-Path $stage $assetName
        Save-SdkArchive "$baseUri/$assetName" $archive $expectedHash
    } elseif (-not (Test-ArchiveHash $archive $Sha256)) {
        throw 'The SDK archive failed its SHA-256 check.'
    }
    $extracted = Join-Path $stage 'extracted'
    Write-Phase 'Extracting the SDK archive...'
    $payload = Expand-SdkArchive $archive $extracted
    Write-Phase 'Verifying the SDK file manifest...'
    Assert-SdkFiles $payload
    Write-Phase 'Checking the SDK executable version...'
    Assert-SdkVersion $payload $Version
    if ($WaitProcessId) {
        $prepared = Join-Path $stage 'payload'
        [IO.Directory]::Move($payload, $prepared)
        $worker = Join-Path $stage 'install.ps1'
        Copy-Item -LiteralPath $PSCommandPath -Destination $worker
        $log = Join-Path $parent ".lyra-update-$([Guid]::NewGuid().ToString('N')).log"
        'SDK update prepared. Waiting for the Lyra CLI to exit.' | Out-File -LiteralPath $log -Encoding utf8
        $arguments = @('-NoLogo', '-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-File', "`"$worker`"",
                       '-InstallDir', "`"$target`"", '-Tag', $Tag, '-ExpectedVersion', $ExpectedVersion, '-NoPath',
                       '-WaitProcessId', $WaitProcessId, '-PreparedPayload', "`"$prepared`"", '-ResultLog', "`"$log`"")
        $systemPowerShell = Join-Path ([Environment]::GetFolderPath('System')) 'WindowsPowerShell/v1.0/powershell.exe'
        Write-Phase 'Update verified. Waiting for the Lyra CLI to exit before applying it...'
        Start-Process -FilePath $systemPowerShell -ArgumentList $arguments -WorkingDirectory $parent -WindowStyle Hidden
        $handedOff = $true
        Write-Output "SDK update handed off. Result log: $log"
        exit 0
    }

    Install-StagedSdk $payload $stage $target $Version

    if (-not $NoPath) {
        try { Add-UserPath $target }
        catch { Write-Warning "SDK installed, but updating the user PATH failed: $_" }
    }
    Write-Output "Installed Lyra $Version to $target"
    if (-not $NoPath) { Write-Output 'Open a new terminal to use the updated PATH.' }
} finally {
    if (-not $handedOff) { Remove-GeneratedDirectory $stage $parent '.lyra-stage-' }
}
