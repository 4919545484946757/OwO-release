[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string]$PublishDirectory,
    [switch]$CheckOnly
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$build = [IO.Path]::GetFullPath((Join-Path $root 'build'))

function Resolve-WorkspaceBuildPath([string]$Path) {
    if (-not [IO.Path]::IsPathRooted($Path)) { $Path = Join-Path $root $Path }
    $full = [IO.Path]::GetFullPath($Path)
    if (-not $full.StartsWith($build + [IO.Path]::DirectorySeparatorChar,
            [StringComparison]::OrdinalIgnoreCase)) {
        throw "Expected a path under this worktree's build directory: $full"
    }
    # Build outputs are ordinary local files. A junction anywhere below the
    # worktree must not silently redirect the launcher to another checkout.
    $cursor = $full
    while (-not [string]::Equals($cursor, $root, [StringComparison]::OrdinalIgnoreCase)) {
        $item = Get-Item -LiteralPath $cursor
        if (($item.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) {
            throw "Cannot launch through a redirected build path: $cursor"
        }
        $cursor = [IO.Path]::GetDirectoryName($cursor)
    }
    return $full
}

function Read-NativeArguments([string]$CommandLine) {
    if (-not ('OwO.Dev.SettingsStartup' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

namespace OwO.Dev {
    public static class SettingsStartup {
        [DllImport("shell32.dll", CharSet=CharSet.Unicode, ExactSpelling=true, SetLastError=true)]
        private static extern IntPtr CommandLineToArgvW(string commandLine, out int count);
        [DllImport("kernel32.dll")]
        private static extern IntPtr LocalFree(IntPtr memory);

        public static string[] Parse(string commandLine) {
            int count;
            IntPtr argv = CommandLineToArgvW(commandLine, out count);
            if (argv == IntPtr.Zero)
                throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
            try {
                var args = new string[count];
                for (int i = 0; i < count; ++i)
                    args[i] = Marshal.PtrToStringUni(Marshal.ReadIntPtr(argv, i * IntPtr.Size));
                return args;
            } finally {
                LocalFree(argv);
            }
        }
    }
}
'@
    }
    return [OwO.Dev.SettingsStartup]::Parse($CommandLine)
}

function Get-CoreOption([string[]]$Arguments, [string]$Name, [string]$Fallback) {
    $found = $false
    for ($i = 1; $i -lt $Arguments.Count; ++$i) {
        if ($Arguments[$i] -cne $Name) { continue }
        if ($found -or $i + 1 -ge $Arguments.Count -or $Arguments[$i + 1].StartsWith('--')) {
            throw "The active Core has an invalid or ambiguous $Name argument."
        }
        $found = $true
        $Fallback = $Arguments[$i + 1]
    }
    if (-not [IO.Path]::IsPathRooted($Fallback) -or $Fallback -notmatch '^[A-Za-z]:[\\/]') {
        throw "The active Core does not have an absolute local $Name path."
    }
    return [IO.Path]::GetFullPath($Fallback)
}

$published = Resolve-WorkspaceBuildPath $PublishDirectory
if (-not (Test-Path -LiteralPath $published -PathType Container)) {
    throw "Settings publish directory is missing: $published"
}
foreach ($name in @('OwO.Settings.exe', 'OwO.Settings.dll', 'owo_config_shell.exe',
        'owo_plugin_shell.exe', 'MainPage.xbf', 'OwO.Settings.pri')) {
    $path = Join-Path $published $name
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "Incomplete Settings publish: $path" }
    $null = Resolve-WorkspaceBuildPath $path
}

$session = (Get-Process -Id $PID).SessionId
$sid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
$cores = @(Get-CimInstance -ClassName Win32_Process -Filter "Name='owo_core_service.exe' AND SessionId=$session" |
    Where-Object { $_.ExecutablePath -and $_.ExecutablePath.StartsWith(
        $build + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase) } |
    Where-Object {
        $owner = Invoke-CimMethod -InputObject $_ -MethodName GetOwnerSid
        $owner.ReturnValue -eq 0 -and $owner.Sid -eq $sid
    })
if ($cores.Count -ne 1) {
    throw 'Expected exactly one running OwO Core from this worktree. Start the intended test runtime first; no other Core or Settings build was started.'
}
$core = $cores[0]
$null = Resolve-WorkspaceBuildPath $core.ExecutablePath
if ([string]::IsNullOrWhiteSpace($core.CommandLine)) { throw 'The active Core command line is unavailable.' }
$arguments = @(Read-NativeArguments $core.CommandLine)
# Honor the same configuration source as Core. Do not substitute the default
# if custom paths are relative/ambiguous or the Core explicitly avoids config.
if ($arguments -ccontains '--no-config') { throw 'The active Core was started with --no-config.' }
$dataRoot = Join-Path ([Environment]::GetFolderPath('LocalApplicationData')) 'OwO\InputMethod'
$config = Get-CoreOption $arguments '--config' (Join-Path $dataRoot 'config\owo.conf')
$plugins = Get-CoreOption $arguments '--plugin-store' (Join-Path $dataRoot 'plugins')
$configShell = Join-Path $published 'owo_config_shell.exe'
# Native "show" may successfully serialize internal defaults even when the
# primary config and its backup are invalid. Preserve those files instead of
# making an incompatible UI look as if it had loaded the user's settings.
try {
    $ErrorActionPreference = 'Continue'
    $probeOutput = @(& $configShell $config show 2>&1)
    $probeExit = $LASTEXITCODE
} finally {
    $ErrorActionPreference = 'Stop'
}
if ($probeExit -ne 0 -or ($probeOutput -match 'configuration and backup invalid')) {
    throw "The selected Settings backend could not read the active Core configuration: $config"
}

$activeProcess = Get-Process -Id $core.ProcessId -ErrorAction Stop
if ($activeProcess.HasExited -or $activeProcess.Path -ne $core.ExecutablePath -or
    [Math]::Abs(($activeProcess.StartTime.ToUniversalTime() - $core.CreationDate.ToUniversalTime()).TotalSeconds) -gt 1) {
    throw 'The active Core changed while preparing Settings; run the launcher again.'
}
Write-Output "Settings publish: $published"
Write-Output "Active Core PID: $($core.ProcessId)"
Write-Output "Shared configuration: $config"
if ($CheckOnly) { return }

# Give only this new GUI process the active runtime paths. Existing windows,
# Core, ModelHost and the user/system environment remain untouched.
$start = New-Object Diagnostics.ProcessStartInfo
$start.FileName = Join-Path $published 'OwO.Settings.exe'
$start.WorkingDirectory = $published
$start.UseShellExecute = $false
$start.EnvironmentVariables['OWO_CONFIG_PATH'] = $config
$start.EnvironmentVariables['OWO_CONFIG_SHELL_PATH'] = $configShell
$start.EnvironmentVariables['OWO_PLUGIN_STORE_PATH'] = $plugins
$start.EnvironmentVariables['OWO_PLUGIN_SHELL_PATH'] = Join-Path $published 'owo_plugin_shell.exe'
$process = [Diagnostics.Process]::Start($start)
Write-Output "OwO Settings PID: $($process.Id)"
