# Relay Compose deployment and release plan

## Delivery

1. Add an explicit HTTP listener mode for a TLS-terminating proxy. Exercise the direct TLS and proxy configurations and retain the existing public HTTPS origin contract.
2. Build both Linux architectures with CGO and package the SDK in the image. Publish the service's HTTP port on host loopback and persist the complete Relay data directory.
3. Document deployment, migration, backup and rollback on Arch. Supply a production Nginx configuration and a separate unprivileged development process using the LAN CA.
4. Run Go and deployment tests in GitHub Actions. Push tested images for version tags to GHCR, then create a short GitHub Release with the image reference and deployment guide.

## Release acceptance

- Exercise authenticated MCP and SDK download through real Nginx, including a digest check on the packaged archive.
- Connect a simulated device and duplex client over WSS, transfer a 1 MiB input, and verify persistent data and an unexpired ticket across container recreation.
- Release the first container as `v0.1.1`. Confirm the published index contains both AMD64 and ARM64, and exercise an anonymous pull and a proxied smoke test using the release image.
