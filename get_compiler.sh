#!/bin/sh
# Downloads NAK, Mesa's shader compiler for NVIDIA GPUs, prebuilt: the package tinymesa from PyPI.
# Only needed to change the code that runs on the GPU.
set -e
cd "$(dirname "$0")"
URL=https://files.pythonhosted.org/packages/9d/c8/ad3c2ff59fbfb9f56fda7c951100a8db147b49dadb63064a82c90c10e2fc/tinymesa-25.2.7.2-py3-none-macosx_14_0_arm64.whl
SHA256=c93e4c1779d9e5de54263169a3565aa350be1a27d4112a40a34c62d9574feee0

mkdir -p compiler
curl -fL --progress-bar -o compiler/tinymesa.zip.part "$URL"
echo "$SHA256  compiler/tinymesa.zip.part" | shasum -a 256 -c - >/dev/null || { echo "wrong checksum"; rm compiler/tinymesa.zip.part; exit 1; }
unzip -jqo compiler/tinymesa.zip.part tinymesa/libtinymesa.dylib -d compiler
rm compiler/tinymesa.zip.part
echo "compiler/libtinymesa.dylib ok"
