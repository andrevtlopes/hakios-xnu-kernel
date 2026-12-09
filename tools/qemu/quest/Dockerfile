FROM debian:sid
RUN sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/debian.sources && apt-get update -qq && \
    DEBIAN_FRONTEND=noninteractive apt-get build-dep -y -qq mesa >/dev/null && \
    DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends vulkan-tools mesa-vulkan-drivers libgl1-mesa-dri libegl1 >/dev/null
