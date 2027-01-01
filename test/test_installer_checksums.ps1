# install.ps1 installs a download only when it has the checksum its release
# lists. A local web server stands in for the release, so the installer sees
# real 404 and 503 answers. Runs in the PowerShell that starts it.
#
# Windows only: elsewhere PowerShell hands pulp.exe to the desktop to open.
$ErrorActionPreference = 'Stop'
if ($env:OS -ne 'Windows_NT') { Write-Host 'This test runs on Windows only.'; exit 1 }

$root = Split-Path -Parent $PSScriptRoot
$work = Join-Path ([IO.Path]::GetTempPath()) "pulp-installer-test-$PID"
New-Item -ItemType Directory $work | Out-Null
$shell = (Get-Process -Id $PID).Path

# The oldest pin predates the launcher's version flag.
New-Item -ItemType Directory "$work\payload" | Out-Null
Copy-Item "$env:SystemRoot\System32\where.exe" "$work\payload\pulp.exe"
Compress-Archive "$work\payload\pulp.exe" "$work\archive.zip"
$right = (Get-FileHash "$work\archive.zip" -Algorithm SHA256).Hash.ToLower()
$wrong = '0' * 64
$name = "pulp-windows-$([Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString().ToLower()).zip"

$probe = New-Object Net.Sockets.TcpListener ([Net.IPAddress]::Loopback, 0)
$probe.Start(); $port = $probe.LocalEndpoint.Port; $probe.Stop()
$server = Start-Job -ArgumentList $port, $work {
    param($port, $work)
    $listener = New-Object Net.HttpListener
    $listener.Prefixes.Add("http://localhost:$port/")
    $listener.Start()
    while ($true) {
        $context = $listener.GetContext()
        $file = "$work\archive.zip"
        if ($context.Request.Url.AbsolutePath -like '*/SHA256SUMS') {
            $file = "$work\sums"
            $context.Response.StatusCode = [int](Get-Content "$work\status")
        }
        if ($context.Response.StatusCode -eq 200) {
            $bytes = [IO.File]::ReadAllBytes($file)
            $context.Response.OutputStream.Write($bytes, 0, $bytes.Length)
        }
        $context.Response.Close()
    }
}
Set-Content "$work\run.ps1" @'
$env:TEMP = $env:TMP = $PSScriptRoot
function Invoke-WebRequest($Uri, $OutFile, [switch]$UseBasicParsing) {
    $port = if ($env:TEST_NO_SERVER -and $Uri -like '*/SHA256SUMS') { 1 } else { $env:TEST_PORT }
    $Uri = $Uri -replace '^https://github\.com', "http://localhost:$port"
    Microsoft.PowerShell.Utility\Invoke-WebRequest -Uri $Uri -OutFile $OutFile -UseBasicParsing
}
Get-Content -Raw $env:TEST_INSTALLER | Invoke-Expression
'@

