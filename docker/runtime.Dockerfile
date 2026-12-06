# Runtime image for the ThermoLog backend services and the virtual device.
#
#   docker build -f docker/runtime.Dockerfile -t thermolog:local .
#
# Stage 1 builds the release preset; stage 2 carries only the binaries and
# their shared libraries.
FROM ubuntu:24.04 AS build

ARG DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        build-essential cmake ninja-build libpaho-mqtt-dev libsqlite3-dev libssl-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt CMakePresets.json ./
COPY cmake cmake
COPY shared shared
COPY simulator simulator
COPY backend backend
COPY benchmarks benchmarks
RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DTHERMOLOG_BUILD_TESTS=OFF -DTHERMOLOG_WARNINGS_AS_ERRORS=ON \
    && cmake --build build \
    && cmake --install build --prefix /opt/thermolog

FROM ubuntu:24.04

ARG DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        ca-certificates libpaho-mqtt1.3 libsqlite3-0 libssl3t64 sqlite3 \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --system --uid 10001 --home-dir /data thermolog \
    && mkdir -p /data && chown thermolog /data

COPY --from=build /opt/thermolog/bin/ /usr/local/bin/
COPY configs /etc/thermolog
# Recorded benchmark results, served read-only by thermolog-api.
COPY benchmarks/results /usr/share/thermolog/benchmarks

USER thermolog
WORKDIR /data
