param(
    [Parameter(Mandatory = $true)][string]$Python,
    [string]$Root = 'C:\herald'
)

$ErrorActionPreference = 'Stop'
try {
    & $Python -I -B "$PSScriptRoot\release_update.py" (Join-Path $PSScriptRoot 'release-state.json') --root $Root
    if ($LASTEXITCODE -ne 0) { throw 'Release polling or deployment failed. Inspect release-state.json and service health.' }
} catch {
    Write-EventLog -LogName Application -Source HeraldReleaseUpdate -EventId 1002 `
        -EntryType Error -Message $_.Exception.Message
    throw
}
