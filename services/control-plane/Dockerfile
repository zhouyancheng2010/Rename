# RenameHub control plane image.
#
# Hardening notes:
#   * multi-stage build; the runtime image contains only the static Go binary
#     and the built web assets (no Go toolchain, no source);
#   * runs as a dedicated non-root user (uid/gid 10001) with no login shell;
#   * supports a read-only root filesystem: the only writable locations are the
#     /tmp tmpfs and the /app/backups volume (RH_BACKUP_DIR), see the Compose
#     template in packaging/docker/;
#   * health check uses the binary's own -healthcheck mode (no curl/wget in the
#     image); start-period allows the 30s database connection retry window;
#   * STOPSIGNAL SIGTERM matches the graceful shutdown handler in rh-server.

ARG GO_IMAGE=golang:1.27.5-bookworm
ARG RUNTIME_IMAGE=debian:bookworm-slim
FROM ${GO_IMAGE} AS build

WORKDIR /src

ARG GOPROXY=https://proxy.golang.org,direct
ENV GOPROXY=${GOPROXY}

COPY go.mod go.sum ./
RUN go mod download

COPY . .
ARG VERSION=0.1.0
ARG BUILD_ID=dev
RUN CGO_ENABLED=0 GOOS=linux GOARCH=amd64 go build \
    -trimpath \
    -buildvcs=false \
    -ldflags="-s -w -X main.version=${VERSION} -X main.buildID=${BUILD_ID}" \
    -o /out/rh-server ./cmd/rh-server

FROM ${RUNTIME_IMAGE}

ARG VERSION=0.1.0
ARG BUILD_ID=dev
LABEL org.opencontainers.image.title="RenameHub Control Plane" \
      org.opencontainers.image.description="RenameHub central web control plane" \
      org.opencontainers.image.version="${VERSION}" \
      org.opencontainers.image.revision="${BUILD_ID}"

# Create the dedicated non-root account and the writable backup directory.
# Debian bookworm-slim already provides groupadd/useradd; no package install is
# needed, so the image can be built without network access to Debian mirrors.
RUN groupadd --gid 10001 renamehub \
    && useradd --uid 10001 --gid 10001 --no-create-home --home-dir /nonexistent --shell /usr/sbin/nologin renamehub \
    && mkdir -p /app/backups \
    && chown 10001:10001 /app/backups

WORKDIR /app

COPY --chown=10001:10001 --from=build /out/rh-server /app/rh-server
COPY --chown=10001:10001 web /app/web

# Safe defaults; Compose can override them.
ENV RH_HTTP_ADDR=0.0.0.0:8080 \
    RH_WEB_ROOT=/app/web \
    RH_BACKUP_DIR=/app/backups

USER 10001:10001
EXPOSE 8080
STOPSIGNAL SIGTERM

HEALTHCHECK --interval=10s --timeout=3s --start-period=40s --retries=3 \
  CMD ["/app/rh-server", "-healthcheck", "http://127.0.0.1:8080/api/v1/health"]

ENTRYPOINT ["/app/rh-server"]
