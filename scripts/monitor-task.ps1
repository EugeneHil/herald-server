param(
    [Parameter(Mandatory = $true)][string]$Python,
    [string]$ConfigPath = 'C:\herald\config.json',
    [string]$BackupDirectory = 'C:\herald\backups'
)

$ErrorActionPreference = 'Stop'
try {
    foreach ($name in @('HeraldServer', 'HeraldTurn')) {
        if ((Get-Service -Name $name).Status -ne 'Running') {
            throw "Service $name is not running."
        }
    }
    & $Python -I -B "$PSScriptRoot\monitor.py" $ConfigPath $BackupDirectory `
        --require-files --metrics (Join-Path $PSScriptRoot 'metrics.json')
    if ($LASTEXITCODE -ne 0) { throw 'Herald network or storage health check failed.' }
} catch {
    Write-EventLog -LogName Application -Source HeraldMonitor -EventId 1001 `
        -EntryType Error -Message $_.Exception.Message
    throw
}
