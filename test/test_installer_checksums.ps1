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

# Any program will do: the installer only asks it for a version.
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
function Invoke-WebRequest($Uri, $OutFile, [switch]$UseBasicParsing) {
    $port = if ($env:TEST_NO_SERVER -and $Uri -like '*/SHA256SUMS') { 1 } else { $env:TEST_PORT }
    $Uri = $Uri -replace '^https://github\.com', "http://localhost:$port"
    Microsoft.PowerShell.Utility\Invoke-WebRequest -Uri $Uri -OutFile $OutFile -UseBasicParsing
}
Get-Content -Raw $env:TEST_INSTALLER | Invoke-Expression
'@

$script:failures = 0
$script:number = 0
function Test-Install($What, $Status, $Sums, $Allow, $Installs, $Message) {
    $script:number++
    $target = "$work\install$script:number"
    Set-Content "$work\status" $Status
    Set-Content "$work\sums" $Sums
    $env:PULP_ALLOW_UNVERIFIED = $Allow
    $env:PULP_INSTALL_DIR = $target
    $env:TEST_NO_SERVER = if ($Status -eq 0) { '1' } else { '' }
    $ErrorActionPreference = 'Continue'
    $said = & $shell -NoProfile -ExecutionPolicy Bypass -File "$work\run.ps1" 2>&1 | Out-String
    $installed = Test-Path "$target\pulp.exe"
    # The console wraps long messages.
    if ($installed -eq $Installs -and ($said -replace '\s+', ' ') -match $Message) {
        Write-Host "  PASS  $What"
    } else {
        Write-Host "  FAIL  ${What}: installed=$installed, wanted $Installs and '$Message'`n$said"
        $script:failures++
    }
}
try {
    $env:TEST_PORT = $port
    $env:TEST_INSTALLER = "$root\tools\install\install.ps1"
    $env:PULP_VERSION = '0.0.0-test'
    $env:PULP_NO_MODIFY_PATH = '1'
    Test-Install 'right checksum' 200 "$right  $name" 0 $true 'Checksum verified'
    Test-Install 'wrong checksum' 200 "$wrong  $name" 0 $false 'is wrong'
    Test-Install 'wrong checksum with the option for old releases' 200 "$wrong  $name" 1 $false 'is wrong'
    Test-Install 'no entry for the archive' 200 "$right  other-$name" 0 $false 'does not list'
    Test-Install 'no checksum file' 404 '' 0 $false 'no SHA256SUMS file'
    Test-Install 'no checksum file, allowed' 404 '' 1 $true 'without a check'
    Test-Install 'checksum file cannot be fetched' 503 '' 1 $false 'ould not download SHA256SUMS'
    Test-Install 'no connection' 0 '' 1 $false 'ould not download SHA256SUMS'
} finally {
    Remove-Job $server -Force
    Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host "PowerShell $($PSVersionTable.PSVersion): $script:failures failed"
# Without this the last refused install would be this script's exit code.
exit [int]($script:failures -gt 0)
