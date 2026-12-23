param(
    [Parameter(Mandatory = $true)][string]$Candidate,
    [Parameter(Mandatory = $true)][scriptblock]$HealthCheck,
    [string]$ServiceName = 'HeraldServer',
    [string]$NssmPath = "$env:ProgramFiles\nssm\nssm.exe"
)

$ErrorActionPreference = 'Stop'
$Candidate = (Resolve-Path -LiteralPath $Candidate).Path
$key = "HKLM:\SYSTEM\CurrentControlSet\Services\$ServiceName\Parameters"
$previous = Get-ItemProperty -LiteralPath $key
if (-not $previous.Application -or -not $previous.AppDirectory) {
    throw 'Expected an existing NSSM-managed service.'
}
if ((Get-Service -Name $ServiceName).Status -ne 'Running') {
    throw 'Expected the previous service to be running.'
}

function Set-Application($Application, $Directory) {
    & $NssmPath set $ServiceName Application $Application
    if ($LASTEXITCODE -ne 0) { throw 'Failed to set NSSM Application.' }
    & $NssmPath set $ServiceName AppDirectory $Directory
    if ($LASTEXITCODE -ne 0) { throw 'Failed to set NSSM AppDirectory.' }
}

function Stop-CurrentService {
    Stop-Service -Name $ServiceName -NoWait
    (Get-Service -Name $ServiceName).WaitForStatus('Stopped', [TimeSpan]::FromSeconds(30))
}

function Start-CheckedService {
    Start-Service -Name $ServiceName
    (Get-Service -Name $ServiceName).WaitForStatus('Running', [TimeSpan]::FromSeconds(30))
    & $HealthCheck
}

try {
    Stop-CurrentService
    Set-Application $Candidate (Split-Path -Parent $Candidate)
    Start-CheckedService
} catch {
    $failure = $_
    try {
        Stop-CurrentService
        Set-Application $previous.Application $previous.AppDirectory
        Start-CheckedService
    } catch {
        throw "Update failed and rollback could not restore health: $($_.Exception.Message)"
    }
    throw "Update failed; previous version restored: $($failure.Exception.Message)"
}
