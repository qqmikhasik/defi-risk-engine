# ADR-0007. Официальный образ Ubuntu 24.04, manifest list из Docker Hub.
ARG UBUNTU_IMAGE=ubuntu:24.04@sha256:168a88cc61bdd95c8f871e3903d4e0a525e340c2b28a70dadd6d1503ecc7c391
FROM ${UBUNTU_IMAGE} AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates cmake g++ libcurl4-openssl-dev libsqlite3-dev libssl-dev make zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt .
COPY src/ src/
COPY examples/ examples/
COPY data/ data/
RUN cmake -S . -B /build -DCMAKE_BUILD_TYPE=Release -DDRE_WARNINGS_AS_ERRORS=ON \
        -DBUILD_TESTING=OFF -DDRE_BUILD_BENCHMARKS=OFF \
    && cmake --build /build --parallel 2 \
    && cmake --install /build --prefix /stage

FROM ${UBUNTU_IMAGE}
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates libcurl4t64 libsqlite3-0 libssl3t64 libstdc++6 zlib1g \
    && rm -rf /var/lib/apt/lists/* \
    && install -d -o 65532 -g 65532 /work
COPY --from=build /stage/ /usr/local/
WORKDIR /work
USER 65532:65532
ENTRYPOINT ["/usr/local/bin/defi-risk-engine"]
CMD ["--help"]
