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
    if ($env:PULP_NO_MODIFY_PATH -ne '1') { throw 'Test refused to install with user environment changes enabled.' }
    $port = if ($env:TEST_NO_SERVER -and $Uri -like '*/SHA256SUMS') { 1 } else { $env:TEST_PORT }
    $Uri = $Uri -replace '^https://github\.com', "http://localhost:$port"
    Microsoft.PowerShell.Utility\Invoke-WebRequest -Uri $Uri -OutFile $OutFile -UseBasicParsing
}
$OriginalPath = $env:PATH
$OriginalServer = $env:PULP_MCP_BINARY
function Invoke-PulpShadow {
    [IO.File]::WriteAllText("$PSScriptRoot\unexpected", 'called shadow')
    throw 'Unexpected shadow invocation'
}
if ($env:TEST_PULP_KIND -eq 'Function') { function pulp { Invoke-PulpShadow } }
if ($env:TEST_PULP_KIND -eq 'Alias') { Set-Alias -Name pulp -Value Invoke-PulpShadow }
Get-Content -Raw $env:TEST_INSTALLER | Invoke-Expression
if ($env:TEST_PULP_KIND) {
    if ($env:PATH -cne $OriginalPath -or $env:PULP_MCP_BINARY -cne $OriginalServer) {
        throw 'The installer changed the environment under PULP_NO_MODIFY_PATH.'
    }
}
if ($env:TEST_PULP_KIND -eq 'Application') {
    # Leave the user environment key alone. Exercise persistence under a unique test key.
    $Dir = "C:\User's #1 [bin]"
    $Prefix = "$Dir-old;C:\somewhere"
    $Exact = 'C:\first;"' + $Dir + '\";C:\last'
    $OtherCase = $Dir.ToUpperInvariant()
    if ((Add-PulpPathEntry $Prefix $Dir) -cne "$Dir;$Prefix" -or
        (Add-PulpPathEntry $OtherCase $Dir) -cne "$Dir;$OtherCase" -or
        (Add-PulpPathEntry $Exact $Dir) -cne $Exact -or
        (Add-PulpPathEntry (Add-PulpPathEntry $Prefix $Dir) $Dir) -cne "$Dir;$Prefix" -or
        (Add-PulpPathEntry 'C:' 'C:\') -cne 'C:\;C:' -or
        (Add-PulpPathEntry '' $Dir) -cne $Dir) { throw 'PATH entry mismatch' }
    if ((Test-PulpManagedSelection 'custom' 'previous') -or (Test-PulpManagedSelection 'custom' $null) -or
        !(Test-PulpManagedSelection 'previous' 'previous') -or !(Test-PulpManagedSelection $null $null)) {
        throw 'MCP selection mismatch'
    }
    Set-PulpProcessMcp 'new' 'previous'
    if ($env:PULP_MCP_BINARY -cne $OriginalServer) { throw 'Overwrote an explicit server selection' }
    Set-PulpProcessMcp 'new' $OriginalServer
    if ($env:PULP_MCP_BINARY -cne 'new') { throw 'Missed a managed server selection' }
    $env:PULP_MCP_BINARY = $OriginalServer
    $Name = 'Software\Pulp-InstallerTest-' + [Guid]::NewGuid().ToString('N')
    $Key = [Microsoft.Win32.Registry]::CurrentUser.CreateSubKey($Name)
    try {
        if (!(Add-PulpUserPath $Key $Dir) -or $Key.GetValueKind('Path') -ne 'String' -or
            $Key.GetValue('Path') -cne $Dir) { throw 'Expected a string entry for a missing user PATH' }
        $Unsupported = @{ Binary = [byte[]](0, 128, 255); MultiString = [string[]]('C:\first', 'C:\second') }
        foreach ($Kind in 'Binary', 'MultiString') {
            $Value = $Unsupported[$Kind]
            $Key.SetValue('Path', $Value, [Microsoft.Win32.RegistryValueKind]$Kind)
            $Added = Add-PulpUserPath $Key $Dir 3>$null
            $Saved = $Key.GetValue('Path')
            if ($Added -or $Key.GetValueKind('Path') -ne $Kind -or
                ![Collections.StructuralComparisons]::StructuralEqualityComparer.Equals($Value, $Saved)) {
                throw "Changed unsupported user PATH ($Kind)"
            }
        }
        $LiteralPath = $Prefix + ';%TEST_PULP_ROOT%\Scripts'
        foreach ($Kind in [Microsoft.Win32.RegistryValueKind]::ExpandString, [Microsoft.Win32.RegistryValueKind]::String) {
            $Key.SetValue('Path', $LiteralPath, $Kind)
            if (!(Add-PulpUserPath $Key $Dir) -or (Add-PulpUserPath $Key $Dir)) { throw 'Expected one PATH insertion' }
            $Saved = $Key.GetValue('Path', $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
            if ($Saved -cne "$Dir;$LiteralPath" -or $Key.GetValueKind('Path') -ne $Kind) {
                throw "Changed user PATH text or type ($Kind)"
            }
            $Added = Add-PulpUserPath $Key "$env:TEST_PULP_ROOT\Scripts"
            if ($Added -ne ($Kind -eq 'String')) { throw "Unexpected expansion for $Kind" }
            # A folder whose own name looks like a variable is stored only where Windows keeps it literal.
            Remove-Item Env:TEST_PULP_UNSET -ErrorAction SilentlyContinue
            foreach ($Percent in 'C:\%TEST_PULP_ROOT%\bin', 'C:\%TEST_PULP_UNSET%\bin') {
                $Before = $Key.GetValue('Path', $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
                $Added = Add-PulpUserPath $Key $Percent 3>$null
                $After = $Key.GetValue('Path', $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
                $Expected = $Before
                if ($Kind -eq 'String') { $Expected = "$Percent;$Before" }
                if ($Added -ne ($Kind -eq 'String') -or $After -cne $Expected) { throw "Wrong entry for a literal percent pair ($Kind)" }
            }
        }
    } finally {
        $Key.Dispose()
        [Microsoft.Win32.Registry]::CurrentUser.DeleteSubKey($Name)
    }

    # The same real file under another spelling matches. Through a junction it does not.
    $Real = "$env:TEST_PULP_ROOT\Other tools\pulp.exe"
    $Link = "$env:TEST_PULP_ROOT\junction"
    New-Item -ItemType Junction -Path $Link -Value "$env:TEST_PULP_ROOT\Other tools" | Out-Null
    try {
        if (!(Test-PulpPlainPath $Real) -or !(Test-PulpSameFile $Real $Real.ToUpperInvariant())) { throw 'Missed the same file' }
        if ((Test-PulpPlainPath "$Link\pulp.exe") -or (Test-PulpSameFile $Real "$Link\pulp.exe")) { throw 'Compared file IDs through a junction' }
    } finally {
        [IO.Directory]::Delete($Link)
    }

    # Model both NTFS case policies without requiring an elevated shell.
    function Test-PulpPlainPath($Path) { return $true }
    $Upper = 'C:\Bin\pulp-mcp.exe'
    $Lower = 'C:\bin\pulp-mcp.exe'
    $env:PULP_MCP_BINARY = $Upper
    function Get-PulpFileId($Path) {
        if ($Path -ceq $Upper) { return '0x01' }
        if ($Path -ceq $Lower) { return '0x02' }
        throw 'Unavailable ID'
    }
    Set-PulpProcessMcp 'new' $Lower
    if ($env:PULP_MCP_BINARY -cne $Upper -or (Test-PulpSameFile $Upper $Lower) -or
        (Test-PulpSameFile $Upper 'C:\unknown.exe')) { throw 'Assumed identical files' }
    function Get-PulpFileId($Path) { return '0x01' }
    Set-PulpProcessMcp 'new' $Lower
    if ($env:PULP_MCP_BINARY -cne 'new' -or !(Test-PulpSameFile $Upper $Lower)) { throw 'Ignored matching file IDs' }
    # Equal IDs on a volume mounted below the same drive letter.
    function Test-PulpPlainPath($Path) { return ($Path -cne $Lower) }
    $env:PULP_MCP_BINARY = $Upper
    Set-PulpProcessMcp 'new' $Lower
    if ($env:PULP_MCP_BINARY -cne $Upper -or (Test-PulpSameFile $Upper $Lower)) { throw 'Ignored a mounted volume' }
    $env:PULP_MCP_BINARY = $OriginalServer
    $Curly = "C:\Agent$([char]0x2019)s tools\pulp.exe"
    $Literal = ConvertTo-PulpLiteral $Curly
    $Tokens = $ParseErrors = $null
    [void][Management.Automation.Language.Parser]::ParseInput($Literal, [ref]$Tokens, [ref]$ParseErrors)
    if ($ParseErrors -or $Tokens[0].Value -cne $Curly) { throw 'Invalid quoted path' }
}
'@

$script:failures = 0
$script:number = 0
# The console may break a message inside a word or start a line with a bar.
function Get-Words($Text) { return ($Text -replace '\x1b\[[0-9;]*m' -replace '[\s|]+') }

function Assert-InstallerLine($Output, $Prefix, $Expected = '') {
    $Lines = @($Output -split '\r?\n' | Where-Object { $_.StartsWith($Prefix, [StringComparison]::Ordinal) })
    if ($Expected) {
        if ($Lines.Count -ne 1 -or $Lines[0] -cne $Expected) { throw "Expected one line '$Expected'. $Output" }
    } elseif ($Lines.Count) {
        throw "Unexpected line starting with '$Prefix'. $Output"
    }
}

function Test-Install($What, $Status, $Sums, $Allow, $Installs, $Message, $Existing = $false,
                      $Locked = '', $MissingLauncher = $false, $Running = $false, $Destination = '') {
    $script:number++
    $target = if ($Destination) { $Destination } else { "$work\install$script:number" }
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
    $script:installLines = $said -replace '\x1b\[[0-9;]*m'
    $script:installOutput = $said -replace '[\r\n]', ''
    $script:installExit = $code
    # The console wraps long messages.
    if (($code -eq 0) -eq $Installs -and $changed.Count -eq 0 -and ($said -replace '\s+', ' ') -match $Message) {
        Write-Host "  PASS  $What"
    } else {
        Write-Host "  FAIL  ${What}: exit=$code, unexpected files=$changed, wanted success=$Installs and '$Message'`n$said"
        $script:failures++
    }
}
try {
    Remove-Item Env:TEST_PULP_KIND, Env:TEST_PULP_ROOT -ErrorAction SilentlyContinue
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
        string root = System.Environment.GetEnvironmentVariable("TEST_PULP_ROOT");
        if (!string.IsNullOrEmpty(root)) {
            string dir = System.IO.Path.GetDirectoryName(System.Reflection.Assembly.GetExecutingAssembly().Location);
            if (string.Equals(dir, System.IO.Path.Combine(root, "Other tools"), System.StringComparison.OrdinalIgnoreCase)) {
                System.IO.File.AppendAllText(System.IO.Path.Combine(root, "unexpected"), name);
                return 77;
            }
            if (string.Equals(dir, System.Environment.GetEnvironmentVariable("PULP_INSTALL_DIR"), System.StringComparison.OrdinalIgnoreCase)) {
                System.IO.File.AppendAllText(System.IO.Path.Combine(root, "installed-launch"), name + " " + string.Join(" ", args));
                return 0;
            }
        }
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
    $PriorServer = $env:PULP_MCP_BINARY
    try {
        Remove-Item Env:PULP_MCP_BINARY -ErrorAction SilentlyContinue
        Test-Install 'single tool pin' 200 "$right  $name" 0 $true 'Pulp CLI installed successfully'
        Assert-InstallerLine $script:installLines '  $env:PULP_MCP_BINARY = '
    } finally {
        $env:PULP_MCP_BINARY = $PriorServer
    }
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
    # Exercise command resolution with a real second trio. The only deliberate
    # launches outside staging happen after the installer has returned.
    $PriorPath = $env:PATH
    $PriorServer = $env:PULP_MCP_BINARY
    try {
        $Other = Join-Path $work 'Other tools'
        $ScriptDir = Join-Path $work 'scripts'
        $TargetDir = Join-Path $work "User's #1 tools"
        $Marker = Join-Path $work 'unexpected'
        $Started = Join-Path $work 'installed-launch'
        $env:TEST_PULP_ROOT = $work
        New-Item -ItemType Directory -Path $Other, $ScriptDir | Out-Null
        Copy-Item "$work\payload\*.exe" $Other
        Set-Content "$ScriptDir\pulp.ps1" '[IO.File]::WriteAllText("$env:TEST_PULP_ROOT\unexpected", "script")'
        $env:PULP_MCP_BINARY = Join-Path $Other 'custom-mcp.exe'
        $Direct = "& '" + $TargetDir.Replace("'", "''") + "\pulp.exe'"
        foreach ($Kind in 'Application', 'Function', 'Alias', 'ExternalScript', 'Missing', 'Selected') {
            $env:TEST_PULP_KIND = $Kind
            $env:PATH = switch ($Kind) {
                'Missing' { "$env:SystemRoot\System32" }
                'Selected' { "$TargetDir;$Other;$PriorPath" }
                'ExternalScript' { "$ScriptDir;$PriorPath" }
                default { "$Other;$PriorPath" }
            }
            $Message = switch ($Kind) {
                'Application' { 'PATH selects .*Other tools\\pulp\.exe \(Application, version unknown\)' }
                'ExternalScript' { 'PATH selects .*scripts\\pulp\.ps1 \(ExternalScript, version unknown\)' }
                'Missing' { 'cannot resolve pulp' }
                'Selected' { 'Pulp CLI installed successfully' }
                default { "bare pulp resolves to a PowerShell $Kind" }
            }
            Test-Install "command selection $Kind" 200 "$right  $name" 0 $true $Message -Destination $TargetDir
            if ($script:installExit -ne 0 -or (Test-Path -LiteralPath $Marker) -or (Test-Path -LiteralPath $Started)) {
                throw "Unexpected launch or failed install ($Kind). $script:installOutput"
            }
            if (($Kind -in 'Selected', 'Alias', 'Function') -and $script:installOutput.Contains('PATH selects')) {
                throw "Wrong identity in warning ($Kind)"
            }
            foreach ($Text in "Run: $Direct --help", "$Direct sdk status", "$Direct doctor", "$Direct create MyPlugin",
                     "PULP_MCP_BINARY selects $env:PULP_MCP_BINARY", "Installed server: $TargetDir\pulp-mcp.exe") {
                if (!$script:installOutput.Contains($Text)) { throw "Missing '$Text' ($Kind). $script:installOutput" }
            }
        }
        # Execute only the exact command we just matched for our installed fixture.
        $Command = "$Direct --help"
        $Tokens = $ParseErrors = $null
        [void][Management.Automation.Language.Parser]::ParseInput($Command, [ref]$Tokens, [ref]$ParseErrors)
        if ($ParseErrors -or $Tokens[1].Value -cne (Join-Path $TargetDir 'pulp.exe') -or $Tokens[2].Text -cne '--help') {
            throw 'The direct command does not name the fixture'
        }
        & ($Tokens[1].Value) --help
        if ($LASTEXITCODE -ne 0 -or [IO.File]::ReadAllText($Started) -cne 'pulp --help') { throw 'Wrong direct command' }
        & "$Other\pulp.exe" --version
        if ($LASTEXITCODE -ne 77 -or [IO.File]::ReadAllText($Marker) -cne 'pulp') { throw 'Inactive launch marker' }
        $env:TEST_PULP_KIND = ''
        $Invalid = "$work\bad$([char]0x2028)path"
        Test-Install 'reject a line break before touching old tools' 200 "$right  $name" 0 $false 'control characters or line breaks' $true -Destination $Invalid
        if (!$script:installExit) { throw 'Invalid directory unexpectedly accepted' }

        $Semicolon = Join-Path $work "User's tools;local"
        $env:PULP_NO_MODIFY_PATH = '0'
        try {
            Test-Install 'reject a semicolon before touching old tools' 200 "$right  $name" 0 $false 'A semicolon separates PATH entries' $true -Destination $Semicolon
        } finally {
            $env:PULP_NO_MODIFY_PATH = '1'
        }
        Remove-Item Env:PULP_MCP_BINARY -ErrorAction SilentlyContinue
        Test-Install 'allow a semicolon without PATH changes' 200 "$right  $name" 0 $true 'Skipped user environment changes' -Destination $Semicolon
        $Hint = '  $env:PULP_MCP_BINARY = '
        $QuotedServer = "'" + $Semicolon.Replace("'", "''") + "\pulp-mcp.exe'"
        Assert-InstallerLine $script:installLines $Hint ($Hint + $QuotedServer)
        Assert-InstallerLine $script:installLines 'PULP_MCP_BINARY selects '

        $Shadow = Join-Path $work "Other$([char]0x2028)commands"
        New-Item -ItemType Directory -Path $Shadow | Out-Null
        Copy-Item "$work\payload\pulp.exe" $Shadow
        $env:PATH = "$Shadow;$PriorPath"
        $env:PULP_MCP_BINARY = "$Other\custom`r`n$([char]7)mcp.exe"
        Test-Install 'print alternate command and server paths on single lines' 200 "$right  $name" 0 $true 'Pulp CLI installed successfully' -Destination $TargetDir
        Assert-InstallerLine $script:installLines $Hint
        $ShadowDisplay = Join-Path $work 'Other commands\pulp.exe'
        Assert-InstallerLine $script:installLines 'Warning: PATH selects ' "Warning: PATH selects $ShadowDisplay (Application, version unknown)."
        $ServerDisplay = "$Other\custom   mcp.exe"
        Assert-InstallerLine $script:installLines 'PULP_MCP_BINARY selects ' "PULP_MCP_BINARY selects $ServerDisplay. Installed server: $TargetDir\pulp-mcp.exe. Check the client before restarting MCP."
    } finally {
        Remove-Item Env:TEST_PULP_KIND, Env:TEST_PULP_ROOT -ErrorAction SilentlyContinue
        $env:PATH = $PriorPath
        $env:PULP_MCP_BINARY = $PriorServer
    }
    Test-Install 'complete upgrade replaces all tools' 200 "$right  $name" 0 $true 'Pulp CLI installed successfully' $true
    foreach ($lockName in 'pulp-cpp.exe', 'pulp-mcp.exe') {
        Test-Install "locked $lockName restores tools" 200 "$right  $name" 0 $false 'Cannot replace' $true $lockName
    }
    Test-Install 'locked final tool removes new launcher' 200 "$right  $name" 0 $false 'Cannot replace' $true 'pulp-mcp.exe' $true
    Test-Install 'running server keeps tools' 200 "$right  $name" 0 $false 'Close any running' $true -Running $true
    # Interrupt only a child shell running a private copy of the installer.
    $original = $env:TEST_INSTALLER
    $body = Get-Content -Raw -LiteralPath $original
    foreach ($test in 'payload flush', 'unavailable ID') {
        $point = if ($test -eq 'payload flush') { 'Sync-PulpFile $Path' } else { 'Get-PulpFileId $New' }
        if (!$body.Contains($point)) { throw "Missing site for $test" }
        $env:TEST_INSTALLER = "$work\precommit.ps1"
        Set-Content -LiteralPath $env:TEST_INSTALLER -Value ($body.Replace($point, 'throw "injected failure"')) -Encoding UTF8
        Test-Install "$test failure preserves the previous tools" 200 "$right  $name" 0 $false 'injected failure' $true
        $env:TEST_INSTALLER = $original
    }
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
    foreach ($case in 'foreign', 'race', 'identical', 'unreadable', 'occupied', 'swapping', 'committed',
                      'nostate', 'orphan', 'commit-flush', 'retry-payload', 'retry-state', 'outside') {
        $dir = "$work\$case"
        $stage = "$dir\.pulp-install"
        New-Item -ItemType Directory -Path $dir | Out-Null
        [IO.File]::WriteAllText("$dir\pulp-cpp.exe", 'old')
        $env:PULP_INSTALL_DIR = $dir
        $point = '[IO.File]::Replace($Step.Staged, $Step.Path, $Step.Backup)'
        $fault = '[Diagnostics.Process]::GetCurrentProcess().Kill()'
        if ($case -in 'committed', 'orphan', 'retry-payload', 'retry-state', 'outside') { $point = '[IO.File]::Replace("$Stage\done", "$Stage\state", "$Stage\prior-state")' }
        if ($case -eq 'commit-flush') {
            $point = 'try { $stream.Flush($true) } finally { $stream.Dispose() }'
            # Windows refuses a second reader while the file is open for writing.
            # Only the commit leaves prior-state behind.
            $fault = 'if ($Path -eq "$Stage\state" -and [IO.File]::Exists("$Stage\prior-state")) { throw "injected commit flush failure" }'
        }
        if ($case -eq 'foreign') {
            $fault = '[IO.File]::WriteAllText("$Destination\pulp.exe","other"); [IO.File]::WriteAllText($Step.Path,"other"); throw "stop"'
        }
        $variant = $body
        if ($case -eq 'identical') {
            # Keep the first files alive. Copies have new IDs but identical bytes.
            $fault = 'foreach ($p in "$Destination\pulp.exe", $Step.Path) { [IO.File]::Move($p, "$p.original"); [IO.File]::Copy("$p.original", $p) }; throw "stop"'
        }
        if ($case -in 'unreadable', 'occupied') {
            # Permit moves but deny the installer's read handle until this child exits.
            $fault = '$script:held = [IO.File]::Open($Step.Path, "Open", "Read", [IO.FileShare]::Delete); throw "stop"'
        }
        if ($case -in 'race', 'occupied') {
            if ($case -eq 'race') { $fault = 'throw "stop"' }
            $undo = '[IO.File]::Move($Step.Path, $Step.Undo)'
            if (!$variant.Contains($undo)) { throw 'Missing undo injection site.' }
            $variant = $variant.Replace($undo, $undo + '; [IO.File]::WriteAllText($Step.Path,"other")')
        }
        if (!$body.Contains($point)) { throw "Missing fault site for $case" }
        $env:TEST_INSTALLER = "$dir\fault.ps1"
        if ($case -eq 'commit-flush') {
            $variant = $variant.Replace($point, 'try { ' + $fault + '; $stream.Flush($true) } finally { $stream.Dispose() }')
        } else {
            $variant = $variant.Replace($point, "$point; $fault")
        }
        Set-Content -LiteralPath $env:TEST_INSTALLER -Value $variant -Encoding UTF8
        $ErrorActionPreference = 'Continue'
        $output = & $shell -NoProfile -ExecutionPolicy Bypass -File "$work\run.ps1" 2>&1 | Out-String
        $code = $LASTEXITCODE
        $ErrorActionPreference = 'Stop'
        $env:TEST_INSTALLER = $original
        $plan = Get-Content -Raw -LiteralPath "$stage\plan.json" | ConvertFrom-Json
        if (!$code -or $plan.Count -ne 3 -or $plan[0].Exists -or !$plan[1].Exists -or
            [IO.File]::ReadAllText("$stage\old\pulp-cpp.exe") -ne 'old') { throw "Lost $case plan. $output" }
        if ($case -eq 'commit-flush' -and (Get-Words $output) -notmatch (Get-Words 'injected commit flush failure')) {
            throw "The commit flush failure was not reached. $output"
        }
        if ($case -eq 'nostate') { [IO.File]::Delete("$stage\state") }
        if ($case -eq 'orphan') { [void][IO.Directory]::CreateDirectory("$stage\retiring") }
        if ($case -in 'foreign', 'race') {
            foreach ($tool in 'pulp.exe', 'pulp-cpp.exe') {
                if ([IO.File]::ReadAllText("$dir\$tool") -ne 'other') { throw "Changed foreign $tool" }
            }
        }
        if ($case -eq 'identical') {
            foreach ($tool in 'pulp.exe', 'pulp-cpp.exe') {
                if ((Get-FileHash -LiteralPath "$dir\$tool.original").Hash -ne (Get-FileHash -LiteralPath "$dir\$tool").Hash -or
                    (Test-Path -LiteralPath "$stage\undo\$tool")) { throw "Removed another writer's $tool" }
            }
        }
        if ($case -in 'unreadable', 'occupied') {
            $live = "$dir\pulp-cpp.exe"
            $held = "$stage\undo\pulp-cpp.exe"
            if ($case -eq 'occupied') {
                if ([IO.File]::ReadAllText($live) -ne 'other') { throw 'Overwrote new live owner.' }
                $kept = $held
            } else {
                if (Test-Path -LiteralPath $held) { throw 'Stranded unverified file despite a free live name.' }
                $kept = $live
            }
            if ((Get-FileHash -LiteralPath $kept).Hash -ne $plan[1].SHA256) { throw "Lost $case file." }
        }
        if ($case -eq 'outside') {
            $external = "$work\outside-file.exe"
            [IO.File]::Move($plan[0].Path, $external)
            $plan[0].Path = $external
            # PowerShell 5.1 writes an array read from JSON as an object with a value and a count.
            ConvertTo-Json -InputObject @($plan | ForEach-Object { $_ }) | Set-Content -LiteralPath "$stage\plan.json" -Encoding UTF8
            [IO.File]::WriteAllText("$stage\plan.sha256", (Get-FileHash -LiteralPath "$stage\plan.json").Hash)
        }
        if ($case -in 'retry-payload', 'retry-state') {
            $flush = if ($case -eq 'retry-payload') { 'Sync-PulpFile $Path' } else { 'Sync-PulpFile "$Stage\state"' }
            if (!$body.Contains($flush)) { throw "Missing flush site for $case" }
            $env:TEST_INSTALLER = "$dir\retry.ps1"
            Set-Content -LiteralPath $env:TEST_INSTALLER -Value ($body.Replace($flush, 'throw "injected retry flush failure"')) -Encoding UTF8
        }
        $ErrorActionPreference = 'Continue'
        $retry = & $shell -NoProfile -ExecutionPolicy Bypass -File "$work\run.ps1" 2>&1 | Out-String
        $code = $LASTEXITCODE
        $ErrorActionPreference = 'Stop'
        $env:TEST_INSTALLER = $original
        if ($case -in 'retry-payload', 'retry-state', 'outside') {
            $expected = if ($case -eq 'outside') { 'Invalid installation path' } else { 'injected retry flush failure' }
            if (!$code -or (Get-Words $retry) -notmatch (Get-Words $expected) -or
                [IO.File]::ReadAllText("$stage\old\pulp-cpp.exe") -ne 'old' -or
                [IO.File]::ReadAllText("$stage\state") -ne 'committed' -or
                (Test-Path -LiteralPath "$stage\retiring")) { throw "Retired unsafe $case. $retry" }
            if ($case -eq 'outside') {
                if (!(Test-Path -LiteralPath $external)) { throw 'Touched outside file.' }
            } else {
                & $shell -NoProfile -ExecutionPolicy Bypass -File "$work\run.ps1"
                if ($LASTEXITCODE -or (Test-Path -LiteralPath $stage)) { throw "Unable to recover after $case." }
            }
        } elseif ($case -in 'committed', 'commit-flush') {
            if ($code -or (Test-Path -LiteralPath $stage)) { throw "Retry failed. $retry" }
        } elseif ($case -in 'nostate', 'orphan') {
            $hint = if ($case -eq 'orphan') { 'retiring' } else { 'plan.json' }
            if (!$code -or $retry -notmatch $hint -or [IO.File]::ReadAllText("$stage\old\pulp-cpp.exe") -ne 'old') { throw "Unsafe $case. $retry" }
        } elseif (!$code -or $retry -notmatch 'plan.json' -or [IO.File]::ReadAllText("$stage\state") -ne 'swapping') {
            throw "Unsafe $case retry. $retry"
        }
        Write-Host "  PASS  $case recovery"
    }
    # Another program changes the folder after the plan was made. Its file and
    # its empty directory must both be left as it made them.
    New-Item -ItemType Directory "$work\payload\lib" | Out-Null
    Set-Content "$work\payload\lib\note.txt" 'note'
    Compress-Archive "$work\payload\*" "$work\archive.zip" -Force
    $right = (Get-FileHash "$work\archive.zip" -Algorithm SHA256).Hash.ToLower()
    Set-Content "$work\sums" "$right  $name"
    $dir = "$work\late"
    New-Item -ItemType Directory $dir | Out-Null
    [IO.File]::WriteAllText("$dir\pulp-cpp.exe", 'old')
    $point = '$Swapping = $true'
    if (!$body.Contains($point)) { throw 'Missing site for a late change.' }
    $env:PULP_INSTALL_DIR = $dir
    $env:TEST_INSTALLER = "$work\late.ps1"
    Set-Content -LiteralPath $env:TEST_INSTALLER -Encoding UTF8 -Value $body.Replace($point, $point +
        '; [IO.File]::WriteAllText("$Destination\pulp-cpp.exe", "other"); [void][IO.Directory]::CreateDirectory("$Destination\lib")')
    $ErrorActionPreference = 'Continue'
    $output = & $shell -NoProfile -ExecutionPolicy Bypass -File "$work\run.ps1" 2>&1 | Out-String
    $code = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'
    $env:TEST_INSTALLER = $original
    if (!$code -or (Get-Words $output) -notmatch (Get-Words 'File changed') -or
        [IO.File]::ReadAllText("$dir\pulp-cpp.exe") -ne 'other' -or !(Test-Path "$dir\lib") -or
        (Get-ChildItem "$dir\lib") -or (Test-Path "$dir\pulp.exe") -or (Test-Path "$dir\.pulp-install")) {
        throw "Lost a late change. $output"
    }
    Write-Host '  PASS  late change by another program'

    # An install directory that is a junction stays one: everything lands behind it.
    New-Item -ItemType Directory "$work\real" | Out-Null
    New-Item -ItemType Junction -Path "$work\link" -Target "$work\real" | Out-Null
    $env:PULP_INSTALL_DIR = "$work\link"
    $ErrorActionPreference = 'Continue'
    $output = & $shell -NoProfile -ExecutionPolicy Bypass -File "$work\run.ps1" 2>&1 | Out-String
    $code = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'
    if ($code -or !(Test-Path "$work\real\pulp-mcp.exe") -or !(Test-Path "$work\real\lib\note.txt") -or
        (Test-Path "$work\real\.pulp-install") -or
        !((Get-Item "$work\link" -Force).Attributes -band [IO.FileAttributes]::ReparsePoint)) { throw "Junction install failed. $output" }
    [IO.Directory]::Delete("$work\link")
    Write-Host '  PASS  install directory behind a junction'

    # An undo folder can hold the only copy of a file, also without a state file.
    $stage = "$work\real\.pulp-install"
    New-Item -ItemType Directory "$stage\undo" | Out-Null
    [IO.File]::WriteAllText("$stage\pid", 'pulp-v1 99999999')
    [IO.File]::WriteAllText("$stage\undo\pulp.exe", 'only copy')
    $env:PULP_INSTALL_DIR = "$work\real"
    $ErrorActionPreference = 'Continue'
    $output = & $shell -NoProfile -ExecutionPolicy Bypass -File "$work\run.ps1" 2>&1 | Out-String
    $code = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'
    if (!$code -or [IO.File]::ReadAllText("$stage\undo\pulp.exe") -ne 'only copy') { throw "Dropped an undo folder. $output" }
    Write-Host '  PASS  undo folder without a state file'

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
