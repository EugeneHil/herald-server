param(
    [Parameter(Mandatory = $true)][string]$Python,
    [Parameter(Mandatory = $true)][string]$Binary,
    [Parameter(Mandatory = $true)][string]$Output,
    [string]$Handoff
)
$ErrorActionPreference = 'Stop'
foreach ($name in @('HeraldAcceptanceSoak', 'HeraldAcceptanceSoakVerify')) {
    if ((Get-ScheduledTask -TaskName $name -ErrorAction SilentlyContinue).State -eq 'Running') {
        throw "$name is running."
    }
}
$Python = (Resolve-Path -LiteralPath $Python).Path
$Binary = (Resolve-Path -LiteralPath $Binary).Path
if (Test-Path -LiteralPath $Output) { throw 'Choose a new evidence directory.' }
New-Item -ItemType Directory -Path $Output | Out-Null
$Output = (Resolve-Path -LiteralPath $Output).Path
icacls $Output /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'Evidence ACL setup failed.' }
foreach ($script in @('audit.py', 'verify-soak.ps1')) {
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot $script) -Destination $Output
}
$action = New-ScheduledTaskAction -Execute $Python -WorkingDirectory $Output -Argument (
    '-B "{0}" soak --binary "{1}" --output "{2}"' -f (Join-Path $Output 'audit.py'), $Binary, $Output)
$settings = New-ScheduledTaskSettingsSet -ExecutionTimeLimit (New-TimeSpan -Hours 50) -MultipleInstances IgnoreNew
Register-ScheduledTask -TaskName HeraldAcceptanceSoak -Action $action -Settings $settings -User SYSTEM -RunLevel Highest -Force | Out-Null
$arguments = '-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "{0}" -Python "{1}" -Root "{2}"' -f (
    Join-Path $Output 'verify-soak.ps1'), $Python, $Output
if ($Handoff) {
    $Handoff = (Resolve-Path -LiteralPath $Handoff).Path
    $arguments += ' -Handoff "{0}"' -f $Handoff
}
$verifyAction = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument $arguments
$trigger = New-ScheduledTaskTrigger -Once -At (Get-Date).AddMinutes(5) -RepetitionInterval (New-TimeSpan -Minutes 15) -RepetitionDuration (New-TimeSpan -Hours 51)
$verifySettings = New-ScheduledTaskSettingsSet -ExecutionTimeLimit (New-TimeSpan -Minutes 2) -MultipleInstances IgnoreNew -StartWhenAvailable
Register-ScheduledTask -TaskName HeraldAcceptanceSoakVerify -Action $verifyAction -Trigger $trigger -Settings $verifySettings -User SYSTEM -RunLevel Highest -Force | Out-Null
Start-ScheduledTask -TaskName HeraldAcceptanceSoak
