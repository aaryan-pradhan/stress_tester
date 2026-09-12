FROM debian:bookworm-slim AS deps
RUN apt-get update \
 && apt-get install -y --no-install-recommends build-essential libcurl4-openssl-dev libcjson-dev ca-certificates python3 \
 && rm -rf /var/lib/apt/lists/*

FROM deps AS app
WORKDIR /app
COPY Makefile ./
COPY include include
COPY src src
COPY tests tests
COPY bench bench
COPY public public
RUN make all test

ENV CC_PORT=8080 CC_WORK_ROOT=/tmp/ccserver CC_PUBLIC_DIR=/app/public
EXPOSE 8080
# POSIX queues deeper than 10 messages need: docker run --sysctl fs.mqueue.msg_max=64 ...
CMD ["./bin/ccserver"]
