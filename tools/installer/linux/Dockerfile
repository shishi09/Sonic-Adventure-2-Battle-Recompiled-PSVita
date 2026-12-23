# The system the Linux program is built in: old enough for the result to run on others.
#   docker build --platform linux/amd64 -t sa2b-installer-linux tools/installer/linux
#   docker run --rm --platform linux/amd64 -v "$PWD:$PWD" -w "$PWD" sa2b-installer-linux bash tools/installer/linux/build.sh <SDL3 sources>
FROM ubuntu:22.04
RUN apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends g++ cmake ninja-build pkg-config squashfs-tools \
    libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxfixes-dev libxi-dev libxss-dev libxtst-dev libxkbcommon-dev \
    libwayland-dev wayland-protocols libegl1-mesa-dev libgles2-mesa-dev libgl1-mesa-dev libdbus-1-dev libudev-dev libdecor-0-dev > /dev/null
