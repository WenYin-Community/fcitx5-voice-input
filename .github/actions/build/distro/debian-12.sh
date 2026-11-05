#!/usr/bin/env bash
# Debian 12 (bookworm) bootstrap. 仓库无 onnxruntime → download 策略。
# 注意：bookworm 未经历 t64 迁移，curl 运行时包名为 libcurl4。
set -euo pipefail

if [ "$(id -u)" -eq 0 ]; then
    RUN=""
else
    RUN="sudo"
fi

export DEBIAN_FRONTEND=noninteractive
$RUN apt-get update -qq
$RUN apt-get install -y -qq \
    git curl ca-certificates g++ cmake pkg-config \
    libfcitx5core-dev libjsoncpp-dev libcurl4-openssl-dev zlib1g-dev \
    gettext dpkg-dev file \
    ${CAPTURE_PKGS:-libpipewire-0.3-dev libspa-0.2-dev libpulse-dev}

if [ "${ONNX_STRATEGY:-download}" = "system" ]; then
    $RUN apt-get install -y -qq libonnxruntime-dev
fi

# 通用 DEB：关闭 dpkg-shlibdeps，避免把 onnxruntime 的 soname 版本锁进 Depends
# （Debian/Ubuntu 官方仓库没有 onnxruntime，用户需自行安装运行时）。
echo "CPACK_DEBIAN_PACKAGE_SHLIBDEPS=OFF" >> "${GITHUB_ENV}"
# libcurl4 | libcurl4t64 覆盖 Debian 12/13 与 Ubuntu 24.04+ 的 t64 迁移
echo "CPACK_DEBIAN_PACKAGE_DEPENDS=fcitx5, libjsoncpp25, libcurl4 | libcurl4t64, zlib1g, libpulse0" >> "${GITHUB_ENV}"
echo "CPACK_DEBIAN_PACKAGE_RECOMMENDS=libpipewire-0.3-0" >> "${GITHUB_ENV}"
