# The miniDB server image (M10, ADR 0038). Built for linux/amd64 and
# linux/arm64 (the Oracle Cloud Ampere VM is Arm).
#
#   docker build -f deploy/Dockerfile -t minidb .        # from the repository root
#
# Two stages: a build stage with the compiler and CMake, and a runtime stage
# with only the two binaries and the C++ runtime, so the image stays small and
# has no compiler for an attacker to use.

# ---- build ----
FROM ubuntu:24.04 AS build
RUN apt-get update \
 && apt-get install -y --no-install-recommends g++ cmake ninja-build git ca-certificates \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY engine ./engine
COPY server ./server
# Release, no tests and no benchmarks: the image only needs the server and the
# crash lab's worker. CMake fetches cpp-httplib (pinned tag) from GitHub.
RUN cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DMINIDB_BUILD_TESTS=OFF -DMINIDB_BUILD_BENCH=OFF \
 && cmake --build build --target minidb_server minidb_crashlab \
 && strip build/minidb_server build/minidb_crashlab

# ---- runtime ----
FROM ubuntu:24.04
# curl only for the health check below.
RUN apt-get update \
 && apt-get install -y --no-install-recommends curl \
 && rm -rf /var/lib/apt/lists/* \
 && useradd --system --uid 10001 --home-dir /data --shell /usr/sbin/nologin minidb \
 && mkdir -p /data && chown minidb:minidb /data
# The crash lab looks for its worker next to the server binary.
COPY --from=build /src/build/minidb_server /src/build/minidb_crashlab /opt/minidb/bin/
USER minidb
ENV MINIDB_DATA_DIR=/data \
    MINIDB_HOST=0.0.0.0 \
    MINIDB_PORT=8080
VOLUME /data
EXPOSE 8080
# The first start creates the demo tables (6-7 s measured); allow for a slower VM.
HEALTHCHECK --interval=15s --timeout=3s --start-period=60s --retries=3 \
  CMD curl -fsS http://127.0.0.1:8080/api/health || exit 1
ENTRYPOINT ["/opt/minidb/bin/minidb_server"]
