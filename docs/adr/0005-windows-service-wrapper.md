# ADR-0005: Windows service wrapper (NSSM)

- Status: accepted
- Date: 2026-12-23

## Context

The VPS deployment's `sc.exe create` command registered the console
`herald-server` binary as a Windows service. The Service Control Manager
reported error 1053 because the process does not implement the Windows service
entry point. A service also locks its running executable against replacement.

## Decision

Use the 64-bit NSSM build `2.24-101-g897c7ad`, available from the
[upstream download page](https://nssm.cc/download), to register the console
server under the existing `HeraldServer` service name. This is the build
already verified on the Windows Server 2022 VPS. The deployment script checks
the version and accepts an explicit executable path. NSSM is an operational
prerequisite installed by the owner; it is not linked into the server or
distributed with the application.

NSSM reports service status and forwards stop requests to the console process.
On an unexpected nonzero application exit, it terminates the wrapper so that
the existing Service Control Manager recovery schedule (5 s, 30 s, 60 s) applies.
Successful application exit stops the service normally.

## Consequences

- The deployment script stops the service before rebuilding the executable and
  migrates previous direct service registrations. Existing NSSM registrations
  can be updated in place, preserving local logging settings.
- The certificate key must explicitly grant the LocalSystem service account read
  access while blocking inherited access from its parent directory.
- A native Windows service implementation would remove the wrapper dependency
  but requires adding Windows service lifecycle handling to the C++ executable.
