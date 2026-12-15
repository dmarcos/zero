#!/bin/sh
# Downloads NVIDIA's signed firmware for the GB202, version 570.190. The card doesn't run anything else.
set -e
cd "$(dirname "$0")"
mkdir -p data
URL=https://github.com/tinygrad/open-gpu-kernel-modules/releases/download/firmware-570.190

get() { # name on the server, name here, sha256
    if ! echo "$3  data/$2" | shasum -a 256 -c - >/dev/null 2>&1; then
        curl -fL --progress-bar -o "data/$2.part" "$URL/$1"
        echo "$3  data/$2.part" | shasum -a 256 -c - >/dev/null || { echo "$1: wrong checksum"; rm "data/$2.part"; exit 1; }
        mv "data/$2.part" "data/$2"
    fi
    echo "data/$2 ok"
}
get ga102-gsp-570.190.bin        gsp-570.190.bin              eb92d12eef04eafac12e31f50ebef097aa236cb389ac651496f8f12e38d1aadd
get gb202-fmc-570.190.bin        gb202-fmc-570.190.bin        e0950cdd16fe7045adbce11543f5b6d13146fca89e78158a9ab07d28dcbe576a
get gb202-bootloader-570.190.bin gb202-bootloader-570.190.bin e5e505fb453bcd618a4966464aa601e97a1ced2b1d450cab5bcb69e4043dc7f2
