#!/usr/bin/env bash
set -euo pipefail

# Run in the workflow's Ubuntu 26.04 amd64 container after installing dependencies.
source /etc/os-release
if [[ ${ID} != ubuntu || ${VERSION_ID} != 26.04 || $(dpkg --print-architecture) != amd64 ]]; then
    echo 'This package must be built on Ubuntu 26.04 amd64.' >&2
    exit 1
fi
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
cd "${root}"
run_number=${GITHUB_RUN_NUMBER:?workflow run number is required}
run_attempt=${GITHUB_RUN_ATTEMPT:-1}
if [[ ! ${run_number} =~ ^[0-9]+$ || ! ${run_attempt} =~ ^[0-9]+$ ]]; then
    echo 'Invalid workflow run number or attempt.' >&2
    exit 1
fi
export SOURCE_DATE_EPOCH
SOURCE_DATE_EPOCH=$(git log -1 --format=%ct)
bash scripts/build-sherpa-onnx.sh '' "${root}/runtime"
cmake --preset release-clang-mold \
    -DBUILD_TESTING=ON \
    -DVINPUT_ENABLE_LOCAL_ASR=ON \
    -DVINPUT_RUNTIME_MODE=bundled \
    -DVINPUT_FETCH_NLOHMANN_JSON=OFF \
    -DVINPUT_FETCH_CLI11=OFF \
    -DCMAKE_PREFIX_PATH="${root}/runtime" \
    -DVINPUT_PACKAGE_RELEASE="1gitea${run_number}.${run_attempt}~resolute1" \
    -DVINPUT_PACKAGE_CONTACT='codex <codex@pell.tw>' \
    -DVINPUT_PACKAGE_HOMEPAGE_URL='https://git.pell.tw/codex/fcitx5-vinput'
cmake --build --preset release-clang-mold --parallel "${BUILD_JOBS:-2}"
ctest --test-dir build --output-on-failure
mkdir -p dist
cpack --config build/CPackConfig.cmake -G DEB -B "${root}/dist"
shopt -s nullglob
packages=(dist/fcitx5-vinput_*_amd64.deb)
if [[ ${#packages[@]} != 1 ]]; then
    echo 'Expected exactly one amd64 package in dist/.' >&2
    exit 1
fi
package=${packages[0]}
depends=$(dpkg-deb --field "${package}" Depends)
if [[ ${depends} =~ libqt6(gui|network|widgets)6t64 ]]; then
    echo "Package contains incompatible noble Qt dependencies: ${depends}" >&2
    exit 1
fi
for qt_library in libqt6gui6 libqt6network6 libqt6widgets6; do
    dependency_pattern="(^|[[:space:],])${qt_library}([[:space:],(]|$)"
    if [[ ! ${depends} =~ ${dependency_pattern} ]]; then
        echo "Missing Ubuntu 26.04 Qt dependency: ${qt_library}" >&2
        exit 1
    fi
done
dpkg-deb --info "${package}"
(cd dist && sha256sum ./*.deb > SHA256SUMS)
