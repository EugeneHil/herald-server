# Herald Phase B — VPS handoff

Public repository copy. Host identifiers, certificate pin and account names are represented by placeholders. Earlier sections record historical deployment checkpoints; the most recent section reflects the current acceptance status.

Completed on 2026-12-23 (Windows Server 2022 VPS).

## Endpoint and certificate

- Public IP: `VPS_PUBLIC_IP`
- Signaling port: **9444/TCP** (owner-approved replacement for 443 in the original LNK-41 runbook; 443 is in use by `LinkedInRadarTest`).
- API base URL: `https://VPS_PUBLIC_IP:9444`
- SPKI SHA-256 pin: `SPKI_PIN`
- TURN: `turn:VPS_PUBLIC_IP:3478?transport=udp` and `turn:VPS_PUBLIC_IP:3478?transport=tcp`; relay UDP 49160–49200.

## Deployment state

- `herald-server` develop `0fa3429`, `herald-core` develop `64ff42e`, `herald-apple` develop `34e6402`; server core submodule is `64ff42e`.
- Server Release build succeeded; `ctest --preset windows`: 206/206 passed; `user list` exit 0.
- Repository: `<workspace>\linko-server`.
- Config: `C:\herald\config.json`; certificate: `C:\herald\certs\server.crt`; data: `C:\herald\data`. Private key and config have Administrators/SYSTEM-only ACLs.
- Visual Studio Build Tools 2022 MSVC 14.44 and SDK 10.0.26100 installed; CMake 3.31.12; vcpkg at `C:\vcpkg` pinned to `4702e381dbbd9b54d3f7e1eb565cd8981c1814cd`; `VCPKG_ROOT` machine environment configured. The installer reported a WebView2 component failure, but the verified Windows build and all tests succeeded.
- `HeraldServer` is a Windows service running through the already installed NSSM wrapper (`C:\Program Files\nssm\nssm.exe`). The direct `scripts/deploy.ps1` registration failed with SCM error 1053 because the server is a console executable. NSSM starts the Release binary with `--config C:\herald\config.json run`; SCM crash recovery is 5/30/60 seconds. Service log: `C:\herald\logs\server.log` (Administrators/SYSTEM-only ACL; 10 MiB rotation).
- For a future binary update, stop `HeraldServer`, build with `VCPKG_ROOT=C:\vcpkg`, and start `HeraldServer` again. Do not rerun the current unmodified `scripts/deploy.ps1`, which would replace the NSSM service registration.
- Firewall rule `Herald signaling` permits inbound TCP 9444; the service is listening on `0.0.0.0:9444`.
- coturn runs from `C:\herald-turn` through `setup-turn.ps1`; realm `herald`, tested 0% packet loss; keep the RDP session open. TCP/UDP 3478 are bound. The legacy `Linko TURN` firewall rules remain; spike TCP 9000 rule is disabled. No legacy service or shortcut referenced the old directory.
- Two single-use invites for `test-user-1` and `test-user-2` have been generated and their port and pin verified. The owner can copy them locally; no invite links are in this handoff. They expire 24 hours after issuance (2026-12-23 09:04:59 VPS local time).

## Verification on the VPS

`sc.exe query HeraldServer`:

```text
SERVICE_NAME: HeraldServer
        TYPE               : 10  WIN32_OWN_PROCESS
        STATE              : 4  RUNNING
        WIN32_EXIT_CODE    : 0  (0x0)
        SERVICE_EXIT_CODE  : 0  (0x0)
```

A TLS 1.3 handshake to the public IP on port 9444 from the VPS returned the expected SPKI pin. LinkedInRadarTest remains running on TCP 443.

## Mac-side follow-up

Verify external TCP/TLS reachability and the certificate pin using port 9444, for example:

```sh
openssl s_client -connect VPS_PUBLIC_IP:9444 </dev/null 2>/dev/null | openssl x509 -pubkey -noout | openssl pkey -pubin -outform DER | openssl dgst -sha256 -binary | openssl base64 -A
```

