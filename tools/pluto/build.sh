#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
#
# rdofradio and rdofsdr for a PlutoSDR or Pluto+ as it comes, firmware v0.3x: nothing to
# install on it. Built in Debian 9's container, whose glibc (2.24) is older than the firmware's (2.25), against
# the firmware's own libiio and libad9361 (from ADI's sysroot for v0.38: their headers and libraries, nothing
# else), and libmosquitto 2.1 (EPL-2.0 / EDL-1.0) built here and linked in statically, without TLS (the firmware has
# no OpenSSL), with the cJSON its build needs (MIT). With pffft, the web page, MQTT, no SoapySDR.
#
#   tools/pluto/build.sh [spi-flash|full]     on an x86_64 host with Docker; output in build/pluto/
#
# Two builds, each with its own install bundle (tools/pluto/bundle/README.md):
# - flash (the default): fits the Pluto's settings flash. The repeater, the transceiver and the trunked site, with the
#   web page and MQTT; no bench, measure op, simulators, trunked site on a modem alone or web languages.
#   build/pluto/rdof-pluto.tar.gz (rdofradio, rdofsdr, rdofchz, to try from /tmp) and
#   build/pluto/rdof-pluto-bundle-VERSION.tar.gz.
# - full: everything, too big for the flash: it runs from the SD card's RDOF partition or from RAM.
#   build/pluto/full/rdof-pluto-full.tar.gz and build/pluto/rdof-pluto-full-bundle-VERSION.tar.gz.
# Then: scp -O build/pluto/rdof-pluto.tar.gz root@192.168.2.1:/tmp (password analog), and on the Pluto
#   cd /tmp && gunzip -c rdof-pluto.tar.gz | tar -xf - && ./rdofradio --iio local: --allow-tx ... --web 0.0.0.0:8080
# VERSION is $RDOF_VERSION, else git describe, else "dev". Each part can be set apart from the build's choice:
# - RDOF_PLUTO_WEB=OFF leaves the web page out (--web is then accepted and ignored).
# - RDOF_PLUTO_BENCH: the bench's line protocol, --bench (docs/spec/bench-api.md 14); without it --bench's port answers
#   every request with an error.
# - RDOF_PLUTO_MEAS (off, basic or full): the bench's measure op (14.12). Basic measures power, fm and cal; full adds
#   acp, spurs, harmonics, sweep and ramp, and the bench's specialized ops: the p25 mode, fsk4's air on a modem and
#   the site op.
# - RDOF_PLUTO_SIM: the simulators for tests (--sim-sdr, --sim-ext, --sim-air, --air-ms, --mmdvm sim-hat).
# - RDOF_PLUTO_TIER3=OFF leaves the trunked site out; RDOF_PLUTO_T3_ALONE adds the trunked site on an MMDVM modem
#   with no SDR (the Pluto is an SDR).
# - RDOF_PLUTO_LANGS: the web page's languages besides English (all, or codes: "zh es"; docs/translating.md).
# The bench is most of the difference: rdofradio.xz 671 KB with it and the simulators, 531 KB without either.
set -euo pipefail
KIND=${1:-spi-flash}
case $KIND in
spi-flash) SFX= DEF_ON=OFF DEF_MEAS=off DEF_LANGS=none ;;
full) SFX=-full DEF_ON=ON DEF_MEAS=full DEF_LANGS=all ;;
*) echo "usage: $0 [spi-flash|full]" >&2; exit 2 ;;
esac
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=$ROOT/build/pluto
DL=$OUT/dl
mkdir -p "$DL"

