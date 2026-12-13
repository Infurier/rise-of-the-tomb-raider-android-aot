# Standalone build environment for Rise of the Tomb Raider Android (Clean-Room Cranelift ARM64 Lazy JIT).
#   ./build.sh --lazy
FROM debian:bookworm

RUN apt-get update && apt-get install -y --no-install-recommends \
      clang lld ccache cmake ninja-build make gdb git curl ca-certificates unzip xz-utils file binutils \
      python3 python3-pip pkg-config g++ openjdk-17-jdk-headless \
      glslang-tools spirv-tools libvulkan-dev mesa-vulkan-drivers vulkan-tools \
      xvfb x11-utils imagemagick libx11-dev libxext-dev \
 && rm -rf /var/lib/apt/lists/*

ENV RUSTUP_HOME=/opt/rustup CARGO_HOME=/opt/cargo
RUN curl -sSf https://sh.rustup.rs | sh -s -- -y --profile minimal --default-toolchain stable \
 && /opt/cargo/bin/rustup target add aarch64-linux-android

ARG ANDROID=1
ENV ANDROID_SDK=/sdk ANDROID_HOME=/sdk
RUN if [ "$ANDROID" = 1 ]; then \
      mkdir -p /sdk/cmdline-tools && cd /tmp && \
      curl -sSL -o clt.zip https://dl.google.com/android/repository/commandlinetools-linux-11076708_latest.zip && \
      unzip -q clt.zip && mv cmdline-tools /sdk/cmdline-tools/latest && rm clt.zip && \
      yes | /sdk/cmdline-tools/latest/bin/sdkmanager --licenses >/dev/null && \
      /sdk/cmdline-tools/latest/bin/sdkmanager "platforms;android-35" "build-tools;35.0.0" \
        "ndk;27.3.13750724" "cmake;3.31.6" "platform-tools" >/dev/null; \
    fi
ENV PATH=/opt/cargo/bin:/sdk/platform-tools:$PATH
WORKDIR /w
