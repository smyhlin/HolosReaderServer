# syntax=docker/dockerfile:1
# Python exists only in this build stage, to extract the pinned native ORT .so.
FROM python:3.12-slim-trixie AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential cmake pkg-config curl ca-certificates libicu-dev libcurl4-openssl-dev libssl-dev zlib1g-dev libopus-dev libogg-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY native/tools/fetch_ort.sh native/tools/ort-headers.sha256 native/tools/ort-cpu.lock ./native/tools/
RUN native/tools/fetch_ort.sh /ort
COPY native ./native
ARG HOLOS_BUILD_ONNX_ADDONS=OFF
RUN cmake -S native -B /build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DHOLOS_ORT_INCLUDE=/ort/include \
    -DHOLOS_ENABLE_CONTEXTUAL_STRESS="${HOLOS_BUILD_ONNX_ADDONS}" \
    -DHOLOS_BUILD_OPERATOR_LOCAL_EMOTION="${HOLOS_BUILD_ONNX_ADDONS}" \
    && cmake --build /build -j2 && cmake --install /build --prefix /artifact \
    && if [ "${HOLOS_BUILD_ONNX_ADDONS}" = ON ]; then \
      install -m 0755 /build/holos_reader_server_local_emotion /artifact/bin/holos-reader-server-local-emotion; \
    fi

# Preserve the notices for compiled-in code without shipping vendor source or
# fetching new content. The nlohmann single header marks each MIT copyright.
COPY LICENSE /src/LICENSE
RUN mkdir -p /notices/vendor \
    && cp native/vendor/SOURCES.md /notices/vendor/ \
    && sed -n '1,/^[[:space:]]*\*\//p' native/vendor/picohttpparser.c > /notices/vendor/picohttpparser.LICENSE \
    && grep '^// SPDX-FileCopyrightText: ' native/vendor/nlohmann/json.hpp \
       | sed 's|^// SPDX-FileCopyrightText: |Copyright (c) |' | LC_ALL=C sort -u > /notices/vendor/nlohmann-json.LICENSE \
    && test -s /notices/vendor/nlohmann-json.LICENSE \
    && printf '\nMIT License\n\n' >> /notices/vendor/nlohmann-json.LICENSE \
    && sed -n '/^Permission is hereby granted/,$p' LICENSE >> /notices/vendor/nlohmann-json.LICENSE

FROM debian:trixie-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates libcurl4t64 libicu76 libssl3t64 libstdc++6 libopus0 libogg0 zlib1g \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /artifact/bin/ /usr/local/bin/
COPY --from=build /ort/lib/libonnxruntime.so /opt/onnxruntime/lib/
COPY --from=build /ort/licenses/ /usr/share/doc/holos-reader/onnxruntime/
COPY --from=build /notices/vendor/ /usr/share/doc/holos-reader/vendor/
COPY native/tools/ort-cpu.lock /usr/share/doc/holos-reader/onnxruntime/
COPY LICENSE THIRD_PARTY.md native/LICENSE-*.txt /usr/share/doc/holos-reader/
ARG HOLOS_BUILD_ONNX_ADDONS=OFF
LABEL io.holosreader.onnx_addons="${HOLOS_BUILD_ONNX_ADDONS}"
ENV HOLOS_ASSETS=/models HOLOS_BIND=0.0.0.0 HOLOS_PORT=8787
USER 10001:10001
EXPOSE 8787
ENTRYPOINT ["/usr/local/bin/holos-reader-server"]
