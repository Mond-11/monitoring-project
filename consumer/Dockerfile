FROM debian:bookworm-slim AS builder
RUN apt-get update && apt-get install -y --no-install-recommends \
    g++ cmake make curl ca-certificates \
    librabbitmq-dev libpqxx-dev nlohmann-json3-dev \
    && curl -sL https://raw.githubusercontent.com/yhirose/cpp-httplib/master/httplib.h -o /usr/local/include/httplib.h \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt main.cpp ./
RUN cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
    librabbitmq4 libpqxx-6.4 \
    && rm -rf /var/lib/apt/lists/*
COPY --from=builder /src/build/consumer /usr/local/bin/consumer
EXPOSE 8002
CMD ["/usr/local/bin/consumer"]