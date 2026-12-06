# Host-side build and test environment for the ThermoLog backend, simulator,
# shared protocol library and unit tests. ESP32 firmware is built separately
# with the official espressif/idf image.
FROM ubuntu:24.04

ARG DEBIAN_FRONTEND=noninteractive

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        build-essential \
        ca-certificates \
        clang-format \
        clang-tidy \
        cmake \
        git \
        libgtest-dev \
        libgmock-dev \
        libpaho-mqtt-dev \
        libsqlite3-dev \
        libssl-dev \
        mosquitto \
        mosquitto-clients \
        ninja-build \
        python3 \
        sqlite3 \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
