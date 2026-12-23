# Deploying herald-server to the VPS

Manual deploy (design spec 8, applied cut #1: tag-triggered CI deploy stays
roadmap). The VPS is a Windows Server machine that runs the **HeraldServer**
signaling Windows service (this repo) plus **coturn** (TURN relay). In v0.1
coturn is started by hand from an open RDP/SSH session per the TURN runbook
([docs/turn-setup.md](https://github.com/EugeneHil/herald-apple/blob/develop/docs/turn-setup.md)
in the herald-apple repo); it is not registered as a Windows service yet, so
it dies with that session - keeping the session open is part of running the
scenario. Registering coturn as a proper service (spec 8's "server and TURN
registered as Windows services") stays roadmap. Nothing in this runbook
auto-touches the VPS - the steps are executed together with the owner.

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
waits for `RUNNING`. Re-run it after every `git pull` + `git submodule update`
to update. If configuration succeeds but the build fails, the existing service
remains stopped and can be restarted after addressing the build error.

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
`sc.exe start HeraldServer` afterwards.) Durable file logging stays roadmap
(spec 8 cut #1).
