# VPS deploy script (Plan 3 Task 10, spec 8 with the manual-deploy cut).
# Runs ON the VPS: builds herald-server and (re)installs the HeraldServer
# Windows service. Paths and service configuration only - secrets (the TLS
# key, the TURN secret) live in the VPS's own config.json and certs
# directory and never appear here; see docs/deploy.md.
param(
    [string]$RepoRoot = (Resolve-Path "$PSScriptRoot\..").Path,
    [string]$ServiceName = "HeraldServer",
    [string]$ConfigPath = "$RepoRoot\config.json",
    [string]$NssmPath = "$env:ProgramFiles\nssm\nssm.exe"
)

$ErrorActionPreference = "Stop"

if (-not $env:VCPKG_ROOT) {
    throw "VCPKG_ROOT must point at your vcpkg checkout (docs/deploy.md)."
}
if (-not (Test-Path -LiteralPath $NssmPath -PathType Leaf)) {
    throw "Install NSSM 2.24-101-g897c7ad (docs/deploy.md) or specify -NssmPath."
}
$NssmPath = (Resolve-Path -LiteralPath $NssmPath).Path
$version = & $NssmPath version
if ($LASTEXITCODE -ne 0 -or $version -notmatch '^NSSM 2\.24-101-g897c7ad\b') {
    throw "Expected NSSM 2.24-101-g897c7ad (docs/deploy.md)."
}
$RepoRoot = (Resolve-Path -LiteralPath $RepoRoot).Path
$ConfigPath = (Resolve-Path -LiteralPath $ConfigPath).Path

Push-Location $RepoRoot
try {
    # 1. Build (Release). Manifest-mode vcpkg resolves boost-beast, openssl
    #    and sqlite3 from vcpkg.json on the first configure.
    cmake --preset windows
    if ($LASTEXITCODE -ne 0) { throw "cmake configure failed ($LASTEXITCODE)" }

    # Windows locks the running executable. Stop the service and wait for
    # its process to exit before relinking the binary.
    $service = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
    $hadService = $null -ne $service
    if ($hadService) {
        try {
            if ($service.Status -ne 'Stopped') {
                Stop-Service -InputObject $service
                $service.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(30))
            }
        } finally {
            $service.Dispose()
        }
    }
    cmake --build --preset windows
    if ($LASTEXITCODE -ne 0) { throw "cmake build failed ($LASTEXITCODE)" }

    $binary = Join-Path $RepoRoot "build\windows\Release\herald-server.exe"
    if (-not (Test-Path $binary)) {
        throw "built binary not found: $binary"
    }

    # 2. The CLI runs in a console and cannot register directly with the
    #    Service Control Manager. NSSM supplies the Windows service entry
    #    point. Migrate old direct registrations only; keep existing NSSM
    #    registrations (including any locally configured output logging).
    $parametersKey = "HKLM:\SYSTEM\CurrentControlSet\Services\$ServiceName\Parameters"
    $registeredApp = Get-ItemPropertyValue -LiteralPath $parametersKey `
        -Name Application -ErrorAction SilentlyContinue
    if ($hadService -and -not $registeredApp) {
        sc.exe delete $ServiceName
        if ($LASTEXITCODE -ne 0) { throw "sc.exe delete failed ($LASTEXITCODE)" }
    }
    if (-not $hadService -or -not $registeredApp) {
        & $NssmPath install $ServiceName $binary
        if ($LASTEXITCODE -ne 0) { throw "NSSM install failed ($LASTEXITCODE)" }
    }

    # NSSM can resolve a service using its display name. Keep custom service
    # names distinguishable from the default HeraldServer registration.
    $displayName = 'Herald signaling server'
    if ($ServiceName -ne 'HeraldServer') {
        $displayName += " ($ServiceName)"
    }
    sc.exe config $ServiceName DisplayName= $displayName
    if ($LASTEXITCODE -ne 0) { throw "sc.exe config failed ($LASTEXITCODE)" }

    $settings = @(
        @('Application', $binary),
        @('AppDirectory', (Split-Path -Parent $binary)),
        @('Start', 'SERVICE_AUTO_START'),
        @('AppExit', 'Default', 'Suicide'),
        @('AppExit', '0', 'Exit')
    )
    foreach ($setting in $settings) {
        & $NssmPath set $ServiceName @setting
        if ($LASTEXITCODE -ne 0) { throw "NSSM set $($setting[0]) failed ($LASTEXITCODE)" }
    }
    # Use NSSM's registry setting so the embedded quotes around a config
    # path containing spaces survive Windows PowerShell's native argument
    # parsing as well as PowerShell 7's.
    New-ItemProperty -LiteralPath $parametersKey -Name AppParameters `
        -PropertyType ExpandString -Value ('--config "' + $ConfigPath + '" run') `
        -Force | Out-Null

    # 3. Restart on crash: after 5 s, 30 s and 60 s; the failure counter
    #    resets after a day.
    sc.exe failure $ServiceName reset= 86400 `
        actions= restart/5000/restart/30000/restart/60000
    if ($LASTEXITCODE -ne 0) { throw "sc.exe failure failed ($LASTEXITCODE)" }

    Start-Service -Name $ServiceName
    $service = Get-Service -Name $ServiceName
    try {
        $service.WaitForStatus('Running', [TimeSpan]::FromSeconds(30))
    } finally {
        $service.Dispose()
    }
    sc.exe query $ServiceName
    if ($LASTEXITCODE -ne 0) { throw "sc.exe query failed ($LASTEXITCODE)" }
} finally {
    Pop-Location
}
