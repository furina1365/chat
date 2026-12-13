FROM ubuntu:24.04 AS build

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        ca-certificates cmake g++ make pkg-config \
        libcurl4-openssl-dev libicu-dev libmysqlclient-dev libssl-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt ./
COPY backend/ ./backend/

ARG BUILD_JOBS=2
ARG CHAT_BUILD_TAG=dev
ARG CHAT_BUILD_COMMIT=unknown
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DNET_BACKEND=reactor \
        -DCHAT_BUILD_TAG="${CHAT_BUILD_TAG}" \
        -DCHAT_BUILD_COMMIT="${CHAT_BUILD_COMMIT}" \
    && cmake --build build --target server --parallel ${BUILD_JOBS}

FROM ubuntu:24.04 AS runtime

LABEL org.opencontainers.image.title="chat" \
      org.opencontainers.image.description="Self-hosted full-stack AI chat server built with C++17 and TypeScript" \
      org.opencontainers.image.source="https://github.com/furina1365/chat"

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        ca-certificates libcurl4t64 libicu74 libmysqlclient21 libssl3t64 libstdc++6 \
        poppler-utils tesseract-ocr tesseract-ocr-eng tesseract-ocr-chi-sim util-linux \
    && rm -rf /var/lib/apt/lists/* \
    && groupadd --gid 10001 server \
    && useradd --uid 10001 --gid server --no-create-home --shell /usr/sbin/nologin server \
    && install -d -m 0700 -o server -g server /app/data/library

WORKDIR /app
COPY --from=build /src/build/server ./build/server
COPY frontend/index.html frontend/admin.html frontend/favicon.svg ./frontend/
COPY frontend/src/app.js frontend/src/styles.css frontend/src/admin.js frontend/src/admin.css frontend/src/library-tools.css ./frontend/src/
COPY frontend/assets/ ./frontend/assets/
COPY frontend/vendor/ ./frontend/vendor/

USER server
EXPOSE 53411
CMD ["./build/server"]
