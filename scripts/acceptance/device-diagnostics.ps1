param(
    [switch]$Stop,
    [string]$Output = 'C:\herald\ops\acceptance-audit\diagnostics'
)
$ErrorActionPreference = 'Stop'
$name = 'HeraldDeviceDiagnostics'
$collector = Join-Path $PSScriptRoot 'collect-diagnostics.ps1'
if ($Stop) {
    Disable-ScheduledTask $name | Out-Null
    & $collector -Label device-session-end -Output $Output
    return
}
New-Item -ItemType Directory -Path $Output -Force | Out-Null
$Output = (Resolve-Path -LiteralPath $Output).Path
icacls $Output /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'Diagnostic ACL setup failed.' }
Copy-Item -LiteralPath $collector -Destination (Join-Path $Output 'collect-diagnostics.ps1') -Force
$collector = Join-Path $Output 'collect-diagnostics.ps1'
$action = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument (
    '-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "{0}" -Label device-session -Minutes 15 -Output "{1}"' -f $collector, $Output)
$trigger = New-ScheduledTaskTrigger -Once -At (Get-Date).AddMinutes(5) -RepetitionInterval (New-TimeSpan -Minutes 5) -RepetitionDuration (New-TimeSpan -Hours 8)
$settings = New-ScheduledTaskSettingsSet -ExecutionTimeLimit (New-TimeSpan -Minutes 2) -MultipleInstances IgnoreNew
Register-ScheduledTask -TaskName $name -Action $action -Trigger $trigger -Settings $settings -User SYSTEM -RunLevel Highest -Force | Out-Null
Start-ScheduledTask $name
