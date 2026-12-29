FROM debian:bookworm-slim

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
    bash \
    bc \
    binutils \
    bison \
    bzip2 \
    ca-certificates \
    cpio \
    curl \
    dosfstools \
    e2fsprogs \
    fdisk \
    file \
    flex \
    g++ \
    gcc \
    git \
    gzip \
    iproute2 \
    libelf-dev \
    libncurses-dev \
    libssl-dev \
    locales \
    make \
    mtools \
    netcat-openbsd \
    openssh-client \
    parted \
    patch \
    perl \
    python3 \
    qemu-system-x86 \
    rsync \
    sed \
    tar \
    unzip \
    wget \
    xorriso \
    xz-utils \
    && rm -rf /var/lib/apt/lists/* \
    && sed -i 's/# en_US.UTF-8 UTF-8/en_US.UTF-8 UTF-8/' /etc/locale.gen \
    && locale-gen

ENV LANG=en_US.UTF-8
ENV LC_ALL=en_US.UTF-8

WORKDIR /work
