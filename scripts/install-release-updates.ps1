# Run in elevated Windows PowerShell after install-operations.ps1.
param(
    [Parameter(Mandatory = $true)][string]$Python,
    [Parameter(Mandatory = $true)][ValidatePattern('^v\d+\.\d+\.\d+$')][string]$InitialVersion,
    [string]$Root = 'C:\herald'
)

$ErrorActionPreference = 'Stop'
$Python = (Resolve-Path -LiteralPath $Python).Path
$Root = (Resolve-Path -LiteralPath $Root).Path
$ops = (Resolve-Path -LiteralPath (Join-Path $Root 'ops')).Path
$state = Join-Path $ops 'release-state.json'
foreach ($script in @('release_update.py', 'release-task.ps1', 'update-server.ps1',
                      'switch-service.ps1', 'smoke-server.py', 'backup.py', 'monitor.py')) {
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot $script) -Destination $ops
}
if (-not (Test-Path -LiteralPath $state)) {
    @{ installed = $InitialVersion } | ConvertTo-Json | Set-Content -LiteralPath $state -Encoding UTF8
}
if (-not [System.Diagnostics.EventLog]::SourceExists('HeraldReleaseUpdate')) {
    New-EventLog -LogName Application -Source HeraldReleaseUpdate
}
$action = New-ScheduledTaskAction -Execute "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" `
    -WorkingDirectory $ops -Argument ('-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "{0}" -Python "{1}" -Root "{2}"' -f `
        (Join-Path $ops 'release-task.ps1'), $Python, $Root)
$trigger = New-ScheduledTaskTrigger -Once -At (Get-Date).AddMinutes(1) `
    -RepetitionInterval (New-TimeSpan -Minutes 15)
$settings = New-ScheduledTaskSettingsSet -StartWhenAvailable `
    -ExecutionTimeLimit (New-TimeSpan -Minutes 30) -MultipleInstances IgnoreNew
Register-ScheduledTask -TaskName HeraldReleaseUpdate -Action $action -Trigger $trigger `
    -Settings $settings -User SYSTEM -RunLevel Highest -Force | Out-Null
