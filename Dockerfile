# ── Stage 1: Build ──
FROM ubuntu:24.04 AS builder

RUN apt-get update && apt-get install -y \
    clang-18 \
    cmake \
    ninja-build \
    && rm -rf /var/lib/apt/lists/*

ENV CXX=clang++-18

WORKDIR /src
COPY . .

# Build in release mode against a PORTABLE baseline, never -march=native.
# This image is a deployment artifact: native pins it to whatever CPU happened
# to build it, and running it on an older host is a SIGILL, not a slow path.
#   x86-64-v3 = AVX2/BMI2/FMA, Haswell/Excavator 2013-2015 onward. Covers the
#               GitHub ubuntu-latest runners and any realistic deployment
#               target, while still giving the vectorised codegen the engine
#               wants.
# Only the two programs the runtime stage copies are built.
# Override for an older floor (or a specific known host) at build time:
#   docker build --build-arg OB_ARCH=x86-64-v2 .
# Empty picks the baseline for the architecture actually being built, so an
# arm64 build (a dev box running docker compose) does not try an x86 -march.
# +crc: plain armv8-a leaves out the CRC32-C instructions the checksums use.
ARG OB_ARCH=
RUN ARCH="$OB_ARCH"; \
    if [ -z "$ARCH" ]; then \
        case "$(uname -m)" in \
            aarch64|arm64) ARCH=armv8-a+crc ;; \
            *)             ARCH=x86-64-v3 ;; \
        esac; \
    fi; \
    echo "Building for -march=${ARCH}" \
    && cmake -S . -B build -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_COMPILER=clang++-18 \
    -DOB_ARCH="${ARCH}" \
    -DBUILD_TESTS=OFF -DBUILD_BENCHMARKS=OFF -DBUILD_TOOLS=OFF \
    && cmake --build build --parallel --target OrderEngine MdSubscriber

# ── Stage 2: Runtime ──
FROM ubuntu:24.04 AS runtime

RUN apt-get update && apt-get install -y \
    libstdc++6 \
    curl \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app

# Copy binaries
COPY --from=builder /src/build/OrderEngine /app/
COPY --from=builder /src/build/MdSubscriber /app/

# The config the engine loads: bands for symbols 0-3 and position limits for
# participants 100 and 101. Mount your own over it. OB_CONFIG_PATH, not
# --config, because the book sizing keys are read only from that variable.
COPY config/engine.conf.example /app/config/engine.conf
ENV OB_CONFIG_PATH=/app/config/engine.conf

# Not root. The journal's directory is this user's, and a new volume mounted there
# takes its owner; one an older image wrote is root's until it is given to
# 10002 once (docs/Runbook.md section 11, "The engine's user").
RUN useradd --system --uid 10002 --user-group --no-create-home --shell /usr/sbin/nologin obengine \
    && mkdir -p /app/journal && chown 10002:10002 /app/journal
USER obengine

# The journal, on a volume. OrderEngine refuses to start without one.
VOLUME /app/journal
ENV OB_JOURNAL_PATH=/app/journal/engine.wal

# Admin HTTP listens on the container's 127.0.0.1:8080 in plaintext, so it is
# not exposed either: a published port would carry the bearer token in the
# clear. The TLS sidecar serves it. Where something outside the container must
# reach the plain port (a k8s httpGet probe), set OB_ADMIN_BIND=0.0.0.0.
# Order entry (TcpGateway) listens on the container's 127.0.0.1:9001 in
# plaintext, so it is not exposed: the TLS sidecar (deploy/tls) runs in this
# container's network namespace and is the way in (docker-compose.yml). It
# refuses to start without OB_PARTICIPANT_CREDENTIALS, and refuses
# OB_GATEWAY_BIND off loopback unless OB_GATEWAY_ALLOW_PLAINTEXT=1.

# Health check using the /health endpoint
HEALTHCHECK --interval=10s --timeout=3s --start-period=5s --retries=3 \
    CMD curl -sf http://localhost:8080/health || exit 1

ENTRYPOINT ["/app/OrderEngine"]
CMD ["--threads", "4", "--port", "8080", "--symbols", "4"]
