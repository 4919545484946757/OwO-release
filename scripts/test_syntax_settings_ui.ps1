[CmdletBinding()]
param([string]$PublishDirectory = '')

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes
Add-Type -AssemblyName WindowsBase
$project = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
if (-not $PublishDirectory) { $PublishDirectory = Join-Path $project 'build\settings-publish\win-x64' }
$publish = (Resolve-Path -LiteralPath $PublishDirectory).Path
$shell = Join-Path $publish 'owo_config_shell.exe'
$application = Join-Path $publish 'OwO.Settings.exe'
if (-not (Test-Path -LiteralPath $shell -PathType Leaf) -or
    -not (Test-Path -LiteralPath $application -PathType Leaf)) { throw 'Build/publish settings first.' }
$fixture = Join-Path $project ('build\syntax-settings-ui-' + [Guid]::NewGuid().ToString('N'))
[void](New-Item -ItemType Directory -Path $fixture)
$config = Join-Path $fixture 'owo.conf'

function Find-Control($window, [string]$id) {
    $byId = New-Object Windows.Automation.PropertyCondition([Windows.Automation.AutomationElement]::AutomationIdProperty, $id)
    $window.FindFirst([Windows.Automation.TreeScope]::Descendants, $byId)
}
function Wait-Control($window, [string]$id, [bool]$enabled = $true, [bool]$visible = $true) {
    $end = [DateTime]::UtcNow.AddSeconds(10)
    do {
        $element = Find-Control $window $id
        if ($null -ne $element -and $element.Current.IsEnabled -eq $enabled -and
            (-not $visible -or -not $element.Current.IsOffscreen)) {
            return $element
        }
        Start-Sleep -Milliseconds 100
    } until ([DateTime]::UtcNow -ge $end)
    throw "Missing or unexpected state for control: $id (enabled=$enabled)"
}
function Show-LearningRow($window) {
    $node = Find-Control $window 'GeneralSettingsPage'
    if ($null -eq $node) { $node = Find-Control $window 'SyntaxAnalysisSettingsButton' }
    $walker = [Windows.Automation.TreeWalker]::RawViewWalker
    while ($null -ne $node) {
        $pattern = $null
        if ($node.TryGetCurrentPattern([Windows.Automation.ScrollPattern]::Pattern, [ref]$pattern) -and
            $pattern.Current.VerticallyScrollable) {
            # The row is last on this page; its UIA rectangle may otherwise
            # be only the few pixels intersecting the scroll viewport.
            $pattern.SetScrollPercent([Windows.Automation.ScrollPattern]::NoScroll, 100)
            return
        }
        $node = $walker.GetParent($node)
    }
}
function Show-Details($window) {
    Show-LearningRow $window
    (Wait-Control $window 'SyntaxAnalysisSettingsButton').GetCurrentPattern(
        [Windows.Automation.InvokePattern]::Pattern).Invoke()
}
function Check-Hidden($window, [string]$id) {
    $element = Find-Control $window $id
    if ($null -ne $element -and -not $element.Current.IsOffscreen) { throw "Control is not hidden: $id" }
}
function Wait-Field([string]$key, [string]$expected) {
    $end = [DateTime]::UtcNow.AddSeconds(8)
    do {
        $line = @(& $shell $config show | Where-Object { $_ -like "$key=*" })
        if ($LASTEXITCODE -ne 0) { throw 'Could not read the isolated backend config.' }
        if ($line -contains "$key=$expected" -or ($key -eq 'stanza_enabled' -and $expected -eq 'false' -and $line.Count -eq 0)) { return }
        Start-Sleep -Milliseconds 150
    } until ([DateTime]::UtcNow -ge $end)
    throw "Setting did not reach the expected value: $key=$expected"
}

& $shell $config set stanza_enabled false | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'Unable to seed the master switch.' }
& $shell $config set stanza_boundary_comparison_enabled false | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'Unable to seed the boundary switch.' }

