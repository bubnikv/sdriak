#!/bin/bash
set -e
cd /root

# VOLK_PACKAGE: volk library package name (libvolk2-dev or libvolk-dev)
# EXTRA_APT: space-separated extra apt packages (e.g. ca-certificates)
# CURL_SOURCE: 'system' uses the distro libcurl; 'bundled' forces deps to
# build libcurl from source with the bundled MbedTLS backend.
VOLK_PACKAGE=${VOLK_PACKAGE:-libvolk2-dev}
CURL_SOURCE=${CURL_SOURCE:-system}

CURL_DEP_ARG=""
# System builds link the distro libcurl; bundled builds use MbedTLS, so both
# libcurl and OpenSSL development packages are dead weight there.
CURL_APT="libcurl4-openssl-dev"
if [ "$CURL_SOURCE" = "bundled" ]; then
    CURL_DEP_ARG="-DSDRPP_DEP_FORCE_BUNDLED=libcurl"
    CURL_APT=""
fi

# apt-get update immediately before install is not enough: when the archive is
# mid-publish, the index can still reference a package revision whose .deb was
# already pruned from the pool, and the install 404s (Acquire::Retries only
# retries transient errors, not 404). Wipe the lists and retry the whole
# update+install cycle so the second attempt sees the post-publish index.
apt_install_with_refresh() {
    local attempt fmt_candidate
    local packages
    for attempt in 1 2 3; do
        rm -rf /var/lib/apt/lists/*
        if apt-get -o Acquire::Retries=3 update; then
            packages=("$@")
            fmt_candidate=$(LC_ALL=C apt-cache policy libfmt-dev | awk '$1 == "Candidate:" { print $2; exit }')
            if [ -n "$fmt_candidate" ] && [ "$fmt_candidate" != '(none)' ] && \
               dpkg --compare-versions "${fmt_candidate#*:}" ge 12; then
                packages+=(libfmt-dev)
            fi
            if apt-get -o Acquire::Retries=3 install -y "${packages[@]}"; then
                return 0
            fi
        fi
        echo "APT install failed (attempt ${attempt}/3), likely an archive sync race; retrying with a fresh index..." >&2
        sleep $((attempt * 20))
    done
    return 1
}

# Install dependencies and tools. ca-certificates must exist before bundled
# curl configures: MbedTLS supplies no trust store and curl bakes in the path.
apt_install_with_refresh build-essential cmake git pkg-config ca-certificates libfftw3-dev libglfw3-dev ${VOLK_PACKAGE} liborc-0.4-dev libzstd-dev ${CURL_APT} libairspy-dev libairspyhf-dev \
    libiio-dev libad9361-dev librtaudio-dev libhackrf-dev librtlsdr-dev libbladerf-dev liblimesuite-dev p7zip-full wget portaudio19-dev \
    libcodec2-dev libflac-dev libopus-dev libogg-dev autoconf libtool xxd ${EXTRA_APT}

# Older base images (Debian bullseye, Ubuntu focal) ship a cmake too old for
# the --preset CLI (3.19+) and CMakePresets v3 (3.21+) that deps/ relies on.
# Pull a current cmake from PyPI when apt's is too old. PEP 668 isn't enforced
# on these distros so a plain `pip install` is fine.
CMAKE_VER=$(cmake --version 2>/dev/null | head -n1 | awk '{print $3}')
if [ -n "$CMAKE_VER" ]; then
    CMAKE_MAJOR=$(echo "$CMAKE_VER" | cut -d. -f1)
    CMAKE_MINOR=$(echo "$CMAKE_VER" | cut -d. -f2)
    if [ "$CMAKE_MAJOR" -lt 3 ] || { [ "$CMAKE_MAJOR" -eq 3 ] && [ "$CMAKE_MINOR" -lt 21 ]; }; then
        echo "apt cmake $CMAKE_VER is too old for deps/ presets; upgrading via pip"
        apt_install_with_refresh --no-install-recommends python3-pip
        python3 -m pip install --no-cache-dir cmake
        hash -r
    fi
fi

# Allow git commands on the volume-mounted repo (git ≥ 2.35.2 safe.directory check)
git config --global --add safe.directory /root/sdriak

cd sdriak

# SANITIZER: 'thread' or 'address' builds the tests with that sanitizer and runs
# them, without packaging. Every process writes its reports to
# build/sanitizer-reports/<program>.<pid>, also when the test itself passes; a
# report makes the program exit with an error, so its test fails.
if [ -n "$SANITIZER" ]; then
    case "$SANITIZER" in
        thread) SANITIZER_PRESET=ci-linux-tsan ;;
        address) SANITIZER_PRESET=ci-linux-asan ;;
        *) echo "SANITIZER must be 'thread' or 'address', not '$SANITIZER'" >&2; exit 1 ;;
    esac
    cmake --preset "$SANITIZER_PRESET" ${CURL_DEP_ARG}
    make -C build -k -j"$(nproc)" all test_runners
    REPORTS=$PWD/build/sanitizer-reports
    mkdir -p "$REPORTS"
    export TSAN_OPTIONS="log_path=$REPORTS/report:log_exe_name=1:second_deadlock_stack=1"
    export ASAN_OPTIONS="log_path=$REPORTS/report:log_exe_name=1"
    # Two at a time: the instrumented tests are several times slower, and many
    # of them have time limits of a few seconds.
    cd build
    ctest -j2 --output-on-failure --no-tests=error --timeout 900 -E '^convolutional_'
    exit 0
fi

cmake --preset ci-linux-deb ${CURL_DEP_ARG}
cd build
make VERBOSE=1 -j"$(nproc)"
cpack

cd ..
mv build/sdriak_debian_pkg.deb .

# The tests are switched on only after packaging, in the same build tree: the
# package is built exactly as without them, and only the tests are added.
# convolutional_* (bundled libcorrect) compares a randomly seeded error rate
# with a limit, so it fails by chance. libcorrect's runners are not part of the
# default target outside MSVC, hence test_runners.
if [ "$RUN_TESTS" = "true" ]; then
    cmake -DOPT_BUILD_TESTS=ON build
    # -k: one run reports every test that does not compile, not only the first.
    make -C build -k -j"$(nproc)" all test_runners
    (cd build && ctest -j"$(nproc)" --output-on-failure --no-tests=error --timeout 300 -E '^convolutional_')
fi
