#!/bin/sh
# embed.sh <symbol> <file>: print a C file defining `const char <symbol>[]` with the file's bytes + NUL.
set -eu
echo "/* generated from $2 */"
echo "const char $1[] = {"
od -An -v -tx1 "$2" | sed -e 's/ *\([0-9a-f][0-9a-f]\)/0x\1,/g'
echo "0x00};"
