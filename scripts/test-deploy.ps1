# Exercise the deployment orchestration without building or touching Windows services.
$ErrorActionPreference = 'Stop'

$testRoot = Join-Path ([IO.Path]::GetTempPath()) ('herald-deploy-' + [Guid]::NewGuid())
$repo = Join-Path $testRoot 'repo with spaces'
$binary = Join-Path $repo 'build\windows\Release\herald-server.exe'
$config = Join-Path $testRoot 'config with spaces.json'
$nssm = Join-Path $testRoot 'nssm.ps1'
$global:heraldDeployTestEvents = [System.Collections.Generic.List[string]]::new()
$global:heraldDeployTestService = $null
$global:heraldDeployTestManaged = $false

function cmake {
    $global:heraldDeployTestEvents.Add("cmake $args")
    $global:LASTEXITCODE = 0
}

function Get-Service {
    [CmdletBinding()]
    param([string]$Name)
    $global:heraldDeployTestService
}

function Stop-Service {
    param($InputObject)
    $global:heraldDeployTestEvents.Add('stop')
    $InputObject.Status = 'Stopped'
}

function Start-Service {
    param([string]$Name)
    $global:heraldDeployTestEvents.Add('start')
    $global:heraldDeployTestService.Status = 'Running'
}

function sc.exe {
    $global:heraldDeployTestEvents.Add("sc $args")
    if ($args[0] -eq 'delete') { $global:heraldDeployTestService = $null }
    $global:LASTEXITCODE = 0
}

function Get-ItemPropertyValue {
    [CmdletBinding()]
    param([string]$LiteralPath, [string]$Name)
    if ($global:heraldDeployTestManaged) { $binary }
}

function New-ItemProperty {
    param([string]$LiteralPath, [string]$Name, [string]$PropertyType, [string]$Value, [switch]$Force)
    $global:heraldDeployTestEvents.Add("registry $Name $Value")
}

function New-TestService([string]$Status) {
    $object = [pscustomobject]@{ Status = $Status }
    $object | Add-Member ScriptMethod WaitForStatus {
        param($Expected, $Timeout)
        if ($this.Status -ne $Expected) { throw "Unexpected service state: $($this.Status)" }
    }
    $object | Add-Member ScriptMethod Dispose {}
    return $object
}

function Assert-Event([string]$Expected) {
    if (-not $global:heraldDeployTestEvents.Contains($Expected)) {
        throw "Missing event '$Expected'. Actual events: $($global:heraldDeployTestEvents -join '; ')"
    }
}

try {
    New-Item -ItemType Directory -Path (Split-Path -Parent $binary) -Force | Out-Null
    New-Item -ItemType File -Path $binary, $config | Out-Null
    @'
if ($args[0] -eq 'version') {
    'NSSM 2.24-101-g897c7ad 64-bit 2017-04-26'
} else {
    $global:heraldDeployTestEvents.Add("nssm $args")
    if ($args[0] -eq 'install') {
        $global:heraldDeployTestService = New-TestService 'Stopped'
        $global:heraldDeployTestManaged = $true
    }
}
$global:LASTEXITCODE = 0
'@ | Set-Content -LiteralPath $nssm

    $originalVcpkgRoot = $env:VCPKG_ROOT
    $env:VCPKG_ROOT = $testRoot
    $deploy = Join-Path $PSScriptRoot 'deploy.ps1'

    & $deploy -RepoRoot $repo -ServiceName HeraldDeployTest -ConfigPath $config -NssmPath $nssm
    Assert-Event "nssm install HeraldDeployTest $binary"
    Assert-Event 'sc config HeraldDeployTest DisplayName= Herald signaling server (HeraldDeployTest)'
    Assert-Event "registry AppParameters --config `"$config`" run"
    Assert-Event 'nssm set HeraldDeployTest AppExit Default Suicide'
    Assert-Event 'sc failure HeraldDeployTest reset= 86400 actions= restart/5000/restart/30000/restart/60000'
    Assert-Event 'start'

    $global:heraldDeployTestService = New-TestService 'Running'
    $global:heraldDeployTestEvents.Clear()
    & $deploy -RepoRoot $repo -ServiceName HeraldDeployTest -ConfigPath $config -NssmPath $nssm
    Assert-Event 'stop'
    Assert-Event 'cmake --build --preset windows'
    if ($global:heraldDeployTestEvents.IndexOf('stop') -gt $global:heraldDeployTestEvents.IndexOf('cmake --build --preset windows')) {
        throw 'Redeployment must stop the running service before rebuilding its executable.'
    }
    if ($global:heraldDeployTestEvents | Where-Object { $_ -like 'sc delete *' -or $_ -like 'nssm install *' }) {
        throw 'Redeployment must preserve the existing service registration.'
    }
    Assert-Event 'start'

    $global:heraldDeployTestService = New-TestService 'Running'
    $global:heraldDeployTestManaged = $false
    $global:heraldDeployTestEvents.Clear()
    & $deploy -RepoRoot $repo -ServiceName HeraldDeployTest -ConfigPath $config -NssmPath $nssm
    Assert-Event 'sc delete HeraldDeployTest'
    Assert-Event "nssm install HeraldDeployTest $binary"
    Assert-Event 'start'
    'Deployment orchestration tests passed.'
} finally {
    $env:VCPKG_ROOT = $originalVcpkgRoot
    if ((Test-Path -LiteralPath $testRoot) -and (Resolve-Path -LiteralPath $testRoot).Path -eq $testRoot) {
        Remove-Item -LiteralPath $testRoot -Recurse -Force
    }
    Remove-Variable heraldDeployTestEvents, heraldDeployTestService, heraldDeployTestManaged -Scope Global -ErrorAction SilentlyContinue
}
