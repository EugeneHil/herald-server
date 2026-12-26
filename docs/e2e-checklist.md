# Server-side e2e checklist

The server-side rows of the v0.1 acceptance scenario (design spec 10, items
1, 2, 7, 8, 9). Device-side steps live with the apps; this page is what the
VPS owner verifies while the scenario runs. The full scenario runs before
every release.

Log evidence (items 1, 7, 9): the VPS NSSM service redirects stderr to
`C:\herald\logs\server.log` (docs/deploy.md section 8). Use the matching
request lines from that log while the scenario runs.

> **Rehearsal outcomes (owner-led, 2026-12-22, against a local server; run
> notes with file/line pointers in the rehearsal evidence).** Item 1's rows
> were seen live (`register 201`, prefix search 200). Item 2's rows passed in
> the reconnect form; in the relaunch form the app lost the connect-time
> backlog (its startup window, fixed in herald-apple). Item 7 failed above
> 1 MiB: the listener applied Boost.Beast's header-time body limit (default
> 1 MiB) before the route's 100 MB cap could answer — uploads of 1 MiB + 1
> byte dropped the connection in ~2 ms with no response and no log line
> (bisected on a scratch instance). Fixed by #39: no body limit at header
> time, the route caps installed before any body octet, and oversized
> bodies (uploads and ordinary routes) answered and logged instead of
> dropped. The registration half of the rehearsal's invite finding (a
> trailing newline in a pasted code answered `403 invalid_invite`) is fixed
> by #41. The rows stay unticked until a re-verified run ticks them.

## Item 1 - Setup

- [ ] `invite create` ran twice on the VPS - one invite per user, not per
      device (v0.1 allows one device per user) - and each link was pasted on
      exactly one device (docs/deploy.md step 7; onboarding is paste-only in
      v0.1, the terminal QR is decorative).
- [ ] Both registrations show up in the server log as
      `POST /api/v1/register 201` request lines (the handler answers
      201 Created).
- [ ] `herald-server user list` prints both usernames (`eugene`, `tatsiana`).
- [ ] Each device finds the other through user search
      (`GET /api/v1/users?prefix=... 200` request lines).

## Item 2 - Offline delivery

- [ ] With the iPhone app closed, the Mac's two messages produce no client
      errors on send (envelopes accepted over `/ws`).
- [ ] On the iPhone's reconnect the backlog arrives in order and the
      sequence numbers do not skip: messages show on the iPhone in the
      order the Mac sent them.
- [ ] The Mac's "Delivered" appears after the iPhone fetches, "Read" after
      the conversation is opened - the receipts flow back through the
      server.

## Item 7 - File via server

- [ ] With the iPhone app closed, the Mac's file upload shows
      `PUT /api/v1/files 201`; the digest returned by the server matches
      the sender's SHA-256.
- [ ] On the iPhone's reconnect the download shows
      `GET /api/v1/files/{id} 200` and the file opens, digest-verified.
- [ ] The file lands inside the sender's quota (`userQuotaBytes`) and is
      still within the TTL (`fileTtlDays`), so it was not cleaned up while
      the iPhone was offline.

## Item 8 - Server failure mid-call

- [ ] Stopping the service (`sc.exe stop HeraldServer`) during a call does
      not stop media: coturn runs as the separate `HeraldTurn` service
      (see docs/deploy.md) and keeps relaying.
- [ ] The hangup still completes via the peers' data channel while the
      signaling service is down.
- [ ] After `sc.exe start HeraldServer` both apps reconnect on their backoff
      and pending messages flow without server-side duplication
      (message ids stay unique; re-sends replay as `msg.stored`).

## Item 9 - Analytics

- [ ] Both calls of the session appear in `herald-server calls list` with
      duration, setup time (`setupMs`), candidate type and end reason - the
      CLI prints only those fields; RTT and loss are read from the report
      JSON that `calls show <callId>` prints.
- [ ] `calls show <callId>` prints the stored reports of that call for both
      sides, including RTT and loss.
- [ ] The report POSTs appear in the log as
      `POST /api/v1/calls/{callId}/report 204` (the report endpoint answers
      204 No Content).
