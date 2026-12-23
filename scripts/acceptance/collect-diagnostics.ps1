param(
    [ValidatePattern('^[a-zA-Z0-9_-]{1,48}$')][string]$Label='snapshot',
    [ValidateRange(1,1440)][int]$Minutes=30,
    [string]$Output = 'C:\herald\ops\acceptance-audit\diagnostics'
)
$ErrorActionPreference='Stop'
$root=$Output
New-Item -ItemType Directory -Force $root | Out-Null
$utc=[DateTime]::UtcNow
$folder=Join-Path $root ($utc.ToString('yyyyMMddTHHmmssfffZ')+'-'+$Label)
New-Item -ItemType Directory $folder | Out-Null
$since=(Get-Date).AddMinutes(-$Minutes)
$services=@(Get-CimInstance Win32_Service -Filter "Name='HeraldServer' OR Name='HeraldTurn'" |
    Select-Object Name,State,StartMode,ProcessId,ExitCode)
$processes=@(foreach($service in $services){
    Get-CimInstance Win32_Process -Filter ('ParentProcessId='+$service.ProcessId) |
        ForEach-Object {
            $p=Get-Process -Id $_.ProcessId -ErrorAction SilentlyContinue
            if ($p) {
                [pscustomobject]@{Service=$service.Name;Pid=$p.Id;Image=$p.Path;PrivateBytes=$p.PrivateMemorySize64;WorkingSet=$p.WorkingSet64;Handles=$p.HandleCount}
            }
        }
})
$tasks=@(Get-ScheduledTask -TaskName 'Herald*' | Get-ScheduledTaskInfo |
    Select-Object TaskName,LastRunTime,LastTaskResult,NextRunTime)
$network=@(Get-NetTCPConnection -State Listen -LocalPort 9444,3478 -ErrorAction SilentlyContinue |
    Select-Object LocalAddress,LocalPort,OwningProcess)
$udp=@(Get-NetUDPEndpoint -LocalPort 3478 -ErrorAction SilentlyContinue |
    Select-Object LocalAddress,LocalPort,OwningProcess)
$events=@(Get-WinEvent -FilterHashtable @{LogName='System';ProviderName='Service Control Manager';StartTime=$since} -ErrorAction SilentlyContinue |
    Where-Object {$_.Message -match 'Herald(Server|Turn)|Herald signaling server'} |
    Select-Object TimeCreated,Id,LevelDisplayName)
$monitorEvents=@(Get-WinEvent -FilterHashtable @{LogName='Application';ProviderName='HeraldMonitor';StartTime=$since} -ErrorAction SilentlyContinue |
    Select-Object TimeCreated,Id,LevelDisplayName)
$metrics=Get-Content C:\herald\ops\metrics.json -Raw | ConvertFrom-Json
$files=@(Get-ChildItem C:\herald\data -File -Filter 'herald.db*' | Select-Object Name,Length,LastWriteTimeUtc)
# Only record HTTP method, normalized route, and status. Exclude query strings and identifiers.
$http=@(Get-Content C:\herald\logs\server.log -Tail 5000 |
    ForEach-Object {
        if ($_ -match '(GET|POST|PUT|DELETE) (/api/v1/[^ ]+|/ws) (\d{3})') {
            $method=$Matches[1]; $route=$Matches[2].Split('?')[0]; $status=$Matches[3]
            $route=$route -replace '(/api/v1/files/)[^/]+','$1{id}' -replace '(/api/v1/calls/)[^/]+','$1{id}'
            [pscustomobject]@{Method=$method;Route=$route;Status=$status}
        }
    })
$turn=@(Get-Content C:\herald-turn\turn.log -Tail 2000 |
    ForEach-Object {
        if ($_ -match '\b(ERROR|WARNING)\b') { $Matches[1] }
    } | Group-Object | Select-Object Name,Count)
$binary=@($processes | Where-Object Service -eq 'HeraldServer' | ForEach-Object {
    Get-FileHash -LiteralPath $_.Image -Algorithm SHA256 | Select-Object Path,Hash
})
$report=[ordered]@{
    TimestampUtc=$utc.ToString('o'); Label=$Label; EventWindowMinutes=$Minutes
    Services=$services; Processes=$processes; ServerBinary=$binary; ScheduledTasks=$tasks
    TcpListeners=$network; UdpListeners=$udp; Monitor=$metrics; DatabaseFiles=$files
    ServiceEvents=$events; MonitorEvents=$monitorEvents
    HttpTailSummary=@($http | Group-Object Method,Route,Status | Select-Object Name,Count)
    TurnTailSeverity=$turn
}
$report | ConvertTo-Json -Depth 10 | Set-Content (Join-Path $folder 'diagnostics.json') -Encoding UTF8
Write-Output $folder