The result must match the pin above. External verification from the Mac is still pending. F1 and F8 from the 2026-12-22 rehearsal are fixed on `develop` (herald-apple #53 for F1, herald-server #39 for F8). The December 23 binary predates F8. See the [F8 deployment](#f8-deployment-and-verification) for the current VPS build.

## Follow-up repository fixes

Branch `fix/windows-vps-deployment`, commit `9b16634`, is published in `EugeneHil/herald-server`; PR: https://github.com/EugeneHil/herald-server/pull/32. The changes fix the deploy script's NSSM service registration and the Windows certificate key DACL. Local Release verification passed all 206 tests, deployment orchestration tests passed on PowerShell 5.1 and 7, and a separate loopback Windows service verified install/update/migration and TLS. The production VPS service has not been restarted or redeployed; it remains on port 9444 and uses its existing certificate and credentials. The fixed deployment script is now available on `develop`.

GitHub Actions: Windows, macOS, lint and gitleaks passed. Coverage was repeatedly cancelled while waiting for macOS ARM64 runner capacity, then completed successfully. All CI checks passed. PR #32 was squash-merged into `develop` at `e930a5b45166173b23c09d8f9109cb53053d7d77` on 2026-12-23. The VPS checkout is also at `develop` `e930a5b`. Production `HeraldServer` was checked again after the integration tests and was still running on TCP 9444.

## VPS operations follow-up (2026-12-23)

- [x] Persistent TURN: `HeraldTurn` is an automatic NSSM service in session 0, with SCM crash recovery. TCP and UDP port 3478 are bound. An authenticated TURN relay test delivered 40/40 packets with zero loss. The TURN directory is restricted to Administrators and SYSTEM.
- [x] SQLite backup: `HeraldBackup` runs daily at 03:00 as SYSTEM. `C:\herald\backups` is ACL-restricted. Online SQLite snapshots pass integrity checks and reopen independently; an isolated restore was opened successfully with the Herald CLI. Local snapshots cover SQLite only.
- [x] Integration: isolated packaged-binary registration, single-use invite rejection, auth, user search, TURN credentials and file transfer passed.
- [x] Monitoring: `HeraldMonitor` runs every five minutes as SYSTEM, checks both services, TLS/HTTPS, TURN TCP/STUN UDP, disk space and backup freshness. Failures are recorded in the Application log as `HeraldMonitor` event 1001. Both scheduled tasks last ran successfully.
- [x] Updates: staged immutable releases (`C:\herald\releases`), isolated smoke tests, verified pre-update database backups, HTTPS health checks and automatic executable rollback. A real separate NSSM test service restored its old executable and HTTPS health after an injected failure. An NSSM stop hang was resolved by terminating only the verified stopped-child wrapper and disabling online output rotation. Subsequent production deployment stopped and started normally. Rotation at startup remains configured.
- [x] Load and review: 2,000 authenticated requests with 16 workers passed; 474.9 requests/s, p50 33.1 ms, p95 43.1 ms. The review found concurrent file uploads could bypass the user quota. An isolated regression produced 201/201 before the fix and 201/507 afterward, with the rejected file removed. SQLite now enforces quota atomically with the insert. Release build and all 206 native tests plus operations tests passed.
- [x] Documentation and PRs: `herald-server` branch `chore/vps-operations` commit `b8bd2cc`, [PR #33](https://github.com/EugeneHil/herald-server/pull/33); `herald-apple` branch `docs/turn-service-runbook` commit `91839f5`, [PR #50](https://github.com/EugeneHil/herald-apple/pull/50). Both target develop and CI was queued at submission.

Production `HeraldServer` is running from `C:\herald\releases\20261223T121349743Z-ae9bb136\herald-server.exe` with the quota fix. Its previous release is `C:\herald\releases\20261223T120420039Z-6fa15cdd\herald-server.exe`. The existing certificate, TLS endpoint, credentials and database remain in use. For future updates use the staged update script in the new branch, after building and testing the candidate. Both services and the health probe were verified after deployment. Real Mac/iPhone acceptance remains pending.

CI follow-up (2026-12-23): repeated macOS runner queue cancellations were retried, then clang-tidy reported `performance-enum-size` for `AddFileResult`. Fixed in `760af26` by using `std::uint8_t`, reproduced and verified with local clang-tidy, rebuilt Windows Release, passed all 206 native tests and packaged smoke checks. GitHub CI and gitleaks passed on both final PR heads: server CI `51344027845`, gitleaks `51344027860`; Apple CI `51329336675`, gitleaks `51329336623`. Both PRs were squash-merged into `develop` with owner approval: server #33 `be3d57a0507516d77cab2f18fd5fe45368a1654d`, Apple #50 `244dcf79243197d7bd191486a413ab919a2b947d`. Local checkouts were fast-forwarded to those commits and are clean. The production binary remains the release deployed during the operations follow-up; the later enum-type adjustment is lint-only and the service was not restarted for it. The certificate SPKI pin was independently recalculated and matched the original pin.

## Autonomous audit and operations follow-up (2026-12-23)

- [x] Server: four reproduced regressions fixed (idle WebSocket close watchdog, future receipt suppression of reconnect backlog, cross-user message ID conflicts, peer close reason redaction). Windows Release build and all 209 CTest cases passed. PR [herald-server #35](https://github.com/EugeneHil/herald-server/pull/35), head `255ab31`, Windows CI passed; macOS checks pending. No production binary update.
- [x] Core: four reproduced malformed envelope and file manifest regressions fixed, Windows guard mock paths normalized. 94/94 native tests passed; guard suite 44 passed, 1 skipped. PR [herald-core #16](https://github.com/EugeneHil/herald-core/pull/16), head `d6f49c4`. Windows and lint CI passed; macOS/coverage pending.
- [x] Full backups: tested online database and committed upload bundle, size/digest checks, corrupt/missing file rejection, restore path relocation, and authenticated download from a restored isolated binary. Daily `HeraldBackup` now creates full bundles in the protected backup directory. Existing database snapshots remain available.
- [x] Monitoring: `HeraldMonitor` publishes `C:\herald\ops\metrics.json` with HTTPS/TURN latencies, free space and full backup freshness. Verified task completion and both production services running.
- [x] Release automation: local `HeraldReleaseUpdate` task polls public stable release assets every 15 minutes, verifies package integrity and archive names, checks schema compatibility on an isolated database copy, and uses the existing staged update and rollback script. Initial accepted version is `v0.1.0`. Poll and schema preflight passed. No newer release package existed, so no production deployment occurred. GitHub Actions package/publish workflow and operations changes are in PR [herald-server #34](https://github.com/EugeneHil/herald-server/pull/34), head `06dc3cd`. All 15 Python operations tests passed, including automatic retry after concurrent file expiry. Hosted release packaging (`51367400722`) and Windows CI (`51367400696`) passed on the final head; publishing was skipped as expected on a pull request.
- [x] Extended isolated load: 100,000 authenticated HTTPS requests, 16 workers, 357.0 req/s, p50 35.8 ms, p95 71.8 ms, approximately 280 seconds. Sampled test-server private memory 4.4–4.7 MiB and working set 12.5–12.6 MiB, 109 handles. Full backup restore and authenticated file download passed again. ReconnectStorm suites passed 20 consecutive repetitions each after the fix.
- [x] Apple static audit: PR [herald-apple #51](https://github.com/EugeneHil/herald-apple/pull/51), head `25e3902`. macOS RED run `51364105401` confirmed all three regressions (48 tests, 5 failed assertions on each platform). Fix covers completion of empty transfers, early acceptance, and overlapping send reservation/rollback. Green CI `51370298574` passed all checks. The full iOS/macOS job `158843645805` ran FileTransferTests and FileTransferMacTests with 49 tests and zero failures each. PR marked ready for review.
- [x] CI follow-up: server #34, server #35, Apple #51 and Core #16 all passed all CI checks and were merged with owner approval.
- [ ] Real Apple device acceptance and off-host backup destination remain owner-dependent.
- Review limit: additional HTTP boundary and connection-timeout hypotheses were not reproduced after an automatic safety review stopped that agent's further security testing. The four committed server fixes and ordinary packaged-binary load/reconnect tests were independently verified. Parse errors are returned to their originating WebSocket and are not written to the operational log in that call path.
- Server formatting and configured clang-tidy check families passed on Windows. The default Windows analyzer additionally reported an unchanged dead assignment at the end of `Store::migrate`; the PR description records that finding.
- Core macOS and coverage runner jobs were cancelled in queue and both were requeued on run `51363837274`; Windows and lint remained successful.
- Local release package creation was exercised with the built executable and three DLLs. The archive contained exactly the expected four files. The hosted release workflow packaging result is successful.
- CI follow-up: GitHub Windows and macOS native jobs passed for server #34, plus release packaging. Server #35 Windows passed. Core #16 Windows, lint and coverage passed. Apple #51 final head lint, tokens and gitleaks passed. Remaining macOS runner jobs were cancelled in queue and all four workflow runs were requeued. Apple helper reached its usage limit after pushing the fix, so the parent session now monitors its green CI directly.
- Core hosted coverage run `51363837274`, job `158822393900`, passed all 94 tests and reported 96.87% line coverage (90% gate) and 94.20% branch coverage. macOS native job still awaits a runner. Server #34 and #35 lint now passed on the retried jobs.
- Server #34 CI completed successfully on final head `06dc3cd`: Windows, macOS, lint, coverage (89.25% line, threshold 80%) and gitleaks. Release packaging also passed. Future tag publication and new production binary application remain unexercised until a release is issued.
- Apple #51 coverage job `158822334342` passed the 80% gate for all nine gated logic targets on fix head `25e3902`. Lint/tokens/gitleaks also passed. FileTransfer tests belong to the full macOS/iOS simulator battery, which was cancelled again in queue and has been requeued. Server #35 macOS/coverage and Core #16 macOS were also cancelled again and requeued; all other CI checks are green.
- Server #35 final CI completed successfully: Windows, macOS, lint, coverage (89.37% line, threshold 80%; all 209 tests) and gitleaks. Both server PRs are ready for owner review. Production monitoring, daily full backup and scheduled release polling have continued to return 0; both services are running.
- Apple #51 final green run `51370298574` verified 49 FileTransfer tests on iOS simulator and 49 on macOS, all passing; full test battery, coverage, lint, tokens and gitleaks all green, PR ready for review.
- Final state: server #34, #35 and Apple #51 all green. Core #16 code, tests, Windows CI, lint and macOS coverage are verified. The separate macOS Release job remains queued on run `51363837274` following repeated queue cancellations and retries; there is no outstanding observed code failure. All four PRs are open for owner review and no merges were performed.

## Owner-approved integration (2026-12-23)

- [x] Server #34 squash-merged into `develop` at `58d8e8f0f2a9e838a6386e6b13f6e3d055cdb785`; server #35 at `83a1aa164852f0774a34086d87ee153d456a07ad`. Both final heads had green CI.
- [x] Apple #51 squash-merged into `develop` at `16fb7a619bd4b27e652f3314a16993cce6f11019` with green CI. Both server and Apple local `develop` checkouts were fast-forwarded and clean.
- [x] Core #16: macOS Release job completed successfully after retries. All CI checks passed, and the owner-approved squash merge landed in `develop` at `36826115179be35cc068ed4d4cc0b5d11ac485a9`. The local `develop` checkout was fast-forwarded and its tree matches the tested PR head.
- [x] Combined server `develop` Release build passed all 209 CTest cases, 15 Python operations tests and the packaged-binary registration/upload/online-backup restore smoke test. Production executable was not redeployed.
- [x] Owner decided to postpone off-host backups. Local full backup and scheduled operations remain active.
- All four GitHub PRs were verified closed with `merged=true`. All three primary checkouts are clean and synchronized to `origin/develop`. Server and Apple still pin the previously approved Core submodule revision; no pin update or production binary rollout was requested in this integration step.

## Owner-approved production deployment (2026-12-23)

- [x] Deployed the tested `herald-server` `develop` build at `83a1aa164852f0774a34086d87ee153d456a07ad`, using its existing pinned Core submodule. The candidate matched the Windows Release build that passed all 209 CTest cases and operations tests after integration.
- [x] The schema compatibility preflight against an isolated live database snapshot passed. Verified full backup: `C:\herald\backups\herald-20261223T202352675732Z`; pre-update SQLite snapshot: `C:\herald\backups\herald-20261223T202401121583Z.db`.
- [x] The staged update script passed its packaged-binary registration, authentication, user discovery, TURN, file upload/download, concurrent quota and online backup restore smoke checks. NSSM switched successfully and the HTTPS health gate passed. Rollback was not required.
- [x] Active production binary: `C:\herald\releases\20261223T202357834Z-e7d866fb\herald-server.exe`. SHA-256 `EC187FC7DFF83B606D934F74E2E8EC78F07E609BEE59880DDFA13E76F3A0DCD5` matches the tested build. Previous release retained at `C:\herald\releases\20261223T121349743Z-ae9bb136`.
- [x] After deployment, HeraldServer and HeraldTurn were Running/Automatic. Signaling TCP 9444 and TURN TCP/UDP 3478 were bound. A TLS 1.3 handshake to the public endpoint from the VPS matched the original SPKI pin. Unauthenticated public HTTPS and WSS probes returned the expected 401. The authenticated TURN relay test delivered 80/80 packets with zero loss.
- [x] Fresh HeraldMonitor run returned 0 and wrote healthy metrics. Backup and release polling tasks also reported success. Real Mac/iPhone acceptance remains pending.

## Core submodule integration (owner requested, 2026-12-23)

- [x] Confirmed both server and Apple were still pinned to Core `64ff42e`. Updated each submodule to the merged Core `36826115179be35cc068ed4d4cc0b5d11ac485a9` on branch `chore/update-core-3682611` and synchronized pin comments.
- [x] Apple PR [#52](https://github.com/EugeneHil/herald-apple/pull/52), head `34eb1c5`, passed all CI checks in run `51435630438` and gitleaks; merged with owner approval.
- [x] Server local Release build and test passed against the new Core pin; PR #36 passed all hosted CI checks and gitleaks before merging.
- [x] Both PRs passed all CI checks and were merged. The new server Release was deployed using the verified staged update, and post-deployment checks passed.
- [x] Server local build with Core `3682611` passed 213/213 native tests, 15 Python operations tests and packaged-binary online backup restore smoke. Server PR [#36](https://github.com/EugeneHil/herald-server/pull/36), head `ff495cc`, is open for required green CI.
- Server #36 CI run `51436974411`: Windows, lint and gitleaks passed; macOS/coverage were cancelled waiting for runners and requeued. Apple #52 coverage, lint, tokens and gitleaks passed; full battery is running.
- [x] Apple #52 passed all CI checks (full iOS simulator/macOS, coverage, lint, tokens, gitleaks) and was squash-merged on `develop` at `ca14a54956bdd6b094a2467bdef7536956a6bd22`; local checkout fast-forwarded and its committed gitlink is `36826115179be35cc068ed4d4cc0b5d11ac485a9`. Server #36 Windows/lint/gitleaks passed; remaining macOS and coverage are requeued.
- Server #36 coverage passed; last macOS Release job was requeued after another cancellation and has now started. All other checks are green.
- [x] Server #36 final CI passed Windows, macOS, lint, coverage and gitleaks; merged into `develop` at `fcfbe92ca6dd4bb402e8d4aa6ddad02a00b90908`. Local `develop` fast-forwarded and its tree matched the tested PR head. Both consumer repositories now pin exactly `36826115179be35cc068ed4d4cc0b5d11ac485a9`.
- [x] Schema compatibility preflight and full backup `C:\herald\backups\herald-20261223T215124961504Z` passed. Verified pre-update SQLite backup `C:\herald\backups\herald-20261223T215131775880Z.db` created. Staged candidate smoke and service HTTPS gate passed.
- [x] Active VPS binary is `C:\herald\releases\20261223T215129177Z-4a595495\herald-server.exe`, SHA-256 `E963939A23CBDB30A4EB9D1E238BBE2651A675BCC47CE0DF8874C55276B50A2D`, matching the tested build with the new Core. Previous release `20261223T202357834Z-e7d866fb` remains available for rollback.
- [x] After deployment, both Herald services were Running/Automatic, TCP 9444 and TURN TCP/UDP 3478 bound. The public TLS 1.3 endpoint matched the original SPKI pin, unauthenticated WSS upgrade returned 401, and authenticated TURN relay delivered 80/80 packets with no loss. The fresh monitor task returned 0 and healthy metrics; backup and release poll also reported 0.
- Both PRs were verified closed with `merged=true`. All primary checkouts are clean. Off-host backups remain postponed; real-device Apple acceptance remains pending.

## Pre-device VPS acceptance follow-up (2026-12-23)

The acceptance harness uses the production Release executable with the approved Core pin and synthetic accounts in separate loopback databases. Evidence and reusable tools are in C:\herald\ops\acceptance-audit, protected by Administrators/SYSTEM ACLs. Production service PIDs and active binary hash were verified unchanged after the exercises.

- [x] Packaged-binary two-client E2E: two offline messages delivered in sequence, delivered/read watermarks forwarded, one further offline message survived a hard process kill and restart (0.505 s to HTTPS readiness), resending its existing ID returned the original sequence without redelivery, rejoining after acknowledgement produced no duplicate, and SQLite integrity and exact row count passed. Evidence: e2e-result.log.
- [x] 48-hour sustained stability (passed on rerun): the three-cycle pilot passed. HeraldAcceptanceSoak started as SYSTEM on 2026-12-23 at 22:11:37 UTC, with a separate Release process, fresh SQLite database, authenticated HTTPS, two new WebSocket clients, one stored/delivered/read message and SQLite integrity check per approximately 60-second cycle. Records private bytes, working set, handles and SQLite/WAL/SHM footprint in soak-samples.jsonl. Completion requires at least 48 hours, sufficient ordered samples, zero failed exchanges/integrity errors, less than 32 MiB private-memory growth, no more than 32 additional handles and SQLite footprint under 128 MiB. The runner automatically appends the final result to this handoff. HeraldAcceptanceSoakVerify independently checks the sample series, exit code, resource bounds and production service health every 15 minutes; it writes soak-verification.json and appends the verified final outcome. Expected completion around 2026-12-25 22:12 UTC, with verification at the next 15-minute interval. The test continues without an RDP session.
- [x] Abrupt service recovery: separate NSSM/SCM services configured with the production crash-recovery policy were exercised by terminating their verified child processes. Server SCM recovery took 7.98 s and preserved an unacknowledged message and SQLite integrity. TURN SCM recovery restored a relay-capable child in 18.42 s, including the subsequent relay test. Both temporary services were removed. The first isolated TURN attempt failed to load an absolute config path on the Windows coturn build; using the instance working directory and relative config resolved it. Evidence: recovery-result.log (server success on first line), turn-result.log and turn-tcp/service-verified.log.
- [x] TURN TCP fallback: isolated TURN bound to loopback with no-udp, unanswered UDP STUN probe, authenticated TCP relay 80/80 packets with zero loss both before and after the crash. The public production TURN endpoint also completed an authenticated 80/80 TCP relay with zero loss from the VPS. This covers server-side TCP fallback, while Apple ICE candidate selection from an external network is part of real-device acceptance. Evidence: turn-result.log, production-turn-result.log.
- [x] Apple-session diagnostics: tested manual and SYSTEM-scheduled snapshots of services, process metrics, active binary hash, task state, TCP/UDP listeners, monitor metrics, database sizes, SCM/monitor events, normalized HTTP method/route/status counts and TURN severity counts. No message bodies, authentication credentials, invitation codes or query strings are collected. Baseline, scheduled snapshots and session-end snapshot are in diagnostics/. To start an eight-hour collection (immediate snapshot then every five minutes), run C:\herald\ops\acceptance-audit\device-diagnostics.ps1 from elevated PowerShell. Use the same script with -Stop for a final snapshot and disable collection. HeraldDeviceDiagnostics is currently disabled after successful testing.

Post-test production health: HeraldServer and HeraldTurn remained Running/Automatic; the active executable SHA-256 matched E963939A23CBDB30A4EB9D1E238BBE2651A675BCC47CE0DF8874C55276B50A2D. Fresh HeraldMonitor returned 0 and healthy metrics. Repository checkouts were untouched by this operational follow-up.

### Repository integration verification (2026-12-23)

The acceptance scripts now live under scripts/acceptance. The executable-based
E2E, three-cycle soak pilot, Server SCM restart (7.77 s), TCP-only TURN relay
before and after restart (80/80 packets each, 16.40 s recovery with probe),
production TURN TCP relay, diagnostic collection and running-soak guard passed
again. The verifier's progress path passed on Windows PowerShell 5.1 and
PowerShell 7. The existing 48-hour run was left active; at 22:48 UTC it had
completed 38 successful exchanges and integrity checks, with 102 handles,
2,932,736 private bytes and a 1,013,336-byte SQLite footprint. These are interim
measurements. The final verified result will be recorded after the full run.

### Stability result (2026-12-24)

- [ ] **FAIL**. The December 23 run stopped after 5,993.21 seconds with 99 successful exchanges. Cycle 100 raised Missing msg.stored. Read-only SQLite integrity_check returned ok. Sequences 1 through 100 were stored and both receipt watermarks stopped at 99. The verifier reported healthy production services and exit code 1.
- Across 99 samples, private memory ranged from 2,846,720 to 3,051,520 bytes, working set from 5,754,880 to 11,952,128 bytes, handles stayed at 102 and SQLite including sidecars ranged from 238,776 to 2,278,176 bytes.
- The sender reconnect replays its own history. A separate 110-message replay reproduced the harness failure at its 100-frame limit. The client now waits up to ten seconds for the expected frame. The extended E2E passed locally. The full rerun is recorded below.

### Verified 48-hour rerun (December 24–26, 2026)

- [x] **PASS**. The corrected client completed 2,860 exchanges in 172,800.43 seconds, from 22:43:36 UTC on December 24 to 22:43:37 UTC on December 26. The task exited with code 0. All 2,860 samples were consecutive.
- Independent read-only SQLite verification returned integrity_check ok, 2,860 messages with sequences 1 through 2,860 and delivered and read watermarks both at 2,860. Production health passed and both services were running.
- Private memory ranged from 2,822,144 to 6,275,072 bytes. Working set ranged from 5,885,952 to 12,099,584 bytes. Handles stayed at 102. SQLite including sidecars ranged from 238,776 to 4,759,056 bytes.

## F8 deployment and verification

The VPS now runs Windows Release `e55b2f0` with the F8 upload fix
(`1056d0a`, [#39](https://github.com/EugeneHil/herald-server/pull/39)).
All 223 CTest cases and the local smoke test passed before deployment.
After restarting `HeraldServer`, the running executable matched the tested
build's SHA-256:

```text
34EC4364FD9E740D53BC75FB3F2A57E69BD69B16AA938B263953356F489EB649
```

**Production checks.** Both `HeraldServer` and `HeraldTurn` were running.
The public HTTPS endpoint on port 9444 returned the expected HTTP 401 for
an unauthenticated request. TLS 1.3 and the existing SPKI pin were verified.
The TURN probe received all 80 packets. The monitor reported healthy network
and storage checks, and the SQLite backup passed its integrity check.

**Isolated checks.** A separate instance of the deployed executable accepted
a 2 MiB upload. The downloaded file matched the original SHA-256. Message
delivery after restart, receipts and duplicate suppression also passed.

**Pending acceptance.** Verify the TLS pin from the Mac and run the Apple
checklist on Mac and iPhone. For item 7, send a 2 MiB file through the VPS
while the iPhone app is closed, then reopen it and verify the download.
Off-host backup storage remains pending.
