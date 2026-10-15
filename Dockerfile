# Multi-stage build for zonegraph_server.
#
# NOTE: Docker is not available in the environment this project was developed
# in (no daemon), so this file has NOT been built or run. See README.md
# "Docker" for the exact situation.

# ---------------------------------------------------------------------------
# Builder
# ---------------------------------------------------------------------------
FROM ubuntu:24.04 AS builder

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential \
      cmake \
      ninja-build \
      git \
      ca-certificates \
      pkg-config \
      libsqlite3-dev \
      libgrpc++-dev \
      protobuf-compiler-grpc \
      libprotobuf-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
 && cmake --build build -j"$(nproc)"

# Collect the runtime shared libraries so the final image needs no toolchain.
RUN mkdir -p /opt/zonegraph/lib \
 && ldd /src/build/zonegraph_server \
      | awk '/=>/ {print $3}' \
      | grep -E '^/' \
      | sort -u \
      | xargs -r -I{} cp -n {} /opt/zonegraph/lib/

# ---------------------------------------------------------------------------
# Runtime
# ---------------------------------------------------------------------------
FROM ubuntu:24.04 AS runtime

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates \
    && rm -rf /var/lib/apt/lists/*

COPY --from=builder /opt/zonegraph/lib /opt/zonegraph/lib
COPY --from=builder /src/build/zonegraph_server /usr/local/bin/zonegraph_server

ENV LD_LIBRARY_PATH=/opt/zonegraph/lib

EXPOSE 50051
ENTRYPOINT ["/usr/local/bin/zonegraph_server"]
CMD ["--port", "50051", "--vehicles", "50"]
