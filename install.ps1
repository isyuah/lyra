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
    [switch] $Help
)

$ErrorActionPreference = 'Stop'
if ($ExpectedVersion) { [Console]::OutputEncoding = [Text.UTF8Encoding]::new($false) }
if ($PSVersionTable.PSEdition -eq 'Desktop') { $env:PSModulePath = Join-Path $PSHOME 'Modules' }

if ($Help) {
    Write-Output 'Usage: install.ps1 [-InstallDir <directory>] [-Tag vX.Y.Z]'
    Write-Output '       install.ps1 -InstallDir <directory> -Tag vX.Y.Z -ArchivePath <zip> -Sha256 <hash> [-NoPath]'
    exit 0
}

if (-not [Environment]::Is64BitOperatingSystem) { throw 'The Lyra SDK installer requires 64-bit Windows.' }
if ($Repository -notmatch '^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$') { throw "Invalid GitHub repository: $Repository" }
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

function Save-HttpsFile([uri] $Uri, [string] $Destination, [long] $MaxBytes, [int] $Redirects = 0) {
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
                $source = $response.GetResponseStream()
                try {
                    $output = [IO.File]::Create($Destination)
                    try {
                        $buffer = [byte[]]::new(65536)
                        while (($read = $source.Read($buffer, 0, $buffer.Length)) -gt 0) {
                            if ($output.Length + $read -gt $MaxBytes) { throw 'SDK download exceeds its size limit.' }
                            $output.Write($buffer, 0, $read)
                        }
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

function Assert-SdkFiles([string] $Directory) {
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
    $directories = [Collections.Generic.Stack[string]]::new()
    $directories.Push($Directory)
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
        }
    }
    if ($expected.Count) { throw 'SDK files are missing from the extracted directory.' }
}

function Expand-SdkArchive([string] $File, [string] $Stage) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = [IO.Compression.ZipFile]::OpenRead($File)
    $paths = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    try {
        foreach ($entry in $zip.Entries) {
            $relative = $entry.FullName.TrimEnd('/')
            $kind = ($entry.ExternalAttributes -shr 16) -band 0xf000
            if (-not (Test-RelativeSdkPath $relative) -or -not $paths.Add($relative) -or $kind -notin @(0, 0x4000, 0x8000)) {
                throw "The SDK archive contains an unsafe path: $($entry.FullName)"
            }
        }
    } finally { $zip.Dispose() }
    [IO.Compression.ZipFile]::ExtractToDirectory($File, $Stage)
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
                Assert-SdkFiles $backup
                Remove-GeneratedDirectory $backup $parent '.lyra-backup-'
            } catch {
                Write-Warning "The previous SDK was preserved at $backup. $($_.Exception.Message)"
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

if ($PreparedPayload) {
    $stage = [IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($PreparedPayload))
    if ($stage -ine $PSScriptRoot -or [IO.Path]::GetDirectoryName($stage) -ine $parent -or
        -not [IO.Path]::GetFileName($stage).StartsWith('.lyra-stage-') -or -not $ResultLog -or
        [IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($ResultLog)) -ine $parent) {
        throw 'Invalid prepared update paths.'
    }
    $status = 0
    try {
        $caller = Get-Process -Id $WaitProcessId -ErrorAction SilentlyContinue
        $binary = Join-Path $target 'bin\lyra.exe'
        if ($caller -and $caller.Path -ieq $binary -and -not $caller.WaitForExit(60000)) {
            throw 'The Lyra CLI did not exit in time to apply the update.'
        }
        Install-StagedSdk $PreparedPayload $stage $target $Tag.Substring(1) 3>&1 | Out-File -LiteralPath $ResultLog -Append -Encoding utf8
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
        $expectedHash = $Sha256
    } else {
        if ($Sha256) { throw '-Sha256 is only used with -ArchivePath.' }
        if (-not $Tag) {
            $releaseList = Join-Path $stage 'releases.json'
            Save-HttpsFile "https://api.github.com/repos/$Repository/releases?per_page=1" $releaseList 16MB
            $release = @(Get-Content -LiteralPath $releaseList -Raw -Encoding UTF8 | ConvertFrom-Json)[0]
            if (-not $release -or $release.draft) { throw 'No published Lyra release was found.' }
            $Tag = $release.tag_name
        }
    }
    if ($Tag -notmatch '^v(?<version>[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*)?)$') {
        throw "Invalid release tag: $Tag"
    }
    $Version = $Matches.version
    if (-not $ArchivePath) {
        $assetName = "lyra-$Version-windows-x64.zip"
        $baseUri = "https://github.com/$Repository/releases/download/$Tag"
        $sums = Join-Path $stage 'SHA256SUMS'
        Save-HttpsFile "$baseUri/SHA256SUMS" $sums 1MB 5
        $sumLines = @(Get-Content -LiteralPath $sums | Where-Object { $_ -cmatch "^([0-9A-Fa-f]{64})\s+\*?$([Regex]::Escape($assetName))$" })
        if ($sumLines.Count -ne 1) { throw "SHA256SUMS must contain exactly one entry for $assetName." }
        $expectedHash = $sumLines[0].Substring(0, 64)
        $archive = Join-Path $stage $assetName
        Save-HttpsFile "$baseUri/$assetName" $archive 1GB 5
    }
    if ((Get-FileHash -Algorithm SHA256 -LiteralPath $archive).Hash -ine $expectedHash) {
        throw 'The SDK archive failed its SHA-256 check.'
    }
    $extracted = Join-Path $stage 'extracted'
    $payload = Expand-SdkArchive $archive $extracted
    Assert-SdkFiles $payload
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