$start = New-Object Diagnostics.ProcessStartInfo
$start.FileName = $application
$start.UseShellExecute = $false
$start.EnvironmentVariables['OWO_CONFIG_PATH'] = $config
$start.EnvironmentVariables['OWO_CONFIG_SHELL_PATH'] = $shell
$start.EnvironmentVariables['OWO_PLUGIN_STORE_PATH'] = Join-Path $fixture 'plugins'
$process = [Diagnostics.Process]::Start($start)
try {
    $deadline = [DateTime]::UtcNow.AddSeconds(20)
    do {
        $process.Refresh()
        if ($process.HasExited) { throw "Settings exited during startup ($($process.ExitCode))." }
        if ($process.MainWindowHandle -eq 0) { Start-Sleep -Milliseconds 100 }
    } until ($process.MainWindowHandle -ne 0 -or [DateTime]::UtcNow -ge $deadline)
    if ($process.MainWindowHandle -eq 0) { throw 'The isolated Settings window did not appear.' }
    $window = [Windows.Automation.AutomationElement]::FromHandle($process.MainWindowHandle)
    (Wait-Control $window 'IntelligenceNavigationItem').GetCurrentPattern(
        [Windows.Automation.SelectionItemPattern]::Pattern).Select()

    [void](Wait-Control $window 'SyntaxAnalysisSettingsButton' $true $false)
    Show-LearningRow $window
    $layoutDeadline = [DateTime]::UtcNow.AddSeconds(4)
    do {
        $row = (Wait-Control $window 'SyntaxAnalysisSettingsButton').Current.BoundingRectangle
        $master = Wait-Control $window 'StanzaEnabled'
        $switchPosition = $master.Current.BoundingRectangle
        $layoutValid = $switchPosition.Left -gt ($row.Left + $row.Width / 2) -and
            $switchPosition.Right -lt $row.Right -and $switchPosition.Top -ge ($row.Top - 1) -and
            $switchPosition.Bottom -le ($row.Bottom + 1)
        if (-not $layoutValid) { Start-Sleep -Milliseconds 100 }
    } until ($layoutValid -or [DateTime]::UtcNow -ge $layoutDeadline)
    $windowPosition = $window.Current.BoundingRectangle
    if (-not $layoutValid) {
        $rowVisible = [System.Windows.Rect]::Intersect($row, $windowPosition)
        $switchVisible = [System.Windows.Rect]::Intersect($switchPosition, $windowPosition)
        throw "The master switch is not on the right of the navigation row. window=$windowPosition; row=$row; switch=$switchPosition; visible row=$rowVisible; visible switch=$switchVisible."
    }
    $togglePattern = [Windows.Automation.TogglePattern]::Pattern
    $master.GetCurrentPattern($togglePattern).Toggle()
    Wait-Field 'stanza_enabled' 'true'
    Check-Hidden $window 'SyntaxAnalysisBackButton'

    Show-Details $window
    [void](Wait-Control $window 'SyntaxAnalysisBackButton')
    Check-Hidden $window 'StanzaEnabled'
    [void](Wait-Control $window 'SyntaxCollocation')
    (Wait-Control $window 'StanzaBoundaryComparison').GetCurrentPattern($togglePattern).Toggle()
    Wait-Field 'stanza_boundary_comparison_enabled' 'true'

    (Wait-Control $window 'SyntaxAnalysisBackButton').GetCurrentPattern(
        [Windows.Automation.InvokePattern]::Pattern).Invoke()
    [void](Wait-Control $window 'SyntaxAnalysisSettingsButton' $true $false)
    Show-LearningRow $window
    (Wait-Control $window 'StanzaEnabled').GetCurrentPattern($togglePattern).Toggle()
    Wait-Field 'stanza_enabled' 'false'
    Show-Details $window
    $subSwitch = (Wait-Control $window 'StanzaBoundaryComparison' $false).GetCurrentPattern($togglePattern)
    if ($subSwitch.Current.ToggleState -ne [Windows.Automation.ToggleState]::On) {
        throw 'Switching Stanza off overwrote the saved boundary preference.'
    }
    [void](Wait-Control $window 'SyntaxCollocation')
    Write-Output 'PASS: Stanza master is separate from details navigation, persists, and preserves subordinate preferences.'
} finally {
    if (-not $process.HasExited) {
        [void]$process.CloseMainWindow()
        if (-not $process.WaitForExit(3000)) { $process.Kill() }
    }
    $process.Dispose()
}
