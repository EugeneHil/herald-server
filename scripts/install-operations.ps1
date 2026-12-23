# Run in an elevated Windows PowerShell session to install the local tasks.
param(
    [Parameter(Mandatory = $true)][string]$Python,
    [string]$Root = 'C:\herald'
)

$ErrorActionPreference = 'Stop'
$Python = (Resolve-Path -LiteralPath $Python).Path
$Root = (Resolve-Path -LiteralPath $Root).Path
$ops = Join-Path $Root 'ops'
$backups = Join-Path $Root 'backups'
$releases = Join-Path $Root 'releases'
$config = Join-Path $Root 'config.json'
$database = Join-Path (Get-Content -LiteralPath $config -Raw | ConvertFrom-Json).dataDir 'herald.db'

foreach ($directory in @($ops, $backups, $releases)) {
    New-Item -ItemType Directory -Path $directory -Force | Out-Null
    icacls $directory /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "ACL setup failed: $directory" }
}
foreach ($script in @('backup.py', 'monitor.py', 'monitor-task.ps1')) {
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot $script) -Destination $ops
}

if (-not [System.Diagnostics.EventLog]::SourceExists('HeraldMonitor')) {
    New-EventLog -LogName Application -Source HeraldMonitor
}
$backupAction = New-ScheduledTaskAction -Execute $Python -WorkingDirectory $ops `
    -Argument ('-I -B "{0}" "{1}" "{2}" --include-files' -f (Join-Path $ops 'backup.py'), $database, $backups)
$backupTrigger = New-ScheduledTaskTrigger -Daily -At 3am
$backupSettings = New-ScheduledTaskSettingsSet -StartWhenAvailable `
    -ExecutionTimeLimit (New-TimeSpan -Minutes 30) -MultipleInstances IgnoreNew
Register-ScheduledTask -TaskName HeraldBackup -Action $backupAction -Trigger $backupTrigger `
    -Settings $backupSettings -User SYSTEM -RunLevel Highest -Force | Out-Null

$monitorAction = New-ScheduledTaskAction -Execute "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" `
    -WorkingDirectory $ops -Argument ('-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "{0}" -Python "{1}" -ConfigPath "{2}" -BackupDirectory "{3}"' -f `
        (Join-Path $ops 'monitor-task.ps1'), $Python, $config, $backups)
$monitorTrigger = New-ScheduledTaskTrigger -Once -At (Get-Date).AddMinutes(1) `
    -RepetitionInterval (New-TimeSpan -Minutes 5)
$monitorSettings = New-ScheduledTaskSettingsSet -StartWhenAvailable `
    -ExecutionTimeLimit (New-TimeSpan -Minutes 2) -MultipleInstances IgnoreNew
Register-ScheduledTask -TaskName HeraldMonitor -Action $monitorAction -Trigger $monitorTrigger `
    -Settings $monitorSettings -User SYSTEM -RunLevel Highest -Force | Out-Null