$script:failures = 0
$script:number = 0
function Test-Install($What, $Status, $Sums, $Allow, $Installs, $Message, $Existing = $false,
                      $Locked = '', $MissingLauncher = $false, $Running = $false) {
    $script:number++
    $target = "$work\install$script:number"
    $tools = 'pulp.exe', 'pulp-cpp.exe', 'pulp-mcp.exe'
    $before = @{}
    $attributes = @{}
    $lock = $null
    $child = $null
    if ($Existing) {
        New-Item -ItemType Directory -Path $target | Out-Null
        foreach ($tool in $tools) {
            $path = Join-Path $target $tool
            if ($MissingLauncher -and $tool -eq 'pulp.exe') { continue }
            if ($Running -and $tool -eq 'pulp-mcp.exe') {
                Copy-Item -LiteralPath "$work\payload\$tool" -Destination $path
            } else {
                Set-Content -LiteralPath $path -Value "previous $tool" -Encoding Ascii
            }
            $before[$tool] = (Get-FileHash -LiteralPath $path).Hash
            $attributes[$tool] = [IO.File]::GetAttributes($path)
        }
    }
    Set-Content "$work\status" $Status
    Set-Content "$work\sums" $Sums
    $env:PULP_ALLOW_UNVERIFIED = $Allow
    $env:PULP_INSTALL_DIR = $target
    $env:TEST_NO_SERVER = if ($Status -eq 0) { '1' } else { '' }
    try {
        if ($Locked) {
            # Permit inspection but deny delete sharing during the real replacement.
            $lock = [IO.File]::Open("$target\$Locked", 'Open', 'Read', 'ReadWrite')
        }
        if ($Running) {
            $child = Start-Process -FilePath "$target\pulp-mcp.exe" -ArgumentList '--held' -PassThru -NoNewWindow
        }
        $ErrorActionPreference = 'Continue'
        $said = & $shell -NoProfile -ExecutionPolicy Bypass -File "$work\run.ps1" 2>&1 | Out-String
        $code = $LASTEXITCODE
        $ErrorActionPreference = 'Stop'
        if ($child -and $child.HasExited) { throw 'The running tool fixture exited too soon.' }
    } finally {
        if ($lock) { $lock.Dispose() }
        if ($child) {
            if (!$child.HasExited) { $child.Kill(); $child.WaitForExit() }
            $child.Dispose()
        }
    }
    $changed = @()
    if (Test-Path -LiteralPath "$target\.pulp-install") { $changed += 'staging files' }
    foreach ($tool in $tools) {
        $path = Join-Path $target $tool
        $present = Test-Path -LiteralPath $path -PathType Leaf
        if ($before.ContainsKey($tool)) {
            if (!$Installs -and $present -and [IO.File]::GetAttributes($path) -ne $attributes[$tool]) {
                $changed += "$tool attributes"
            }
            $expected = if ($Installs) { (Get-FileHash -LiteralPath "$work\payload\$tool").Hash } else { $before[$tool] }
            if (!$present -or (Get-FileHash -LiteralPath $path).Hash -ne $expected) { $changed += $tool }
        } elseif (!$Installs -and $present) {
            $changed += $tool
        } elseif ($Installs -and $env:PULP_VERSION -eq '1.310.0') {
            if (!$present -or (Get-FileHash -LiteralPath $path).Hash -ne (Get-FileHash -LiteralPath "$work\payload\$tool").Hash) { $changed += $tool }
        } elseif ($Installs -and $tool -eq 'pulp.exe' -and !$present) {
            $changed += $tool
        }
    }
    # The console wraps long messages.
    if (($code -eq 0) -eq $Installs -and $changed.Count -eq 0 -and ($said -replace '\s+', ' ') -match $Message) {
        Write-Host "  PASS  $What"
    } else {
        Write-Host "  FAIL  ${What}: exit=$code, unexpected files=$changed, wanted success=$Installs and '$Message'`n$said"
        $script:failures++
    }
}
try {
    $env:TEST_PORT = $port
    $env:TEST_INSTALLER = "$root\tools\install\install.ps1"
    $env:PULP_VERSION = '0.0.0-test'
    Remove-Item Env:PULP_TEST_OLD, Env:PULP_TEST_FAIL -ErrorAction SilentlyContinue
    $env:PULP_NO_MODIFY_PATH = '1'
    Test-Install 'right checksum' 200 "$right  $name" 0 $true 'Checksum verified'
    Test-Install 'wrong checksum' 200 "$wrong  $name" 0 $false 'is wrong'
    Test-Install 'wrong checksum with the option for old releases' 200 "$wrong  $name" 1 $false 'is wrong'
    Test-Install 'no entry for the archive' 200 "$right  other-$name" 0 $false 'does not list'
    Test-Install 'no checksum file' 404 '' 0 $false 'no SHA256SUMS file'
    Test-Install 'no checksum file, allowed' 404 '' 1 $true 'without a check'
    Test-Install 'checksum file cannot be fetched' 503 '' 1 $false 'ould not download SHA256SUMS'
    Test-Install 'no connection' 0 '' 1 $false 'ould not download SHA256SUMS'

    # A valid checksum alone cannot detect a wrong or absent sibling.
    $env:PULP_VERSION = '1.310.0'
    Test-Install 'incomplete current release' 200 "$right  $name" 0 $false 'pulp-cpp.exe'
    $cs = Join-Path $work 'fixture.cs'
    Set-Content -LiteralPath $cs -Value @'
class Fixture {
    static int Main(string[] args) {
        string name = System.IO.Path.GetFileNameWithoutExtension(System.Environment.GetCommandLineArgs()[0]);
        if (args.Length == 1 && args[0] == "--held") { System.Threading.Thread.Sleep(90000); return 0; }
        if (args.Length != 1 || args[0] != (name == "pulp-cpp" ? "version" : "--version")) return 2;
        string prefix = name == "pulp-cpp" ? "Pulp SDK version: " : name == "pulp-mcp" ? "pulp-mcp " : "";
        System.Console.WriteLine(prefix + (name == System.Environment.GetEnvironmentVariable("PULP_TEST_OLD") ? "1.309.0" : System.Environment.GetEnvironmentVariable("PULP_VERSION")));
        if (name == System.Environment.GetEnvironmentVariable("PULP_TEST_FAIL")) {
            System.Console.Error.WriteLine("cannot load fixture.dll");
            return 3;
        }
        return 0;
    }
}
'@
    $csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
    & $csc /nologo /target:exe "/out:$work\payload\pulp.exe" $cs
    if ($LASTEXITCODE -ne 0) { throw "Could not compile the release fixture." }
    Compress-Archive "$work\payload\pulp.exe" "$work\archive.zip" -Force
    $right = (Get-FileHash "$work\archive.zip" -Algorithm SHA256).Hash.ToLower()
    $env:PULP_VERSION = '0.77.0'
    Test-Install 'single tool pin' 200 "$right  $name" 0 $true 'Pulp CLI installed successfully'
    $env:PULP_VERSION = '0.78.0'
    Test-Install 'missing engine' 200 "$right  $name" 0 $false 'pulp-cpp.exe'
    Copy-Item "$work\payload\pulp.exe" "$work\payload\pulp-cpp.exe"
    Compress-Archive "$work\payload\*.exe" "$work\archive.zip" -Force
    $right = (Get-FileHash "$work\archive.zip" -Algorithm SHA256).Hash.ToLower()
    foreach ($pin in '0.78.0', '0.101.0') {
        $env:PULP_VERSION = $pin
        Test-Install "two tools $pin" 200 "$right  $name" 0 $true 'Pulp CLI installed successfully'
        $env:PULP_TEST_OLD = 'pulp-cpp'
        Test-Install "mixed tools $pin" 200 "$right  $name" 0 $false 'pulp-cpp.exe does not match'
        Remove-Item Env:PULP_TEST_OLD
    }
    $env:PULP_VERSION = '0.102.0'
    Test-Install 'missing server' 200 "$right  $name" 0 $false 'pulp-mcp.exe'
    Test-Install 'missing server keeps installed tools' 200 "$right  $name" 0 $false 'pulp-mcp.exe' $true
    $env:PULP_VERSION = '1.310.0'
    Copy-Item "$work\payload\pulp.exe" "$work\payload\pulp-mcp.exe"
    Compress-Archive "$work\payload\*.exe" "$work\archive.zip" -Force
    $right = (Get-FileHash "$work\archive.zip" -Algorithm SHA256).Hash.ToLower()
    foreach ($pin in '0.77.0', '0.101.0') {
        $env:PULP_VERSION = $pin
        Test-Install "matching extra tools $pin" 200 "$right  $name" 0 $true 'Pulp CLI installed successfully'
        $env:PULP_TEST_OLD = 'pulp-mcp'
        Test-Install "stale extra server $pin" 200 "$right  $name" 0 $false 'pulp-mcp.exe does not match'
        Remove-Item Env:PULP_TEST_OLD
    }
    $env:PULP_VERSION = '1.310.0'
    Test-Install 'complete release' 200 "$right  $name" 0 $true 'Pulp CLI installed successfully'
    Test-Install 'complete upgrade replaces all tools' 200 "$right  $name" 0 $true 'Pulp CLI installed successfully' $true
    foreach ($lockName in 'pulp-cpp.exe', 'pulp-mcp.exe') {
        Test-Install "locked $lockName restores tools" 200 "$right  $name" 0 $false 'Cannot replace' $true $lockName
    }
    Test-Install 'locked final tool removes new launcher' 200 "$right  $name" 0 $false 'Cannot replace' $true 'pulp-mcp.exe' $true
    Test-Install 'running server keeps tools' 200 "$right  $name" 0 $false 'Close any running' $true -Running $true
    # Interrupt only a child shell running a private copy of the installer.
    $original = $env:TEST_INSTALLER
    $body = Get-Content -Raw -LiteralPath $original
    $env:PULP_INSTALL_DIR = "$work\retry"
    $stage = "$env:PULP_INSTALL_DIR\.pulp-install"
    New-Item -ItemType Directory -Path $stage -Force | Out-Null
    foreach ($owner in 'unknown', "pulp-v1 $PID", 'pulp-v1 99999999') {
        [IO.File]::WriteAllText("$stage\pid", $owner)
        $ErrorActionPreference = 'Continue'
        $retry = & $shell -NoProfile -ExecutionPolicy Bypass -File "$work\run.ps1" 2>&1 | Out-String
        $code = $LASTEXITCODE
        $ErrorActionPreference = 'Stop'
        if ($owner -eq 'pulp-v1 99999999') {
            if ($code -or (Test-Path -LiteralPath $stage)) { throw "Pre-swap retry failed. $retry" }
        } elseif (!$code -or !(Test-Path -LiteralPath $stage)) {
            throw "Unsafe retry with $owner. $retry"
        }
    }
    foreach ($case in 'foreign', 'race', 'swapping', 'committed', 'nostate', 'orphan') {
        $dir = "$work\$case"
        $stage = "$dir\.pulp-install"
        New-Item -ItemType Directory -Path $dir | Out-Null
        [IO.File]::WriteAllText("$dir\pulp-cpp.exe", 'old')
        $env:PULP_INSTALL_DIR = $dir
        $point = '[IO.File]::Replace($Step.Staged, $Step.Path, $Step.Backup)'
        $fault = '[Diagnostics.Process]::GetCurrentProcess().Kill()'
        if ($case -in 'committed', 'orphan') { $point = '[IO.File]::Replace("$Stage\done", "$Stage\state", "$Stage\prior-state")' }
        if ($case -eq 'foreign') {
            $fault = '[IO.File]::WriteAllText("$Destination\pulp.exe","other"); [IO.File]::WriteAllText($Step.Path,"other"); throw "stop"'
        }
        $variant = $body
        if ($case -eq 'race') {
            $fault = 'throw "stop"'
            $undo = '[IO.File]::Move($Step.Path, $Step.Undo)'
            $variant = $body.Replace($undo, $undo + '; [IO.File]::WriteAllText($Step.Path,"other")')
        }
        if (!$body.Contains($point)) { throw "Missing fault site for $case" }
        $env:TEST_INSTALLER = "$dir\fault.ps1"
        Set-Content -LiteralPath $env:TEST_INSTALLER -Value ($variant.Replace($point, "$point; $fault")) -Encoding UTF8
        $ErrorActionPreference = 'Continue'
        $output = & $shell -NoProfile -ExecutionPolicy Bypass -File "$work\run.ps1" 2>&1 | Out-String
        $code = $LASTEXITCODE
        $ErrorActionPreference = 'Stop'
        $env:TEST_INSTALLER = $original
        $plan = Get-Content -Raw -LiteralPath "$stage\plan.json" | ConvertFrom-Json
        if (!$code -or $plan.Count -ne 3 -or $plan[0].Exists -or !$plan[1].Exists -or
            [IO.File]::ReadAllText("$stage\old\pulp-cpp.exe") -ne 'old') { throw "Lost $case plan. $output" }
        if ($case -eq 'nostate') { [IO.File]::Delete("$stage\state") }
        if ($case -eq 'orphan') { [void][IO.Directory]::CreateDirectory("$stage\retiring") }
        if ($case -in 'foreign', 'race') {
            foreach ($tool in 'pulp.exe', 'pulp-cpp.exe') {
                if ([IO.File]::ReadAllText("$dir\$tool") -ne 'other') { throw "Changed foreign $tool" }
            }
        }
        $ErrorActionPreference = 'Continue'
        $retry = & $shell -NoProfile -ExecutionPolicy Bypass -File "$work\run.ps1" 2>&1 | Out-String
        $code = $LASTEXITCODE
        $ErrorActionPreference = 'Stop'
        if ($case -eq 'committed') {
            if ($code -or (Test-Path -LiteralPath $stage)) { throw "Retry failed. $retry" }
        } elseif ($case -in 'nostate', 'orphan') {
            $hint = if ($case -eq 'orphan') { 'retiring' } else { 'plan.json' }
            if (!$code -or $retry -notmatch $hint -or [IO.File]::ReadAllText("$stage\old\pulp-cpp.exe") -ne 'old') { throw "Unsafe $case. $retry" }
        } elseif (!$code -or $retry -notmatch 'plan.json' -or [IO.File]::ReadAllText("$stage\state") -ne 'swapping') {
            throw "Unsafe $case retry. $retry"
        }
        Write-Host "  PASS  $case recovery"
    }
    foreach ($tool in 'pulp', 'pulp-cpp', 'pulp-mcp') {
        $env:PULP_TEST_OLD = $tool
        Test-Install "wrong $tool release" 200 "$right  $name" 0 $false "$tool.exe does not match"
        Test-Install "wrong $tool keeps installed tools" 200 "$right  $name" 0 $false "$tool.exe does not match" $true
        Remove-Item Env:PULP_TEST_OLD
        $env:PULP_TEST_FAIL = $tool
        Test-Install "failed $tool version keeps installed tools" 200 "$right  $name" 0 $false 'cannot load fixture.dll' $true
        Remove-Item Env:PULP_TEST_FAIL
    }
} finally {
    Remove-Job $server -Force
    Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host "PowerShell $($PSVersionTable.PSVersion): $script:failures failed"
# Without this the last refused install would be this script's exit code.
exit [int]($script:failures -gt 0)
