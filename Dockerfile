FROM --platform=linux/arm64 debian:trixie

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && \
    apt-get install -y --no-install-recommends \
        build-essential \
        pkg-config \
        dpkg-dev \
        binutils \
        libsdl2-dev \
        libgles-dev \
        libegl-dev \
        file && \
    rm -rf /var/lib/apt/lists/*

WORKDIR /workspace

CMD ["/bin/bash"]

