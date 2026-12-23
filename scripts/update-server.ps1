# Stage a built Release, smoke-test it, back up SQLite, and switch the service.
# Release binaries are immutable so the previous version remains available.
param(
    [Parameter(Mandatory = $true)][string]$ReleaseDirectory,
    [Parameter(Mandatory = $true)][string]$Python,
    [string]$ConfigPath = 'C:\herald\config.json',
    [string]$BackupDirectory = 'C:\herald\backups',
    [string]$ReleasesDirectory = 'C:\herald\releases',
    [string]$ServiceName = 'HeraldServer',
    [string]$NssmPath = "$env:ProgramFiles\nssm\nssm.exe"
)

$ErrorActionPreference = 'Stop'
$source = (Resolve-Path -LiteralPath $ReleaseDirectory).Path
$releases = (Resolve-Path -LiteralPath $ReleasesDirectory).Path
$staged = Join-Path $releases ([DateTime]::UtcNow.ToString('yyyyMMddTHHmmssfffZ') + '-' + [Guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Path $staged | Out-Null
Copy-Item -LiteralPath (Join-Path $source 'herald-server.exe') -Destination $staged
Get-ChildItem -LiteralPath $source -Filter '*.dll' -File | Copy-Item -Destination $staged
$candidate = Join-Path $staged 'herald-server.exe'

& $Python -I -B "$PSScriptRoot\smoke-server.py" $candidate
if ($LASTEXITCODE -ne 0) { throw 'Candidate smoke test failed.' }
$config = Get-Content -LiteralPath $ConfigPath -Raw | ConvertFrom-Json
& $Python -I -B "$PSScriptRoot\backup.py" (Join-Path $config.dataDir 'herald.db') $BackupDirectory
if ($LASTEXITCODE -ne 0) { throw 'Pre-update database backup failed.' }

$health = {
    $deadline = [DateTime]::UtcNow.AddSeconds(15)
    do {
        & $Python -I -B "$PSScriptRoot\monitor.py" $ConfigPath $BackupDirectory --https-only
        if ($LASTEXITCODE -eq 0) { return }
        Start-Sleep -Milliseconds 500
    } while ([DateTime]::UtcNow -lt $deadline)
    throw 'Service HTTPS health check failed.'
}.GetNewClosure()
& "$PSScriptRoot\switch-service.ps1" -Candidate $candidate -ServiceName $ServiceName `
    -NssmPath $NssmPath -HealthCheck $health
Write-Output "Active release: $staged"
