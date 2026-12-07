FROM debian:bookworm-slim AS builder
RUN apt-get update && apt-get install -y --no-install-recommends \
    g++ cmake make curl ca-certificates \
    librabbitmq-dev nlohmann-json3-dev \
    && curl -sL https://raw.githubusercontent.com/yhirose/cpp-httplib/master/httplib.h -o /usr/local/include/httplib.h \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt main.cpp ./
RUN cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends librabbitmq4 \
    && rm -rf /var/lib/apt/lists/*
COPY --from=builder /src/build/producer /usr/local/bin/producer
EXPOSE 8001
CMD ["/usr/local/bin/producer"]