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
    -ldflags="-s -w -X main.version=${VERSION} -X main.buildID=${BUILD_ID}" \
    -o /out/rh-server ./cmd/rh-server

FROM ${RUNTIME_IMAGE}

WORKDIR /app

COPY --from=build /out/rh-server /app/rh-server
COPY web /app/web

USER 10001:10001
EXPOSE 8080

HEALTHCHECK --interval=10s --timeout=3s --start-period=10s --retries=3 \
  CMD ["/app/rh-server", "-healthcheck", "http://127.0.0.1:8080/api/v1/health"]

ENTRYPOINT ["/app/rh-server"]
