FROM debian:bookworm-slim

RUN apt-get update \
    && apt-get install -y --no-install-recommends build-essential git gdb \
    && git config --system --add safe.directory /src \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src

CMD ["make"]
