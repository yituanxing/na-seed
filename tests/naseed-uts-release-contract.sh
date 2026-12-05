#!/bin/sh
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat > "$tmp/show.c" <<'C'
#include <stdio.h>
#include "kernel/uts.h"
int main(void) { return puts(NAS_UTS_RELEASE) < 0; }
C
cc -std=c11 -Wall -Wextra -Werror -I . "$tmp/show.c" -o "$tmp/show"
test "$("$tmp/show")" = "$(sh tests/naseed-uts-release.sh kernel/uts.h)"
expect_bad() {
    if sh tests/naseed-uts-release.sh "$1" > "$tmp/bad.out" 2>/dev/null; then
        echo "accepted invalid version fixture $1" >&2
        exit 1
    fi
    test ! -s "$tmp/bad.out"
}
: > "$tmp/missing.h"
printf '%s\n' '#define NAS_UTS_RELEASE "2/../../etc"' > "$tmp/path.h"
printf '%s\n' '#define NAS_UTS_RELEASE "2.6"' '#define NAS_UTS_RELEASE "2.6"' > "$tmp/duplicate.h"
expect_bad "$tmp/missing.h"
expect_bad "$tmp/path.h"
expect_bad "$tmp/duplicate.h"
echo NASEED_UTS_RELEASE_CONTRACT_PASS
