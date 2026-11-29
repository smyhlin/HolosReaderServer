# syntax=docker/dockerfile:1
# Python exists only in this build stage, to extract the pinned native ORT .so.
FROM python:3.12-slim-trixie AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential cmake pkg-config curl ca-certificates libicu-dev libcurl4-openssl-dev libssl-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY native/tools/fetch_ort.sh native/tools/ort-headers.sha256 native/tools/ort-cpu.lock ./native/tools/
RUN native/tools/fetch_ort.sh /ort
COPY native ./native
RUN cmake -S native -B /build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DHOLOS_ORT_INCLUDE=/ort/include \
    && cmake --build /build -j2 && cmake --install /build --prefix /artifact

FROM debian:trixie-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates libcurl4t64 libicu76 libssl3t64 libstdc++6 \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /artifact/bin/holos-reader-server /usr/local/bin/
COPY --from=build /ort/lib/libonnxruntime.so /opt/onnxruntime/lib/
COPY --from=build /ort/licenses /usr/share/doc/holos-reader/onnxruntime
COPY LICENSE THIRD_PARTY.md native/LICENSE-*.txt /usr/share/doc/holos-reader/
ENV HOLOS_ASSETS=/models HOLOS_BIND=0.0.0.0 HOLOS_PORT=8787
USER 10001:10001
EXPOSE 8787
ENTRYPOINT ["/usr/local/bin/holos-reader-server"]
