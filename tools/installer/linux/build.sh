#!/bin/bash
# The Linux program, in the system of this folder's Dockerfile:   build.sh <SDL3 sources>
set -euo pipefail
cmake -G Ninja -S tools/installer -B build/installer-linux -DSDL3_SOURCE="$PWD/$1"
ninja -C build/installer-linux installer installer_cli