SYSROOT_URL=https://github.com/analogdevicesinc/plutosdr-fw/releases/download/v0.38/sysroot-v0.38.tar.gz
SYSROOT_SHA=b99b9c9c833bd7e44037cc97b3670a578b21636f244657be9f338a17cabd8223
CMAKE_URL=https://github.com/Kitware/CMake/releases/download/v3.27.9/cmake-3.27.9-linux-x86_64.tar.gz
MOSQ_URL=https://mosquitto.org/files/source/mosquitto-2.1.2.tar.gz
MOSQ_SHA=fd905380691ac65ea5a93779e8214941829e3d6e038d5edff9eac5fd74cbed02
# Rust (stable, minimal) for rust/: the modules that run in place of their C. Installed once, into build/pluto/rust;
# Thumb-2, as the C (tools/pluto/armhf.cmake)
RUSTUP_URL=https://static.rust-lang.org/rustup/dist/x86_64-unknown-linux-gnu/rustup-init
RUST_TARGET=thumbv7neon-unknown-linux-gnueabihf
CJSON_URL=https://github.com/DaveGamble/cJSON/archive/refs/tags/v1.7.18.tar.gz
CJSON_SHA=3aa806844a03442c00769b83e99970be70fbef03735ff898f4811dd03b9f5ee5
[ -f "$DL/sysroot.tar.gz" ] || curl -fL -o "$DL/sysroot.tar.gz" "$SYSROOT_URL"
echo "$SYSROOT_SHA  $DL/sysroot.tar.gz" | sha256sum -c -
[ -f "$DL/cmake.tar.gz" ] || curl -fL -o "$DL/cmake.tar.gz" "$CMAKE_URL"
[ -f "$DL/mosquitto-2.1.2.tar.gz" ] || curl -fL -o "$DL/mosquitto-2.1.2.tar.gz" "$MOSQ_URL"
echo "$MOSQ_SHA  $DL/mosquitto-2.1.2.tar.gz" | sha256sum -c -
[ -f "$DL/cjson-1.7.18.tar.gz" ] || curl -fL -o "$DL/cjson-1.7.18.tar.gz" "$CJSON_URL"
echo "$CJSON_SHA  $DL/cjson-1.7.18.tar.gz" | sha256sum -c -
[ -f "$DL/rustup-init" ] || { curl -fL -o "$DL/rustup-init" "$RUSTUP_URL" && chmod +x "$DL/rustup-init"; }
if [ ! -f "$OUT/libs/usr/include/iio.h" ]; then
    rm -rf "$OUT/libs" && mkdir -p "$OUT/libs/usr/lib" "$OUT/libs/usr/include"
    tar -xzf "$DL/sysroot.tar.gz" -C "$OUT/libs" --wildcards 'staging/usr/lib32/libiio.so*' \
        'staging/usr/lib32/libad9361.so*' staging/usr/include/iio.h staging/usr/include/ad9361.h
    mv "$OUT"/libs/staging/usr/lib32/* "$OUT/libs/usr/lib/"
    mv "$OUT"/libs/staging/usr/include/* "$OUT/libs/usr/include/"
    rm -rf "$OUT/libs/staging"
fi

VERSION=${RDOF_VERSION:-$(git -C "$ROOT" describe --always --tags --dirty 2>/dev/null || echo dev)}
# The Rust at opt-level "z" here (the profile's "s" elsewhere): 12 KB less xz (2026-11-21: 611 KB against 624 KB)
# for the same CPU on the Pluto (rdofradio 752 against 737 ticks in 20 s, receiving)
docker run --rm -v "$ROOT":/src:ro -v "$OUT":/out -e RDOF_PLUTO_LIBS=/out/libs -e RDOF_VERSION="$VERSION" -e RDOF_PLUTO_WEB="${RDOF_PLUTO_WEB:-ON}" \
    -e RDOF_PLUTO_MEAS="${RDOF_PLUTO_MEAS:-$DEF_MEAS}" -e RDOF_PLUTO_SIM="${RDOF_PLUTO_SIM:-$DEF_ON}" \
    -e RDOF_PLUTO_TIER3="${RDOF_PLUTO_TIER3:-ON}" -e RDOF_PLUTO_T3_ALONE="${RDOF_PLUTO_T3_ALONE:-$DEF_ON}" \
    -e RDOF_PLUTO_LANGS="${RDOF_PLUTO_LANGS:-$DEF_LANGS}" -e RDOF_PLUTO_BENCH="${RDOF_PLUTO_BENCH:-$DEF_ON}" \
    -e BD="/out/build$SFX" -e BIN="/out${SFX:+/full}" -e SFX="$SFX" \
    -e CARGO_PROFILE_RELEASE_OPT_LEVEL=z -e CARGO_TARGET_THUMBV7NEON_UNKNOWN_LINUX_GNUEABIHF_RUSTFLAGS="-C relocation-model=static" \
    -e RUST_TARGET="$RUST_TARGET" -e RUSTUP_HOME=/out/rust/rustup -e CARGO_HOME=/out/rust/cargo debian:stretch bash -euo pipefail -c '
echo "deb http://archive.debian.org/debian stretch main" > /etc/apt/sources.list
apt-get -qq -o Acquire::Check-Valid-Until=false update
apt-get -qq install -y --no-install-recommends gcc-arm-linux-gnueabihf g++-arm-linux-gnueabihf libc6-dev-armhf-cross make >/dev/null
[ "$RDOF_PLUTO_LANGS" = none ] || apt-get -qq install -y --no-install-recommends python3 >/dev/null # tools/i18n.py
mkdir -p /opt/cmake && tar -xzf /out/dl/cmake.tar.gz -C /opt/cmake --strip-components=1
export PATH=/opt/cmake/bin:/out/rust/cargo/bin:$PATH
if [ ! -x /out/rust/cargo/bin/cargo ]; then
    apt-get -qq install -y --no-install-recommends ca-certificates >/dev/null
    /out/dl/rustup-init -y -q --no-modify-path --profile minimal --default-toolchain stable --target "$RUST_TARGET"
fi
rustup target list --installed | grep -qx "$RUST_TARGET" || rustup target add "$RUST_TARGET"
if [ ! -f /out/libs/usr/lib/libmosquitto_static.a ]; then
    # cJSON (MIT), which the 2.1 build needs found, then the client library alone, static, without TLS
    T=/out/thirdparty && rm -rf $T && mkdir -p $T/cjson $T/mosquitto
    tar -xzf /out/dl/cjson-1.7.18.tar.gz -C $T/cjson --strip-components=1
    cmake -S $T/cjson -B $T/cjson/build -DCMAKE_TOOLCHAIN_FILE=/src/tools/pluto/armhf.cmake -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX=/out/libs/usr -DCMAKE_INSTALL_LIBDIR=lib -DBUILD_SHARED_LIBS=OFF -DENABLE_CJSON_TEST=OFF \
        -DENABLE_TARGET_EXPORT=OFF >/dev/null
    cmake --build $T/cjson/build --target install -j"$(nproc)" >/dev/null
    tar -xzf /out/dl/mosquitto-2.1.2.tar.gz -C $T/mosquitto --strip-components=1
    # the build of the static library leaves out the include folders of the shared one (common, libcommon): in the flags.
    # Without TLS it takes its random bytes from getrandom(), which glibc has from 2.25 (the firmware has 2.25, this
    # container 2.24): the kernel call itself, in a header of our own
    mkdir -p $T/compat/sys
    printf "%s\n" "#include <sys/syscall.h>" "#include <unistd.h>" \
        "static inline long getrandom(void *b, unsigned long n, unsigned f) { return syscall(SYS_getrandom, b, n, f); }" \
        > $T/compat/sys/random.h
    sed -i "s/#  if __GLIBC_PREREQ(2, 25)/#  if 1/" $T/mosquitto/libcommon/random_common.c
    cmake -S $T/mosquitto -B $T/mosquitto/build -DCMAKE_TOOLCHAIN_FILE=/src/tools/pluto/armhf.cmake \
        -DCMAKE_BUILD_TYPE=Release -DWITH_TLS=OFF -DWITH_STATIC_LIBRARIES=ON -DWITH_BROKER=OFF -DWITH_APPS=OFF \
        -DWITH_CLIENTS=OFF -DWITH_PLUGINS=OFF -DWITH_DOCS=OFF -DWITH_TESTS=OFF -DWITH_CTRL_SHELL=OFF -DWITH_LTO=OFF \
        -DWITH_WEBSOCKETS=OFF -DWITH_SRV=OFF -DCMAKE_C_FLAGS="-I$T/compat -I$T/mosquitto/common -I$T/mosquitto/libcommon -I$T/mosquitto/deps" >/dev/null
    cmake --build $T/mosquitto/build --target libmosquitto_static -j"$(nproc)" >/dev/null
    cp $T/mosquitto/build/lib/libmosquitto_static.a /out/libs/usr/lib/
    cp -r $T/mosquitto/include/mosquitto.h $T/mosquitto/include/mqtt_protocol.h $T/mosquitto/include/mosquitto \
        /out/libs/usr/include/
    rm -rf $T
fi
# MinSizeRel (-Os): -O3 made the program 25 % bigger, past the room in flash (2026-11-18: 697 KB of xz against
# 559 KB without the web page; 768 KB against 618 KB with it); the Rust is opt-level "s" already
cmake -S /src -B $BD -DCMAKE_TOOLCHAIN_FILE=/src/tools/pluto/armhf.cmake -DCMAKE_BUILD_TYPE=MinSizeRel \
    -DRDOF_BUILD_TESTS=OFF -DRDOF_HOST_WEB=$RDOF_PLUTO_WEB -DRDOF_PFFFT=ON -DRDOF_VERSION="$RDOF_VERSION" \
    -DRDOF_RUST_TARGET="$RUST_TARGET" -DRDOF_MEAS="$RDOF_PLUTO_MEAS" -DRDOF_SIM="$RDOF_PLUTO_SIM" \
    -DRDOF_TIER3="$RDOF_PLUTO_TIER3" -DRDOF_T3_ALONE="$RDOF_PLUTO_T3_ALONE" -DRDOF_WEB_LANGS="$RDOF_PLUTO_LANGS" \
    -DRDOF_BENCH="$RDOF_PLUTO_BENCH"
cmake --build $BD --target rdofradio rdofsdr rdofchz -j"$(nproc)"
mkdir -p $BIN && cd $BIN
cp $BD/rdofradio $BD/rdofsdr $BD/rdofchz .
arm-linux-gnueabihf-strip rdofradio rdofsdr rdofchz
echo "needs:"; arm-linux-gnueabihf-readelf -d rdofradio | grep NEEDED
echo "newest glibc symbol:"; arm-linux-gnueabihf-objdump -T rdofradio | grep -oE "GLIBC_[0-9.]+" | sort -uV | tail -1
tar -czf rdof-pluto$SFX.tar.gz rdofradio rdofsdr rdofchz
chown -R '"$(id -u):$(id -g)"' /out
'

# the install bundle
BIN=$OUT${SFX:+/full}
B=rdof-pluto$SFX-bundle-$VERSION
rm -rf "$OUT/$B" && mkdir -p "$OUT/$B"
cp "$ROOT"/tools/pluto/bundle/{install.sh,run.sh,config.example.json,flags.example,README.md} "$OUT/$B/"
cp -r "$ROOT"/LICENSE "$ROOT"/LICENSES "$ROOT"/PROVENANCE.md "$OUT/$B/"
# the FPGA's bitstreams (tools/pluto/fpga/, built in rfg-pluto; MIT and ADI BSD): install.sh puts the board's on
# its SD card
if ls "$ROOT"/tools/pluto/fpga/*.bit.bin > /dev/null 2>&1; then
    mkdir -p "$OUT/$B/fpga"
    cp "$ROOT"/tools/pluto/fpga/* "$OUT/$B/fpga/"
fi
# xz: about 15 % smaller than gzip -9 (the Pluto's flash holds about 700 KB of program); crc32, no filter: busybox's
# unxz decodes it. lp=1,pb=1 suit Thumb-2's 2-byte units: 3 KB less than lc=2,lp=2,pb=2
xz --check=crc32 --lzma2=preset=9e,lc=3,lp=1,pb=1 -c "$BIN/rdofradio" > "$OUT/$B/rdofradio.xz"
# flash: install.sh puts it in the settings flash (896 KB: 704 KB once jffs2 keeps its 3 erase blocks, the settings
# and run.sh beside it), and run.sh's fits() wants 80 KB left after it: 605 KiB at most (96 KB free beside a 604,052 B
# image; a 632,560 B one left 68 KB and the install failed half-done). full: the SD card's RDOF partition (4 MiB at
# least) holds the new image beside the old while an update writes it. RDOF_PLUTO_MAX_XZ for a build that only runs
# from RAM
MAX=${RDOF_PLUTO_MAX_XZ:-$([ $KIND = spi-flash ] && echo 619520 || echo 1800000)}
XZ=$(wc -c < "$OUT/$B/rdofradio.xz")
if [ "$XZ" -gt "$MAX" ]; then
    echo "rdofradio.xz is $XZ bytes, over $MAX: too big for the Pluto's $([ $KIND = spi-flash ] && echo flash || echo "SD card partition")" >&2
    exit 1
fi
echo "$VERSION" > "$OUT/$B/VERSION"
chmod 755 "$OUT/$B/install.sh" "$OUT/$B/run.sh"
tar -C "$OUT" -czf "$OUT/$B.tar.gz" "$B"
rm -rf "$OUT/$B"
ls -la "$BIN"/rdofradio "$BIN"/rdofsdr "$BIN/rdof-pluto$SFX.tar.gz" "$OUT/$B.tar.gz"
echo "rdofradio.xz: $XZ bytes (at most $MAX)"
