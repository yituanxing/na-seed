#!/bin/sh
# Shared literal with uname(2); refuse missing/multiple/unsafe definitions.
set -eu
test "$#" -eq 1
release=$(sed -n 's/^#define NAS_UTS_RELEASE "\([0-9][0-9A-Za-z._-]*\)"$/\1/p' "$1")
case "$release" in
    ''|*[!0-9A-Za-z._-]*)
        echo 'invalid or ambiguous NAS_UTS_RELEASE' >&2
        exit 2 ;;
esac
printf '%s\n' "$release"
