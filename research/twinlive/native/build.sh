#!/bin/sh
# QNX SDP host, or Linux with CC=cc TARGET=host.
set -eu
cd "$(dirname "$0")"
mkdir -p build
if [ "${TARGET:-qnx}" = host ]; then
    "${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror -Wshadow twin_source.c -o build/twin_source_host -lm
else
    qcc "-V${VARIANT:-gcc_ntox86_64}" -D_QNX_SOURCE -std=c11 -O2 -Wall -Wextra -Werror -Wshadow twin_source.c -o build/twin_source -lm
fi
