# Pulp CLI installer for Windows
#
# Usage:
#   irm https://www.generouscorp.com/pulp/install.ps1 | iex
#
# Or with options:
#   $env:PULP_VERSION = "0.1.0"; irm https://www.generouscorp.com/pulp/install.ps1 | iex
#
# PULP_ALLOW_UNVERIFIED=1 installs a release too old to have a SHA256SUMS file.
#
# Close Pulp tools before installing. Use a local NTFS directory where
# fsutil file queryFileID can identify each staged file. If recovery stops,
# keep .pulp-install and follow the instructions before retrying.
#
# Set PULP_INSTALL_DIR to choose a directory. PULP_NO_MODIFY_PATH=1
# leaves PATH and PULP_MCP_BINARY alone. If another command takes
# precedence, use the printed PowerShell command for this installation.
#
# Scope:
#   Installs Pulp CLI artifacts only. It does not install Shipyard or the
#   GitHub CLI (`gh`); those are optional source-checkout contributor tools.

$ErrorActionPreference = "Stop"

# PowerShell 7 also runs on macOS and Linux, where it would hand pulp.exe to the
# desktop to open.
if ($env:OS -ne "Windows_NT") {
    throw "install.ps1 is for Windows. On macOS and Linux run: curl -fsSL https://www.generouscorp.com/pulp/install.sh | sh"
}

# ── Configuration ────────────────────────────────────────────────────────────

$Repo = "Generous-Corp/pulp"
$InstallDir = if ($env:PULP_INSTALL_DIR) { $env:PULP_INSTALL_DIR } else { "$env:USERPROFILE\.pulp\bin" }
$NoModifyPath = $env:PULP_NO_MODIFY_PATH -eq "1"
if ($InstallDir -match '[\p{Cc}\p{Zl}\p{Zp}]') {
    throw "Choose a PULP_INSTALL_DIR without control characters or line breaks."
}
$InstallDir = [System.IO.Path]::GetFullPath($InstallDir)
if (!$NoModifyPath -and $InstallDir.Contains(';')) {
    throw "A semicolon separates PATH entries. Choose another directory or set PULP_NO_MODIFY_PATH=1."
}
$Version = if ($env:PULP_VERSION) { $env:PULP_VERSION } else { "latest" }

# ── Platform detection ───────────────────────────────────────────────────────

