FROM almalinux:8

RUN dnf install -y dnf-plugins-core \
    && dnf config-manager --set-enabled powertools \
    && dnf install -y gcc gcc-c++ make git gdb ca-certificates glibc-static libstdc++-static python3 \
    && git config --system --add safe.directory /src \
    && dnf clean all

WORKDIR /src

CMD ["make"]
