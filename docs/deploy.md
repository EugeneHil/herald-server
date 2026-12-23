# Deploying herald-server to the VPS

Manual deploy (design spec 8, applied cut #1: tag-triggered CI deploy stays
roadmap). The VPS is a Windows Server machine that runs the **HeraldServer**
signaling Windows service (this repo) plus **coturn** (TURN relay). Configure
coturn initially using the TURN runbook
([docs/turn-setup.md](https://github.com/EugeneHil/herald-apple/blob/develop/docs/turn-setup.md)
in the herald-apple repo), then register it as the `HeraldTurn` service using
section 9. Both services start automatically and operate independently of RDP.

## 1. Prerequisites

- Windows Server 2022 or newer (the LNK-3 spike ran on Windows Server 2022)
  with the VS Build Tools (C++ workload, Windows SDK) and CMake >= 3.28 on
  PATH.
- Git.
- [NSSM 2.24-101-g897c7ad](https://nssm.cc/download), 64-bit, installed
  at `C:\Program Files\nssm\nssm.exe` (or pass the executable path as
  `-NssmPath`). It provides the Windows service entry point for the
  console server executable; see [ADR-0005](adr/0005-windows-service-wrapper.md).
- A vcpkg checkout, bootstrapped once:

  ```powershell
  git clone https://github.com/microsoft/vcpkg C:\vcpkg
  C:\vcpkg\bootstrap-vcpkg.bat
  setx /M VCPKG_ROOT C:\vcpkg
  ```

  Open a new terminal afterwards. The dependency manifest (vcpkg.json)
  resolves boost-beast, OpenSSL and SQLite3 on the first configure.

## 2. Get the code

```powershell
git clone https://github.com/EugeneHil/herald-server C:\herald-server
cd C:\herald-server
git submodule update --init --recursive
```

## 3. Configuration

Create the server config **outside the repo tree**, e.g.
`C:\herald\config.json`: it carries the TURN shared secret, and secrets do
not belong inside a git working tree even though `.gitignore` also lists
`config.json`, `server.crt` and `certs/` as a safety net. `deploy.ps1 -ConfigPath`
(step 5) accepts any path. Copy `config.example.json` as the starting point
and fill it in - note that the example's relative paths (`"dataDir": "data"`,
`"certFile": "certs/server.crt"`) only work for local runs from the repo
root; they are placeholders, not a deployable shape. The service has no
working directory of its own, so **every path in the deployed config must
be absolute** (forward slashes keep the JSON clean, as below);
spec 3 assumes no DNS domain in v0.1, so `publicHost` is the raw VPS IP
(self-signed cert + SPKI pinning make an IP as trustworthy as a name):

```json
{
  "port": 443,
  "dataDir": "C:/herald/data",
  "certFile": "C:/herald/certs/server.crt",
  "keyFile": "C:/herald/certs/server.key",
  "turnSecret": "<coturn's static-auth-secret, see below>",
  "publicHost": "<vps-public-ip>",
  "turnUris": ["turn:<vps-public-ip>:3478?transport=udp",
               "turn:<vps-public-ip>:3478?transport=tcp"]
}
```

If the intended signaling port is occupied, agree on an available TCP port
with the owner and use it in both the config and the signaling firewall rule
(step 6). Invite links take the host and port from this config.

**TURN shared secret - one source of truth.** `setup-turn.ps1` (TURN
runbook, section 2) generates a 32-byte hex `static-auth-secret` in coturn's
`turnserver.conf` on its first run and keeps it on reruns; it is never
printed. Copy **that same hex** into `config.json`'s "turnSecret" -
copy-paste only, never retype (Base64 look-alikes silently break the HMAC).
The secret never leaves the VPS (design spec 6). If you generate the secret
yourself instead, edit `turnserver.conf` and restart coturn so both sides
stay byte-identical.

## 4. Certificate (generated on the VPS)

The TLS key is generated **on the VPS and never leaves it** (design spec 6):

```powershell
.\build\windows\Release\herald-server.exe cert generate --out C:\herald\certs
```

(available after the first Release build: `cmake --preset windows` followed
by `cmake --build --preset windows`). This writes a self-signed
ECDSA P-256 pair - `server.crt` (world-readable) and `server.key`
(owner and LocalSystem access on Windows, mode 0600 on POSIX) - and prints
the SPKI pin, a public fingerprint that goes into
every join link. Regenerating replaces the pair and invalidates old pins.
Keep the cert pair next to the config, outside the repo tree
(`C:\herald\certs` above).

## 5. Build, install, start

```powershell
cd C:\herald-server
.\scripts\deploy.ps1 -ConfigPath C:\herald\config.json
```

The script configures the Release build, stops and waits for an existing
`HeraldServer` service before rebuilding its executable, and installs or
updates the service through NSSM (command line
`herald-server.exe --config C:\herald\config.json run`). It migrates old
direct registrations and preserves existing NSSM settings such as redirected
output. The Service Control Manager restarts the service after crashes
(5 s / 30 s / 60 s, counter reset daily). The script starts the service and
waits for `RUNNING`. Use the staged update procedure in section 10 for an
existing production installation: it keeps the running executable available
while the replacement is built and tested.

## 6. Firewall

The VPS keeps ports open for signaling and the TURN fallback (ADR-0001):

```powershell
New-NetFirewallRule -DisplayName "Herald signaling" -Direction Inbound -Protocol TCP -LocalPort 443 -Action Allow
New-NetFirewallRule -DisplayName "Herald TURN"       -Direction Inbound -Protocol UDP -LocalPort 3478 -Action Allow
New-NetFirewallRule -DisplayName "Herald TURN TCP"   -Direction Inbound -Protocol TCP -LocalPort 3478 -Action Allow
New-NetFirewallRule -DisplayName "Herald TURN relay" -Direction Inbound -Protocol UDP -LocalPort 49160-49200 -Action Allow
```

coturn's own port configuration must stay inside 49160-49200.

## 7. First invites

```powershell
.\build\windows\Release\herald-server.exe --config C:\herald\config.json invite create --user eugene
.\build\windows\Release\herald-server.exe --config C:\herald\config.json invite create --user tatsiana
```

The command prints the `herald://join?...` link with the certificate pin
(plus a terminal QR that v0.1 apps cannot scan - onboarding is paste-only,
plan cut #4). Copy the link **text** and paste it into the device's
onboarding field; each invite code is single-use and expires in 24 h. v0.1
allows one device per user (spec 4.5 - a new invite for the same username
revokes that user's old device), so create one invite per **user**: the
scenario needs two, `eugene` and `tatsiana` (see the v0.1 acceptance scenario,
[docs/e2e-checklist.md](e2e-checklist.md)).

## 8. Logs

The server writes structured lines to **stderr**: request lines
`addr method path status duration_ms` and short event lines
(`listening <bind:port>`). Per the design spec 6 it never logs tokens,
invite codes, Authorization values, message bodies, SDP or ICE credentials.

By default, the Windows service wrapper does not redirect stderr. For
diagnostics and the request-line evidence the e2e checklist (items 1, 7, 9)
needs, use an owner-configured NSSM output log or stop the service and run the
same command line in a console:

```powershell
sc.exe stop HeraldServer
.\build\windows\Release\herald-server.exe --config C:\herald\config.json run
```

(Capture the checklist log lines from this console while the scenario runs;
`sc.exe start HeraldServer` afterwards.) On the VPS, NSSM redirects stderr
and stdout to `C:\herald\logs\server.log` with 10 MiB rotation on restart.
Online rotation was disabled after a service-stop hang. The log directory
is restricted to Administrators and SYSTEM.

## 9. TURN service

Configure the relay once using the upstream runbook. Preserve `turnserver.conf`
and its existing secret. From an elevated PowerShell, with the console relay
process stopped, register the installed binary and working directory:

```powershell
$nssm = "$env:ProgramFiles\nssm\nssm.exe"
$turn = 'C:\herald-turn'
icacls $turn /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F'
& $nssm install HeraldTurn "$turn\turnserver.exe"
& $nssm set HeraldTurn AppDirectory $turn
& $nssm set HeraldTurn AppParameters '-c turnserver.conf'
& $nssm set HeraldTurn Start SERVICE_AUTO_START
& $nssm set HeraldTurn AppExit Default Suicide
& $nssm set HeraldTurn AppExit 0 Exit
sc.exe failure HeraldTurn reset= 86400 actions= restart/5000/restart/30000/restart/60000
Start-Service HeraldTurn
Get-Service HeraldTurn
Get-Process turnserver | Select-Object Id, SessionId
```

The coturn process must run in session 0. Check TCP and UDP port 3478 and run
the authenticated relay test in the TURN runbook. Avoid rerunning console
startup while the service is running.

## 10. Staged updates and rollback

The VPS keeps running releases under `C:\herald\releases` (Administrators and
SYSTEM only). Build the new checkout separately from the active executable,
then run the update script with the installed Python interpreter (standard
library only). Use this procedure for schema-compatible updates.

```powershell
cmake --preset windows
cmake --build --preset windows
ctest --preset windows
.\scripts\update-server.ps1 -ReleaseDirectory .\build\windows\Release -Python (Get-Command python).Source
```

The script copies the executable and DLLs to a new release directory, runs a
loopback smoke test against an isolated database, verifies an online SQLite
backup, switches the NSSM executable and checks the HTTPS response. If the
switch or health check fails, it restores the prior executable and verifies
health again. Existing releases stay available for rollback. Database schema
migrations require a separately reviewed recovery procedure.

## 11. Backups and health checks

Run the installation script in elevated Windows PowerShell after the services
are installed. It creates the protected directories, copies the scripts,
and registers the two scheduled tasks. Trigger `HeraldBackup` once before the
first monitor run.

```powershell
.\scripts\install-operations.ps1 -Python (Get-Command python).Source
Start-ScheduledTask HeraldBackup
```

On the VPS, `HeraldBackup` runs daily at 03:00 under SYSTEM and uses
`scripts/backup.py` to copy the WAL-mode database using SQLite's online
backup API. It checks integrity, reopens the standalone snapshot and copies
each committed upload, verifying its size and SHA-256 digest. Only a complete
bundle (`herald.db` and `files/`) is published under `C:\herald\backups`.
If TTL cleanup removes an upload during the copy, the backup retries once from
a fresh database snapshot. Investigate persistent missing or corrupt uploads.
Pre-update snapshots continue to cover the database alone. Backups are retained
for manual recovery, so periodically review disk usage and archive old bundles.
The backup directory is restricted to Administrators and SYSTEM. Host
configuration, certificates and off-host copies have separate recovery
requirements.

Restore a full bundle to a new, isolated data directory. The restore command
verifies upload contents and relocates database file paths before publication.
Open the restored database with `herald-server user list` and an isolated
configuration to exercise recovery. Avoid replacing the running database
during a drill.

```powershell
python -B scripts/backup.py C:\herald\backups\herald-<timestamp> C:\herald\restore-drill --restore
```

`HeraldMonitor` runs every five minutes under SYSTEM. It checks both Windows
services, the TLS certificate and expected unauthenticated HTTPS status, TCP
TURN connectivity, a UDP STUN binding response, disk space (5 GiB minimum),
and full backup freshness (30 hours maximum). The latest network and storage
probe results are written atomically to `C:\herald\ops\metrics.json`, with TLS
and TURN probe latency, disk free bytes, backup age and per-check status.
Failures appear as Application log events from `HeraldMonitor`, event ID 1001,
and a nonzero task result. Service failures are reported by the task before
network probes run.

```powershell
Get-Service HeraldServer, HeraldTurn
Get-ScheduledTaskInfo HeraldBackup
Get-ScheduledTaskInfo HeraldMonitor
Get-WinEvent -FilterHashtable @{LogName='Application'; ProviderName='HeraldMonitor'}
```

Run the smoke and load checks against an isolated temporary database:

```powershell
python -B scripts/smoke-server.py build/windows/Release/herald-server.exe --requests 2000
```

## 12. Release workflow

The `release` workflow builds the pinned Windows toolchain dependencies, runs
the native and operations tests, smoke-tests the packaged executable and
publishes a workflow artifact. A manual workflow dispatch or a pull request
changing the workflow exercises packaging without publishing. A version tag
(`vX.Y.Z`) must identify a commit on `main` for the publish job, which attaches
`herald-windows.zip` to the corresponding GitHub Release without overwriting
existing assets. Only the owner should create release tags.

For automated updates on the VPS, install the local scheduled task with the
last accepted release version (use the current release as the baseline):

```powershell
.\scripts\install-release-updates.ps1 -Python (Get-Command python).Source -InitialVersion v0.1.0
Start-ScheduledTask HeraldReleaseUpdate
```

The task polls the public GitHub release feed every 15 minutes. It accepts a
strictly newer stable release, verifies the asset size and GitHub's SHA-256
digest, and extracts only the executable and DLLs into a protected temporary
directory. A schema preflight opens a copy of the running database with the
candidate executable and rejects migration changes that need a separate
recovery plan. The existing update script smoke-tests the release, takes a
verified pre-update database snapshot, switches the NSSM service and rolls
back the executable if HTTPS health fails. The VPS needs no GitHub credentials
or remote CI runner.

The protected `C:\herald\ops\release-state.json` records the installed and
attempted versions. A failed or interrupted deployment blocks retrying that
version until reviewed, avoiding repeated service interruption. Inspect the
scheduled task result and `HeraldReleaseUpdate` Application log events before
clearing the attempted version. A newer stable release may be applied.

## 13. Pre-device acceptance exercises

The acceptance scripts use synthetic users and a separate loopback database.
Run the following from elevated PowerShell on the Windows VPS with the
packaged executable and DLLs available. Use a new protected evidence directory
for each exercise.

```powershell
$binary = 'C:\herald\releases\<release>\herald-server.exe'
$evidence = 'C:\herald\ops\acceptance-audit\<run>'
python -B scripts/acceptance/audit.py e2e --binary $binary --output "$evidence\e2e"
python -B scripts/acceptance/recovery.py --binary $binary --output "$evidence\recovery" --nssm 'C:\Program Files\nssm\nssm.exe' --turn-directory C:\herald-turn
python -B scripts/acceptance/production-turn-tcp.py --config C:\herald\config.json --client C:\herald-turn\turnutils_uclient.exe
```

The recovery drill creates two temporary NSSM services and removes them after
testing. The TURN instance uses loopback, a temporary authentication secret,
TCP-only listening and relay ports 49300–49339. Ensure those relay ports and
the temporary service names are available before running the drill.

Start the 48-hour soak with a new output directory. Copies of the runner and
verifier are protected by Administrators/SYSTEM ACLs and run under SYSTEM.
The scheduled verifier checks every 15 minutes and records the final outcome
in `soak-verification.json`. The optional `-Handoff` parameter appends the
verified outcome to an existing local Markdown report.

```powershell
.\scripts\acceptance\start-soak.ps1 -Python (Get-Command python).Source -Binary $binary -Output "$evidence\soak"
Get-ScheduledTask HeraldAcceptanceSoak, HeraldAcceptanceSoakVerify
Get-Content "$evidence\soak\soak-samples.jsonl" -Tail 1
```

For Apple-device acceptance, start diagnostic collection with an immediate
snapshot followed by five-minute samples for eight hours. Stop it after the
session to collect a final snapshot. Reports include service and process state,
monitor metrics, database sizes, normalized HTTP outcomes and TURN severity
counts. They are stored in the protected output directory.

```powershell
.\scripts\acceptance\device-diagnostics.ps1 -Output "$evidence\diagnostics"
.\scripts\acceptance\device-diagnostics.ps1 -Output "$evidence\diagnostics" -Stop
```

See [PHASE-B-HANDOFF.md](PHASE-B-HANDOFF.md) for the recorded VPS results.
