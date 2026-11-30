#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause
#
# Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
#
# nm for genassym.sh and genoffset.sh on wasm. They read the sizes of
# common symbols ("value C name", where the value is the size), but wasm
# has no common symbols: genassym.c is compiled with -fno-common, and this
# prints each sized data symbol in the common-symbol format instead.
# Usage: genassym-nm.sh NM [nm flags...] objfile

set -o pipefail
nm=$1
shift
"$nm" -S "$@" | awk 'NF == 4 { print $2, "C", $4 }'