$Arch = [System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture
switch ($Arch) {
    "X64"   { $Platform = "windows-x64" }
    "Arm64" { $Platform = "windows-arm64" }
    default {
        Write-Error "Unsupported architecture: $Arch"
        exit 1
    }
}

Write-Host "Installing Pulp CLI for $Platform..." -ForegroundColor Cyan

# ── Download ─────────────────────────────────────────────────────────────────

if ($Version -eq "latest") {
    Write-Host "Fetching latest release..."
    $ReleaseUrl = "https://api.github.com/repos/$Repo/releases/latest"
    try {
        $Release = Invoke-RestMethod -Uri $ReleaseUrl -Headers @{ "User-Agent" = "pulp-installer" }
        $Asset = $Release.assets | Where-Object { $_.name -like "pulp-$Platform*" } | Select-Object -First 1
        $DownloadUrl = $Asset.browser_download_url
    } catch {
        $DownloadUrl = $null
    }
} else {
    $DownloadUrl = "https://github.com/$Repo/releases/download/v$Version/pulp-$Platform.zip"
}

if (-not $DownloadUrl) {
    Write-Host ""
    Write-Host "Error: could not find release for $Platform" -ForegroundColor Red
    Write-Host ""
    Write-Host "Pre-built binaries may not be available yet."
    Write-Host "To build from source instead:"
    Write-Host "  git clone https://github.com/$Repo.git; cd pulp; powershell -ExecutionPolicy Bypass -File .\setup.ps1"
    exit 1
}

# Stops unless $Archive has the checksum that the file $Sums lists for $Name.
function Confirm-PulpArchive($Archive, $Name, $Sums) {
    $Expected = $null
    foreach ($Line in Get-Content -LiteralPath $Sums) {
        $Fields = $Line.Trim() -split '\s+', 2
        if ($Fields.Count -eq 2 -and $Fields[1].TrimStart('*') -ceq $Name) { $Expected = $Fields[0]; break }
    }
    if (-not $Expected) { throw "SHA256SUMS does not list $Name; nothing was installed." }
    $Actual = (Get-FileHash -LiteralPath $Archive -Algorithm SHA256).Hash
    if ($Actual -ne $Expected) {
        throw "The checksum of $Name is wrong; nothing was installed. Expected $Expected, got $Actual."
    }
    Write-Host "Checksum verified."
}

# ── Install ──────────────────────────────────────────────────────────────────

# Run native probes directly, with closed stdin and no shell/file associations.
# In particular, do not let a development override identify a different CLI.
function Get-PulpToolVersion($Path, $Flag) {
    $Proc = New-Object System.Diagnostics.Process
    $Info = $Proc.StartInfo
    $Info.FileName = $Path
    $Info.Arguments = $Flag
    $Info.WorkingDirectory = Split-Path -Parent $Path
    $Info.UseShellExecute = $false
    $Info.CreateNoWindow = $true
    $Info.RedirectStandardInput = $true
    $Info.RedirectStandardOutput = $true
    $Info.RedirectStandardError = $true
    $Info.EnvironmentVariables.Remove("PULP_USE_CPP")
    $Info.EnvironmentVariables.Remove("PULP_RS_CPP_BINARY")
    $Info.EnvironmentVariables.Remove("PULP_RS_CLI_VERSION")
    $Info.EnvironmentVariables.Remove("PULP_UPGRADE_INSTALL_TARBALL_DIR")
    $Info.EnvironmentVariables["PULP_UPDATE_CHECK_DISABLED"] = "1"
    $Info.EnvironmentVariables["PULP_NO_UPDATE_CHECK"] = "1"
    $Info.EnvironmentVariables["PULP_HOME"] = Join-Path (Split-Path -Parent $Info.WorkingDirectory) ".version-home"
    try {
        [void]$Proc.Start()
        $Proc.StandardInput.Close()
        $OutputTask = $Proc.StandardOutput.ReadToEndAsync()
        $ErrorTask = $Proc.StandardError.ReadToEndAsync()
        if (-not $Proc.WaitForExit(30000)) {
            $Proc.Kill()
            throw "Version check timed out"
        }
        if (!$OutputTask.Wait(1000) -or !$ErrorTask.Wait(1000)) {
            throw "Version check failed to close its output"
        }
        if ($Proc.ExitCode -ne 0) {
            $Detail = ($ErrorTask.Result -replace '\p{Cc}+', ' ').Trim()
            if (!$Detail -and $Proc.ExitCode -eq -1073741515) { $Detail = "A required DLL could not load" }
            throw "Version check failed ($($Proc.ExitCode)) $($Detail.Substring(0, [Math]::Min(768, $Detail.Length)))"
        }
        return ($OutputTask.Result -split "\r?\n")[0]
    } catch {
        throw "Cannot check $Path. No tools were replaced. $_"
    } finally {
        $Proc.Dispose()
    }
}

function Confirm-PulpReleaseSet($Folder, $Target) {
    $Number = $Target -replace '^v', ''
    if ($Number -notmatch '^[0-9]+\.[0-9]+\.[0-9]+([-+][A-Za-z0-9.+-]+)?\z') {
        throw "Invalid Pulp release tag '$Target'. No tools were replaced."
    }
    $Layout = [version]($Number -replace '[-+].*$', '')
    # Older pinned releases added the native engine, then the MCP server.
    $Entries = @(Get-ChildItem -LiteralPath $Folder -Force -Name)
    $Tools = @("pulp.exe")
    if ($Layout -ge [version]'0.78.0' -or $Entries -contains "pulp-cpp.exe") { $Tools += "pulp-cpp.exe" }
    if ($Layout -ge [version]'0.102.0' -or $Entries -contains "pulp-mcp.exe") { $Tools += "pulp-mcp.exe" }
    foreach ($Name in $Tools) {
        $Item = Get-Item -LiteralPath (Join-Path $Folder $Name) -ErrorAction SilentlyContinue
        if (!$Item -or $Item.PSIsContainer -or !$Item.Length -or
            ($Item.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "Missing or unusable $Name. No tools were replaced. Retry with a complete Pulp CLI archive."
        }
    }
    if ($Layout -ge [version]'1.310.0' -and
        (Get-PulpToolVersion (Join-Path $Folder "pulp.exe") "--version") -cne $Number) {
        throw "pulp.exe does not match release $Number. No tools were replaced."
    }
    if ($Tools -contains "pulp-cpp.exe" -and
        (Get-PulpToolVersion (Join-Path $Folder "pulp-cpp.exe") "version") -cne "Pulp SDK version: $Number") {
        throw "pulp-cpp.exe does not match release $Number. No tools were replaced."
    }
    if ($Tools -contains "pulp-mcp.exe" -and
        (Get-PulpToolVersion (Join-Path $Folder "pulp-mcp.exe") "--version") -cne "pulp-mcp $Number") {
        throw "pulp-mcp.exe does not match release $Number. No tools were replaced."
    }
}

# A fixed, exclusively created staging directory also protects the backups
# from a concurrent install or a retry after an incomplete restore.
function Remove-PulpStage($Stage) {
    $Retired = "$Stage-$([Guid]::NewGuid())"
    [IO.Directory]::Move($Stage, $Retired)
    Remove-Item -LiteralPath $Retired -Recurse -Force
}

function Sync-PulpFile($Path) {
    $stream = [IO.File]::Open($Path, 'Open', 'ReadWrite', 'ReadWrite')
    try { $stream.Flush($true) } finally { $stream.Dispose() }
}

# An identical replacement by another writer has a different file ID. Query
# the system executable directly. The label before the hex ID is localized.
function Get-PulpFileId($Path) {
    $Fsutil = Join-Path ([Environment]::SystemDirectory) 'fsutil.exe'
    $Reply = (& $Fsutil file queryFileID $Path | Out-String).Trim()
    $Id = [regex]::Match($Reply, '(?i)(?:^|\s)0x([0-9a-f]{16}(?:[0-9a-f]{16})?)\z')
    if ($LASTEXITCODE -ne 0 -or !$Id.Success) {
        throw "Cannot verify the file ID for $Path. Use a local NTFS destination that supports fsutil file queryFileID."
    }
    return $Id.Groups[1].Value
}

function Confirm-PulpFile($Step, $Path) {
    if (([IO.File]::GetAttributes($Path) -band ([IO.FileAttributes]::ReparsePoint -bor [IO.FileAttributes]::Directory)) -or
        (Get-PulpFileId $Path) -ne $Step.FileId -or
        (Get-FileHash -LiteralPath $Path -Algorithm SHA256 -ErrorAction Stop).Hash -ne $Step.SHA256) {
        throw "File changed at $Path."
    }
}

# Recheck the recorded destination before opening any file for a retry.
# A stale plan must never direct a flush outside this installation.
function Sync-PulpPayload($Steps, $Destination) {
    $Root = [IO.Path]::GetFullPath($Destination).TrimEnd('\') + '\'
    foreach ($Step in $Steps) {
        $Path = [string]$Step.Path
        if ($Step.Directory -isnot [bool] -or !$Path.StartsWith($Root, [StringComparison]::OrdinalIgnoreCase) -or
            $Path -cne [IO.Path]::GetFullPath($Path)) { throw "Invalid installation path in plan.json." }
        $Name = $Path.Substring($Root.Length)
        if (!$Name -or $Name -match '[:/]|(^|\\)\.{1,2}(\\|$)|^\.pulp-install(\\|$)') {
            throw "Unsafe installation path in plan.json."
        }
        $Part = $Root
        foreach ($Piece in $Name.Split('\')) {
            $Part = [IO.Path]::Combine($Part, $Piece)
            if ([IO.File]::GetAttributes($Part) -band [IO.FileAttributes]::ReparsePoint) {
                throw "Cannot follow a link at $Part."
            }
        }
        if ($Step.Directory) {
            if (![IO.Directory]::Exists($Path)) { throw "Missing directory $Path." }
        } else {
            Confirm-PulpFile $Step $Path
            Sync-PulpFile $Path
        }
    }
}

function Install-PulpFiles($Source, $Destination) {
    $Stage = Join-Path $Destination '.pulp-install'
    if (Test-Path -LiteralPath $Stage) {
        if (([IO.File]::GetAttributes($Stage) -band [IO.FileAttributes]::ReparsePoint) -or
            ![IO.File]::Exists("$Stage\pid") -or
            ([IO.File]::GetAttributes("$Stage\pid") -band [IO.FileAttributes]::ReparsePoint) -or
            [IO.File]::ReadAllText("$Stage\pid") -cnotmatch '^pulp-v1 ([1-9][0-9]*)\z') {
            throw "Cannot verify ownership of $Stage. Preserve it and choose another PULP_INSTALL_DIR."
        }
        $OwnerId = [int]$Matches[1]
        if (Get-Process -Id $OwnerId -ErrorAction SilentlyContinue) {
            throw "Pulp installer $OwnerId is running. Wait before retrying."
        }
        if (@('state', 'old', 'undo') | Where-Object { Test-Path -LiteralPath "$Stage\$_" }) {
            try {
                foreach ($Record in 'plan.json', 'plan.sha256', 'state') {
                    if ([IO.File]::GetAttributes("$Stage\$Record") -band [IO.FileAttributes]::ReparsePoint) { throw "Unexpected link." }
                }
                if ((Get-FileHash -LiteralPath "$Stage\plan.json" -Algorithm SHA256).Hash -cne [IO.File]::ReadAllText("$Stage\plan.sha256")) {
                    throw "The saved plan changed."
                }
                $saved = [IO.File]::ReadAllText("$Stage\plan.json") | ConvertFrom-Json
                if (!$saved -or !$saved[0].Path -or [IO.File]::ReadAllText("$Stage\state") -cne 'committed') { throw "Unverified state" }
                # The writer may have exited between replacing state and
                # flushing it. Never discard its backups on that evidence alone.
                Sync-PulpPayload $saved $Destination
                Sync-PulpFile "$Stage\state"
            } catch {
                throw "Interrupted installation. Preserve $Stage. Stop updates and inspect plan.json, old and undo. Restore backups or remove additions only if both file ID and SHA256 match. Keep changed files and any unclear plan. $_"
            }
        }
        try { New-Item -ItemType Directory -Path "$Stage\retiring" -ErrorAction Stop | Out-Null } catch {
            throw "Stale cleanup marker. Saved files remain in $Stage. Stop installers. Before retrying run [IO.Directory]::Delete('$($Stage.Replace("'", "''"))\retiring')"
        }
        if ([IO.File]::ReadAllText("$Stage\pid") -cne "pulp-v1 $OwnerId") { throw "Installer changed. Retry." }
        Remove-PulpStage $Stage
    }
    New-Item -ItemType Directory -Path $Stage -ErrorAction Stop | Out-Null
    [IO.File]::WriteAllText("$Stage\pid", "pulp-v1 $PID")
    $Plan = @()
    $Swapping = $false
    $RestoreFailed = $false
    try {
        # Inspect parents before children and install the three CLI tools in order.
        $Items = Get-ChildItem -LiteralPath $Source -Recurse -Force | Sort-Object @{
            Expression = {
                if ($_.PSIsContainer) { 0 }
                elseif ($_.Name -eq 'pulp.exe') { 2 }
                elseif ($_.Name -eq 'pulp-cpp.exe') { 3 }
                elseif ($_.Name -eq 'pulp-mcp.exe') { 4 }
                else { 1 }
            }
        }, FullName
        foreach ($Item in $Items) {
            $Name = $Item.FullName.Substring($Source.Length + 1)
            $Live = Join-Path $Destination $Name
            $New = Join-Path "$Stage\new" $Name
            $Old = Join-Path "$Stage\old" $Name
            try {
                $Previous = Get-Item -LiteralPath $Live -Force -ErrorAction Stop
            } catch [System.Management.Automation.ItemNotFoundException] {
                $Previous = $null
            }
            if ($Live -eq $Stage -or ($Item.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
                ($Previous -and (($Previous.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
                    $Previous.PSIsContainer -ne $Item.PSIsContainer))) {
                throw "Unsafe destination $Live. Move the link aside or choose another PULP_INSTALL_DIR."
            }
            if ($Item.PSIsContainer) {
                if ($Previous) { continue }
            } else {
                if ($Previous) {
                    try {
                        [IO.File]::Open($Live, 'Open', 'ReadWrite', 'ReadWrite').Dispose()
                    } catch {
                        throw "Cannot open $Live for replacement. Close any running Pulp tools and retry. $_"
                    }
                }
                [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($New))
                [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($Old))
                [IO.File]::Copy($Item.FullName, $New)
            }
            $Id = $Hash = $PriorId = $PriorHash = $null
            if (!$Item.PSIsContainer) {
                $Id = Get-PulpFileId $New
                $Hash = (Get-FileHash -LiteralPath $New -Algorithm SHA256).Hash
                if ($Previous) {
                    $PriorId = Get-PulpFileId $Live
                    $PriorHash = (Get-FileHash -LiteralPath $Live -Algorithm SHA256).Hash
                }
            }
            $Plan += [pscustomobject]@{
                Path = $Live; Staged = $New; Backup = $Old; Undo = "$Stage\undo\$Name"
                Directory = $Item.PSIsContainer; Exists = [bool]$Previous
                FileId = $Id; SHA256 = $Hash; PriorId = $PriorId; PriorSHA256 = $PriorHash
            }
        }
        ConvertTo-Json -InputObject $Plan | Set-Content -LiteralPath "$Stage\plan.json" -Encoding UTF8
        $PlanHash = (Get-FileHash -LiteralPath "$Stage\plan.json" -Algorithm SHA256).Hash
        [IO.File]::WriteAllText("$Stage\plan.sha256", $PlanHash)
        Sync-PulpFile "$Stage\plan.sha256"
        [IO.File]::WriteAllText("$Stage\state", "swapping")
        Sync-PulpFile "$Stage\plan.json"
        Sync-PulpFile "$Stage\state"
        $Swapping = $true
        foreach ($Step in $Plan) {
            try {
                if ($Step.Directory) {
                    [void][IO.Directory]::CreateDirectory($Step.Path)
                } elseif ($Step.Exists) {
                    [IO.File]::Replace($Step.Staged, $Step.Path, $Step.Backup)
                    # Another writer may have replaced it since the plan was made.
                    Confirm-PulpFile @{ FileId = $Step.PriorId; SHA256 = $Step.PriorSHA256 } $Step.Backup
                    Sync-PulpFile $Step.Backup
                } else {
                    [IO.File]::Move($Step.Staged, $Step.Path)
                }
            } catch {
                throw "Cannot replace $($Step.Path). Close any running Pulp tools and retry. $_"
            }
        }
        Sync-PulpPayload $Plan $Destination
        [IO.File]::WriteAllText("$Stage\done", "committed")
        Sync-PulpFile "$Stage\done"
        [IO.File]::Replace("$Stage\done", "$Stage\state", "$Stage\prior-state")
        Sync-PulpFile "$Stage\state"
        $Swapping = $false
    } finally {
        # PowerShell runs finally on Ctrl+C. Use the actual rename results
        # so a stop just after a move cannot skip that file during rollback.
        if ($Swapping -and [IO.File]::ReadAllText("$Stage\state") -eq "committed") {
            $RestoreFailed = $true
        } elseif ($Swapping) {
            for ($Index = $Plan.Count - 1; $Index -ge 0; $Index--) {
                $Step = $Plan[$Index]
                try {
                    # Leave directories: an empty one may belong to another writer.
                    if (!$Step.Directory -and (![IO.File]::Exists($Step.Staged) -or [IO.File]::Exists($Step.Backup))) {
                        if ([IO.File]::Exists($Step.Path)) {
                            [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($Step.Undo))
                            [IO.File]::Move($Step.Path, $Step.Undo)
                            try {
                                Confirm-PulpFile $Step $Step.Undo
                            } catch {
                                $Why = $_
                                # A handle can permit renaming but deny inspection.
                                # Move never overwrites a new owner of the live path.
                                try {
                                    [IO.File]::Move($Step.Undo, $Step.Path)
                                } catch {
                                    throw "Preserve both $($Step.Undo) and $($Step.Backup). Cannot put the file back. $_"
                                }
                                throw "Leaving the unverified file at $($Step.Path). $Why"
                            }
                        }
                        if ($Step.Exists) { [IO.File]::Move($Step.Backup, $Step.Path) }
                    }
                } catch {
                    $RestoreFailed = $true
                    [Console]::Error.WriteLine("Cannot restore $($Step.Path). $_")
                }
            }
        }
        if ($RestoreFailed) {
            [Console]::Error.WriteLine("Restore incomplete. Preserve current files and both $Stage\old and $Stage\undo.")
        } else {
            Remove-PulpStage $Stage
        }
    }
}

# Keep the order and spelling of an existing entry. Quoted directories,
# trailing separators and wildcard characters in names are literal.
function Add-PulpPathEntry([string]$SearchPath, [string]$Directory) {
    $Wanted = $Directory.Replace('/', '\').TrimEnd('\')
    foreach ($Entry in ($SearchPath -split ';')) {
        $PathName = $Entry.Trim().Trim('"').Replace('/', '\').TrimEnd('\')
        # C: refers to that drive's current directory, unlike C:\.
        if ($Entry.Trim().Trim('"') -match '^[A-Za-z]:$') { continue }
        if ([StringComparer]::Ordinal.Equals($PathName, $Wanted)) { return $SearchPath }
    }
    if (!$SearchPath) { return $Directory }
    return "$Directory;$SearchPath"
}

# The user PATH can contain variables such as %USERPROFILE%. Preserve the
# stored text and value kind. Expand only to look for an existing entry.
function Add-PulpUserPath($Key, [string]$Directory) {
    $Raw = $Key.GetValue("Path", $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
    $Kind = if ($null -eq $Raw) { [Microsoft.Win32.RegistryValueKind]::String } else { $Key.GetValueKind("Path") }
    if ($Kind -notin @('String', 'ExpandString')) {
        Write-Warning "Unexpected user PATH type. Leaving it unchanged."
        return $false
    }
    $Search = if ($Kind -eq 'ExpandString') { [Environment]::ExpandEnvironmentVariables($Raw) } else { [string]$Raw }
    if ([StringComparer]::Ordinal.Equals((Add-PulpPathEntry $Search $Directory), $Search)) { return $false }
    # A folder may be named %NAME%. This value type expands that name, now or
    # once the variable is defined.
    if ($Kind -eq 'ExpandString' -and $Directory -match '%[^%]+%') {
        Write-Warning "Windows could expand part of $Directory in the user PATH. Leaving it unchanged. Use the full command below."
        return $false
    }
    $Value = if ($Raw) { "$Directory;$Raw" } else { $Directory }
    $Key.SetValue("Path", $Value, $Kind)
    return $true
}

# A mount point, junction or link can lead to another volume, where file IDs
# start over. An unreadable component throws.
function Test-PulpPlainPath([string]$Path) {
    for ($Part = $Path; $Part; $Part = [System.IO.Path]::GetDirectoryName($Part)) {
        if ([System.IO.File]::GetAttributes($Part) -band [System.IO.FileAttributes]::ReparsePoint) { return $false }
    }
    return $true
}

# NTFS may distinguish Bin from bin. Treat an unavailable ID, a link or a
# different drive as a different selection. Never run the program to compare it.
function Test-PulpSameFile([string]$Left, [string]$Right) {
    if ([StringComparer]::Ordinal.Equals($Left, $Right)) { return $true }
    if ($Left -notmatch '^[a-z]:[\\/]' -or $Right -notmatch '^[a-z]:[\\/]' -or
        $Left.Substring(0, 2) -ne $Right.Substring(0, 2)) { return $false }
    try {
        return (Test-PulpPlainPath $Left) -and (Test-PulpPlainPath $Right) -and
            (Get-PulpFileId $Left) -eq (Get-PulpFileId $Right)
    } catch {
        return $false
    }
}

function Test-PulpManagedSelection($Selection, $Managed) {
    return (!$Selection -or ($Managed -and (Test-PulpSameFile $Selection $Managed)))
}

function Set-PulpProcessMcp($PulpMcpExe, $ManagedMcp) {
    if (Test-PulpManagedSelection $env:PULP_MCP_BINARY $ManagedMcp) {
        $env:PULP_MCP_BINARY = $PulpMcpExe
    }
}

function ConvertTo-PulpLiteral([string]$Text) {
    # Use the parser's rules for straight and typographic apostrophes.
    return "'" + [System.Management.Automation.Language.CodeGeneration]::EscapeSingleQuotedStringContent($Text) + "'"
}

$TmpDir = Join-Path ([System.IO.Path]::GetTempPath()) "pulp-install-$(Get-Random)"
New-Item -ItemType Directory -Path $TmpDir -Force | Out-Null

try {
    $ZipPath = Join-Path $TmpDir "pulp.zip"
    Write-Host "Downloading $DownloadUrl..."
    # The progress bar of Windows PowerShell 5 makes a large download many times
    # slower. The block keeps the setting out of the caller's session.
    & {
        $ProgressPreference = "SilentlyContinue"
        Invoke-WebRequest -Uri $DownloadUrl -OutFile $ZipPath -UseBasicParsing
    }
    $SumsPath = Join-Path $TmpDir "SHA256SUMS"
    $HasSums = $true
    try {
        Invoke-WebRequest -Uri ($DownloadUrl -replace '[^/]+$', 'SHA256SUMS') -OutFile $SumsPath -UseBasicParsing
    } catch {
        if (-not $_.Exception.Response -or [int]$_.Exception.Response.StatusCode -ne 404) {
            throw "Could not download SHA256SUMS; nothing was installed. $_"
        }
        $HasSums = $false
    }
    if ($HasSums) {
        Confirm-PulpArchive $ZipPath ($DownloadUrl -split '/')[-1] $SumsPath
    } elseif ($env:PULP_ALLOW_UNVERIFIED -eq "1") {
        Write-Host "Warning: this release has no SHA256SUMS file; installing it without a check." -ForegroundColor Yellow
    } else {
        throw "This release has no SHA256SUMS file, so its download cannot be checked. Install a newer release, or set PULP_ALLOW_UNVERIFIED=1 to install it anyway."
    }

    $ExpectedRelease = if ($Version -eq "latest") { $Release.tag_name } else { $Version }
    $VerifyDir = Join-Path $TmpDir "verify"
    Expand-Archive -LiteralPath $ZipPath -DestinationPath $VerifyDir
    Confirm-PulpReleaseSet $VerifyDir $ExpectedRelease

    # Create install directory
    New-Item -ItemType Directory -Path $InstallDir -Force | Out-Null

    Write-Host "Extracting to $InstallDir..."
    Install-PulpFiles $VerifyDir $InstallDir

    # Avoid launching the installed binary with developer overrides or open stdin.
    $PulpExe = Join-Path $InstallDir "pulp.exe"
    Write-Host "Installed Pulp release $ExpectedRelease at $PulpExe." -ForegroundColor Green

    $PulpMcpExe = Join-Path $InstallDir "pulp-mcp.exe"
    $HasServer = (Test-Path -LiteralPath (Join-Path $VerifyDir "pulp-mcp.exe") -PathType Leaf) -and
        (Test-Path -LiteralPath $PulpMcpExe -PathType Leaf)
    if ($HasServer -and (-not $NoModifyPath)) {
        $PulpRegistryKey = [Microsoft.Win32.Registry]::CurrentUser.CreateSubKey("Software\Pulp")
        try {
            $CurrentUserMcp = [Environment]::GetEnvironmentVariable("PULP_MCP_BINARY", "User")
            $ManagedMcp = $PulpRegistryKey.GetValue(
                "ManagedPulpMcpBinary",
                $null,
                [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
            $ShouldManageMcp = Test-PulpManagedSelection $CurrentUserMcp $ManagedMcp
            if ($ShouldManageMcp) {
                [Environment]::SetEnvironmentVariable("PULP_MCP_BINARY", $PulpMcpExe, "User")
                $PulpRegistryKey.SetValue(
                    "ManagedPulpMcpBinary",
                    $PulpMcpExe,
                    [Microsoft.Win32.RegistryValueKind]::String)
                Set-PulpProcessMcp $PulpMcpExe $ManagedMcp
                Write-Host "Configured the user PULP_MCP_BINARY setting." -ForegroundColor Green
            } else {
                Write-Host "Preserved user-managed PULP_MCP_BINARY=$CurrentUserMcp"
            }
        } finally {
            $PulpRegistryKey.Dispose()
        }
    } elseif ($HasServer -and !$env:PULP_MCP_BINARY) {
        Write-Host "To select this server in this shell before starting the client, run"
        Write-Host ('  $env:PULP_MCP_BINARY = ' + (ConvertTo-PulpLiteral $PulpMcpExe))
    }
} finally {
    Remove-Item -Recurse -Force $TmpDir -ErrorAction SilentlyContinue
}

# ── PATH ─────────────────────────────────────────────────────────────────────

if (-not $NoModifyPath) {
    $EnvironmentKey = [Microsoft.Win32.Registry]::CurrentUser.CreateSubKey("Environment")
    try {
        if (Add-PulpUserPath $EnvironmentKey $InstallDir) {
            Write-Host "Added $InstallDir to user PATH" -ForegroundColor Green
            Write-Host "If other terminals still see the previous PATH, sign out and back in."
        }
    } finally {
        $EnvironmentKey.Dispose()
    }
    $env:PATH = Add-PulpPathEntry $env:PATH $InstallDir
} else {
    Write-Host "Skipped user environment changes (PULP_NO_MODIFY_PATH=1)"
}

# Resolve bare pulp in this shell only. A PATH winner, alias or function
# is not part of the checked release. Never run it to obtain a version.
$PulpCommand = "& " + (ConvertTo-PulpLiteral $PulpExe)
$Bare = & {
    $PSModuleAutoLoadingPreference = 'None'
    Get-Command -Name pulp -ErrorAction SilentlyContinue
}
if (!$Bare) {
    Write-Host "This shell cannot resolve pulp."
} elseif ($Bare.CommandType -in @('Application', 'ExternalScript')) {
    if ($Bare.CommandType -eq 'ExternalScript' -or !(Test-PulpSameFile $Bare.Path $PulpExe)) {
        $Selected = $Bare.Path -replace '[\p{Cc}\p{Zl}\p{Zp}]', ' '
        Write-Host "Warning: PATH selects $Selected ($($Bare.CommandType), version unknown)." -ForegroundColor Yellow
    }
} else {
    Write-Host "Warning: bare pulp resolves to a PowerShell $($Bare.CommandType)." -ForegroundColor Yellow
}
Write-Host "Run: $PulpCommand --help"
if ($HasServer -and $env:PULP_MCP_BINARY -and !(Test-PulpSameFile $env:PULP_MCP_BINARY $PulpMcpExe)) {
    $Selected = $env:PULP_MCP_BINARY -replace '[\p{Cc}\p{Zl}\p{Zp}]', ' '
    Write-Host "PULP_MCP_BINARY selects $Selected. Installed server: $PulpMcpExe. Check the client before restarting MCP."
}

# ── Done ─────────────────────────────────────────────────────────────────────

Write-Host ""
Write-Host "Pulp CLI installed successfully!" -ForegroundColor Green
Write-Host "This installed Pulp only; it did not install Shipyard or GitHub CLI (gh)."
Write-Host "This installer leaves SDKs alone. Check them with the command below."
Write-Host ""
Write-Host "Get started:"
Write-Host "  $PulpCommand create MyPlugin   # create your first plugin"
Write-Host "  $PulpCommand doctor            # check your environment"
Write-Host "  $PulpCommand sdk status        # see installed SDK versions"
Write-Host ""
Write-Host "Or clone the framework:"
Write-Host "  git clone https://github.com/$Repo.git"
Write-Host "  cd pulp; powershell -ExecutionPolicy Bypass -File .\setup.ps1"
Write-Host "  See docs/guides/local-ci.md for optional source-checkout PR/CI tooling"
Write-Host ""
if (!$NoModifyPath) {
    Write-Host "In a new terminal, check which command runs with Get-Command pulp -All."
}
