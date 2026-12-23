# Exercise the switch and rollback with a mocked service and NSSM.
$ErrorActionPreference = 'Stop'
$global:heraldSwitchApp = 'old.exe'
$global:heraldSwitchDirectory = 'old'
$global:heraldSwitchStatus = 'Running'
function Get-ItemProperty {
    param($LiteralPath)
    [pscustomobject]@{ Application = $global:heraldSwitchApp; AppDirectory = $global:heraldSwitchDirectory }
}
function Get-Service {
    param($Name)
    $object = [pscustomobject]@{ Status = $global:heraldSwitchStatus }
    $object | Add-Member ScriptMethod WaitForStatus {
        param($Expected, $Timeout)
        if ($global:heraldSwitchStatus -ne $Expected) { throw 'Unexpected service state' }
    }
    $object
}
function Stop-Service { param($Name, [switch]$NoWait) $global:heraldSwitchStatus = 'Stopped' }
function Start-Service { param($Name) $global:heraldSwitchStatus = 'Running' }
function fake-nssm {
    param($command, $name, $property, $value)
    if ($property -eq 'Application') { $global:heraldSwitchApp = $value }
    if ($property -eq 'AppDirectory') { $global:heraldSwitchDirectory = $value }
    $global:LASTEXITCODE = 0
}
$switch = Join-Path $PSScriptRoot 'switch-service.ps1'
$candidate = Join-Path $PSScriptRoot 'switch-service.ps1'
$failed = $false
try {
    & $switch -Candidate $candidate -ServiceName TestHerald -NssmPath fake-nssm -HealthCheck {
        if ($global:heraldSwitchApp -ne 'old.exe') { throw 'candidate unhealthy' }
    }
} catch {
    $failed = $_.Exception.Message -match 'candidate unhealthy'
}
if (-not $failed -or $global:heraldSwitchApp -ne 'old.exe' -or $global:heraldSwitchStatus -ne 'Running') {
    throw 'Failed switch did not restore the previous running service'
}
& $switch -Candidate $candidate -ServiceName TestHerald -NssmPath fake-nssm -HealthCheck {}
if ($global:heraldSwitchApp -ne $candidate -or $global:heraldSwitchStatus -ne 'Running') {
    throw 'Healthy candidate did not become the running service'
}
'Service switch and rollback tests passed'
