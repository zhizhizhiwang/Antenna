# ADR 0002. Deploy the Relay behind host Nginx

Accepted on 2026-12-06.

## Context

The Windows LAN demo terminates TLS at the Go process. Production already operates Nginx and certificates on the Relay host. Arch development machines can run a temporary Nginx without changing system services. MCP, device and channel WebSockets, and scoped transfers must all use one externally reachable, authenticated origin.

## Decision

Publish the Relay and its version-matched SDK and skills as a multi-platform Linux image. Compose runs one non-root Relay with a named data volume. Host Nginx terminates TLS and forwards requests to a loopback-published HTTP port. Operators explicitly select proxy mode. Native launchers default to direct TLS.

Use the configured HTTPS origin for every ticket and channel returned to a client. Preserve the public Host header through Nginx for same-origin validation. Operators can configure an external HTTPS webhook receiver independently.

## Consequences

Nginx owns certificate renewal and the public listener. A new Relay image can replace the running container while retaining SQLite and object files together. Each architecture can be tested with the same Compose configuration and simulated device before release.
