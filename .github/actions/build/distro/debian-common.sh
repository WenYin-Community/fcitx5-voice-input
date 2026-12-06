#!/usr/bin/env bash
# Shared bootstrap for Debian/Ubuntu distros. The per-distro entry points
# (debian-12.sh, debian-13.sh, ubuntu-24.04.sh, ubuntu-26.04.sh) only declare
# the package-name differences below and then source this file, so the apt
# install and CPack dependency logic lives in exactly one place.
#
# Required (exported by the entry point before sourcing):
#   DEBIAN_COMMON_QT_MAJOR   5 | 6                         Qt major used by fcitx5-config-qt
#   DEBIAN_COMMON_JSONCPP    libjsoncpp25 | libjsoncpp26   jsoncpp runtime package
#   DEBIAN_COMMON_LIBCURL    libcurl4 | libcurl4t64        curl runtime package
#   DEBIAN_COMMON_T64        0 | 1                         runtime packages use the t64 suffix
# Optional (from the environment):
#   ONNX_STRATEGY            system | download (default download)
#   CAPTURE_PKGS             override capture backend dev packages
#   DEBIAN_COMMON_DISTRO_NAME  label used in diagnostics (default Debian/Ubuntu)
#   DEBIAN_COMMON_RECOMMENDS   Debian Recommends field (default libpipewire-0.3-0)
set -euo pipefail

DISTRO_LABEL="${DEBIAN_COMMON_DISTRO_NAME:-Debian/Ubuntu}"
RECOMMENDS_PKG="${DEBIAN_COMMON_RECOMMENDS:-libpipewire-0.3-0}"

: "${DEBIAN_COMMON_QT_MAJOR:?debian-common.sh requires DEBIAN_COMMON_QT_MAJOR}"
: "${DEBIAN_COMMON_JSONCPP:?debian-common.sh requires DEBIAN_COMMON_JSONCPP}"
: "${DEBIAN_COMMON_LIBCURL:?debian-common.sh requires DEBIAN_COMMON_LIBCURL}"
: "${DEBIAN_COMMON_T64:?debian-common.sh requires DEBIAN_COMMON_T64}"

ONNX_STRATEGY="${ONNX_STRATEGY:-download}"

# GUI（模型管理页）按发行版配置工具的 Qt 主版本安装，只装该版本，
# 避免产出无人加载的插件变体并拖入另一 Qt 运行时依赖。
case "${DEBIAN_COMMON_QT_MAJOR}" in
    5)
        QT_DEV_PKGS="qtbase5-dev libfcitx5-qt-dev"
        QT_GUI_RUNTIME_PKGS="libfcitx5-qt1"
        ;;
    6)
        QT_DEV_PKGS="qt6-base-dev libfcitx5-qt6-dev"
        QT_GUI_RUNTIME_PKGS="libfcitx5-qt6-1"
        ;;
    *)
        echo "${DISTRO_LABEL}: unsupported DEBIAN_COMMON_QT_MAJOR=${DEBIAN_COMMON_QT_MAJOR}" >&2
        exit 1
        ;;
esac

# download 策略（SHLIBDEPS=OFF）下需手写 GUI 运行时依赖；
# t64 迁移后 libarchive / libssl 的运行时包名带 t64 后缀。
case "${DEBIAN_COMMON_T64}" in
    0)
        LIBARCHIVE_RUNTIME_PKG="libarchive13"
        LIBCRYPTO_RUNTIME_PKG="libssl3"
        ;;
    1)
        LIBARCHIVE_RUNTIME_PKG="libarchive13t64"
        LIBCRYPTO_RUNTIME_PKG="libssl3t64"
        ;;
    *)
        echo "${DISTRO_LABEL}: unsupported DEBIAN_COMMON_T64=${DEBIAN_COMMON_T64}" >&2
        exit 1
        ;;
esac

if [ "$(id -u)" -eq 0 ]; then
    RUN=""
else
    RUN="sudo"
fi

export DEBIAN_FRONTEND=noninteractive
$RUN apt-get update -qq
$RUN apt-get install -y -qq \
    git curl ca-certificates g++ cmake pkg-config \
    libfcitx5core-dev libcurl4-openssl-dev zlib1g-dev \
    libarchive-dev libssl-dev \
    gettext dpkg-dev file dbus-daemon \
    ${CAPTURE_PKGS:-libpipewire-0.3-dev libspa-0.2-dev libpulse-dev}

# onnxruntime 在运行期 dlopen，不链接；download 策略只需头文件。
if [ "${ONNX_STRATEGY}" = "system" ]; then
    $RUN apt-get install -y -qq libonnxruntime-dev
fi

# 通用 DEB 依赖：libcurl4/libpulse0/libarchive13/libssl3 均带 t64 备选，
# 兼容 Debian 12/13 与 Ubuntu 24.04+。
echo "CPACK_DEBIAN_PACKAGE_SHLIBDEPS=OFF" >> "${GITHUB_ENV}"
echo "CPACK_DEBIAN_PACKAGE_DEPENDS=fcitx5, libcurl4 | libcurl4t64, zlib1g, libpulse0 | libpulse0t64, libarchive13 | libarchive13t64, libssl3 | libssl3t64" >> "${GITHUB_ENV}"
echo "CPACK_DEBIAN_PACKAGE_RECOMMENDS=libpipewire-0.3-0" >> "${GITHUB_ENV}"
