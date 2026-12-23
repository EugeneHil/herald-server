param([Parameter(Mandatory = $true)][string]$Python, [string]$Root = $PSScriptRoot, [string]$Handoff)
$ErrorActionPreference='Stop'
$resultPath=Join-Path $root 'soak-result.json'
$samplesPath=Join-Path $root 'soak-samples.jsonl'
$task=Get-ScheduledTask HeraldAcceptanceSoak
$info=Get-ScheduledTaskInfo HeraldAcceptanceSoak
$samples=@(if (Test-Path -LiteralPath $samplesPath) {
    Get-Content $samplesPath | ForEach-Object { $_ | ConvertFrom-Json }
})
$lastAge=[double]::PositiveInfinity
if ($samples.Count -gt 0) {
    $latest=$samples[-1]
    $sampleTime = if ($latest.timestamp -is [DateTime]) {
        [DateTimeOffset]$latest.timestamp
    } else {
        [DateTimeOffset]::Parse($latest.timestamp, [Globalization.CultureInfo]::InvariantCulture)
    }
    $lastAge=([DateTimeOffset]::UtcNow - $sampleTime).TotalSeconds
}
if ($task.State -eq 'Running' -and -not (Test-Path $resultPath)) {
    if ($lastAge -gt 300) {
        Add-Content (Join-Path $root 'soak-verifier.log') ("{0:o} STALE sample for {1:n0}s" -f [DateTimeOffset]::UtcNow,$lastAge)
        throw 'No new soak sample in five minutes'
    }
    Add-Content (Join-Path $root 'soak-verifier.log') ("{0:o} RUNNING samples={1} last_age_s={2:n0}" -f [DateTimeOffset]::UtcNow,$samples.Count,$lastAge)
    return
}
if ($task.State -eq 'Running') { return }
$pass=$false
$reason='No final result was written.'
if ((Test-Path $resultPath) -and $samples.Count -gt 0) {
    $result=Get-Content $resultPath -Raw | ConvertFrom-Json
    $first=$samples[0]
    $bytesMax=($samples | Measure-Object PrivateMemorySize64 -Maximum).Maximum
    $handlesMax=($samples | Measure-Object HandleCount -Maximum).Maximum
    $sqliteMax=($samples | Measure-Object sqlite_bytes -Maximum).Maximum
    $expected=0
    $orderOk=$true
    foreach($sample in $samples){
        $expected++
        if($sample.messages -ne $expected){$orderOk=$false}
    }
    $pass=($info.LastTaskResult -eq 0 -and $result.status -eq 'PASS' -and $result.elapsed_seconds -ge 172800 -and
        $result.samples -eq $samples.Count -and $result.messages -eq $samples.Count -and
        $samples.Count -ge 2785 -and $orderOk -and $bytesMax -lt ($first.PrivateMemorySize64+32MB) -and
        $handlesMax -le ($first.HandleCount+32) -and $sqliteMax -lt 128MB)
    $databaseOK=$false
    if ($pass) {
       $check="import sqlite3,sys; c=sqlite3.connect(sys.argv[1]); n=int(sys.argv[2]); assert c.execute('pragma integrity_check').fetchone()==('ok',); assert c.execute('select count(*),min(seq),max(seq) from messages').fetchone()==(n,1,n); assert c.execute('select count(*) from receipts where delivered_upto=? and read_upto=?',(n,n)).fetchone()==(1,)"
        & $python -B -c $check (Join-Path $result.root 'data\herald.db') $result.messages
        $databaseOK=($LASTEXITCODE -eq 0)
        $pass=$pass -and $databaseOK
    }
    $reason="Database independently verified=$databaseOK; Result=$($result.status); samples=$($samples.Count); elapsed=$($result.elapsed_seconds)s; private_max=$bytesMax; handles_max=$handlesMax; sqlite_max=$sqliteMax; ordered_samples=$orderOk; task_exit=$($info.LastTaskResult)."
}
$monitor=Get-Content 'C:\herald\ops\metrics.json' -Raw | ConvertFrom-Json
$services=Get-Service HeraldServer,HeraldTurn
$healthy=$monitor.healthy -and @($services | Where-Object Status -ne 'Running').Count -eq 0
$report=[ordered]@{TimeUtc=[DateTimeOffset]::UtcNow.ToString('o');SoakPassed=$pass;Evidence=$reason;ProductionHealthy=$healthy}
$report | ConvertTo-Json | Set-Content (Join-Path $root 'soak-verification.json') -Encoding UTF8
$status=if($pass -and $healthy){'PASS'}else{'FAIL'}
if ($Handoff) { Add-Content $Handoff @('', '### Independent scheduled soak verification', '', "- $status. $reason Production health=$healthy. Evidence: soak-verification.json.", '')
if ($status -eq 'PASS') {
    $text=Get-Content $handoff -Raw
    $text=$text.Replace('- [ ] 48-hour sustained stability:', '- [x] 48-hour sustained stability:')
    Set-Content -LiteralPath $handoff -Value $text -Encoding UTF8
}
}
Disable-ScheduledTask HeraldAcceptanceSoakVerify | Out-Null
if ($status -ne 'PASS') { throw 'Soak or production health verification failed' }
