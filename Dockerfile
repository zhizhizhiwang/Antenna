FROM --platform=$BUILDPLATFORM python:3.13-slim-bookworm AS skills
WORKDIR /src
COPY LICENSE ./
COPY scripts/local_setup.py scripts/
COPY sdk-archive/ sdk-archive/
COPY sdk/ sdk/
COPY skills/ skills/
RUN python scripts/local_setup.py --package-only

FROM golang:1.26-bookworm AS build
WORKDIR /src/relay
COPY relay/go.mod relay/go.sum ./
RUN go mod download
COPY relay/ ./
ARG VERSION=0.3.0
RUN CGO_ENABLED=1 go build -mod=readonly -trimpath -ldflags="-X main.version=${VERSION}" -o /out/relay .

FROM debian:bookworm-slim
WORKDIR /opt/antenna
COPY --from=build /etc/ssl/certs/ca-certificates.crt /etc/ssl/certs/ca-certificates.crt
COPY --from=build /out/relay ./relay
COPY --from=skills /src/skills ./skills
COPY LICENSE ./
RUN install -d -m 0700 -o 10001 -g 10001 /var/lib/antenna
ENV ANTENNA_LISTEN=:8080 \
    ANTENNA_DATA_DIR=/var/lib/antenna \
    ANTENNA_SKILLS_DIR=/opt/antenna/skills
USER 10001:10001
EXPOSE 8080
ENTRYPOINT ["/opt/antenna/relay"]
