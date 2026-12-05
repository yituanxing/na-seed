#!/bin/sh
# Diagnostic only: reconstruct two paired XFWM builds, not a stock APK.
set -eu
if [ "$#" -ne 2 ]; then
    echo "usage: $0 <vanilla|fix|--verify-assets> <work-output-dir>" >&2
    exit 2
fi
mode=$1
case "$mode" in vanilla|fix|--verify-assets) ;; *) exit 2 ;; esac
out=$2
mkdir -p -- "$out"
out=$(cd -- "$out" && pwd -P)
scratch=$(mktemp -d "$out/.building-xfwm-XXXXXX")
image=
cid=
cleanup() {
    if [ -n "$cid" ]; then docker rm -f "$cid" >/dev/null 2>&1 || :; fi
    if [ -n "$image" ]; then docker image rm "$image" >/dev/null 2>&1 || :; fi
    rm -rf -- "$scratch"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
test ! -e "$out/xfwm4" && test ! -L "$out/xfwm4"
test ! -e "$out/xfwm4-build-manifest.txt" && test ! -L "$out/xfwm4-build-manifest.txt"
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
fetch() {
    curl --proto '=https' --proto-redir '=https' -fLsS --retry 3 --max-time 180 -o "$2" "$1"
}
hash() {
    printf '%s  %s\n' "$1" "$2" | sha256sum -c -
}

assets="$scratch/assets"
mkdir "$assets"
upstream=a58b63e49397aa0d8d1dcf0636be93c8bb5926779aef5165e0852890190dcf06
downstream=24025ba46781fd7147f3178202530aafc2c6500d2a5472b815ea909890a10ba9
recipe=64db82a335759244151728e2ffa4e61658889ad6a522c4c9211a46f92070b7a3
fix=65c76351e683c605f92d0258aa5de32738b681af7522340c6896cc2239246593
alpine=7f483b63722c9da91206a648175fdbbbf1cf0f5dc1868364a66007204618c961
release=3.23.7
raw_aports=https://raw.githubusercontent.com/alpinelinux/aports/3.23-stable/community/xfwm4
fetch 'https://archive.xfce.org/src/xfce/xfwm4/4.20/xfwm4-4.20.0.tar.bz2' "$assets/source.tar.bz2"
fetch "$raw_aports/APKBUILD" "$assets/APKBUILD"
fetch "$raw_aports/compositor-render-full-screen-after-startup.patch" "$assets/distro.patch"
cp -- "$here/xfwm4-4.20.0-initial-default-notify.patch" "$assets/fix.patch"
hash "$upstream" "$assets/source.tar.bz2"
hash "$recipe" "$assets/APKBUILD"
hash "$downstream" "$assets/distro.patch"
hash "$fix" "$assets/fix.patch"
if [ "$mode" = --verify-assets ]; then
    mkdir "$scratch/source"
    tar -xjf "$assets/source.tar.bz2" -C "$scratch/source"
    (
        cd "$scratch/source/xfwm4-4.20.0"
        patch --batch --forward --fuzz=0 -p1 < "$assets/distro.patch"
        patch --batch --forward --fuzz=0 -p1 < "$assets/fix.patch"
        hash 7f612693563a4ad0f06c2d929c3b801f0b1cb75e3f83d8eef19504c7a271ea39 src/settings.c
    )
    echo ALPINE_XFWM_CANDIDATE_ASSETS_VERIFIED
    exit 0
fi

command -v docker >/dev/null
command -v readelf >/dev/null
fetch "https://dl-cdn.alpinelinux.org/alpine/v3.23/releases/x86_64/alpine-minirootfs-$release-x86_64.tar.gz" "$scratch/alpine.tar.gz"
hash "$alpine" "$scratch/alpine.tar.gz"
printf '%s\n' "$mode" >"$assets/mode"
{
    echo "alpine_version=$release"
    echo "alpine_sha256=$alpine"
    echo "upstream_sha256=$upstream"
    echo "alpine_apkbuild_sha256=$recipe"
    echo "alpine_downstream_patch_sha256=$downstream"
    echo "startup_fix_patch_sha256=$fix"
    printf 'builder_sha256=%s\n' "$(sha256sum "$0" | cut -d ' ' -f 1)"
} > "$assets/common"
cat > "$assets/build.sh" <<'INNER'
#!/bin/sh
set -eu
umask 022
export LC_ALL=C TZ=UTC SOURCE_DATE_EPOCH=1734800000
test "$(uname -m)" = x86_64
cd /tmp/xfwm-input
mode=$(cat mode)
# Names and configure flags from the exact pinned Alpine 3.23 APKBUILD.
# Use the normal, signature-checking Alpine package client. Lists for both
# experimental lanes must match exactly before interpreting their results.
apk add --no-cache build-base patch pkgconf intltool libepoxy-dev libwnck3-dev \
    libxcomposite-dev libxdamage-dev libxfce4ui-dev libxfixes-dev libxpresent-dev \
    libxrandr-dev libxrender-dev
adduser -D builder
mkdir /tmp/xfwm-build /tmp/xfwm-output
chown builder /tmp/xfwm-build /tmp/xfwm-output
su -s /bin/sh -c '/bin/sh /tmp/xfwm-input/compile.sh' builder
test -x /tmp/xfwm-output/xfwm4
INNER
cat > "$assets/compile.sh" <<'INNER'
#!/bin/sh
set -eu
umask 022
export LC_ALL=C TZ=UTC SOURCE_DATE_EPOCH=1734800000
export CFLAGS='-Os -fomit-frame-pointer -flto=auto'
inputs=/tmp/xfwm-input
out=/tmp/xfwm-output
cd /tmp/xfwm-build
tar -xjf "$inputs/source.tar.bz2"
cd xfwm4-4.20.0
patch --batch --forward --fuzz=0 -p1 <"$inputs/distro.patch"
case "$(cat "$inputs/mode")" in
    vanilla) ;;
    fix) patch --batch --forward --fuzz=0 -p1 <"$inputs/fix.patch" ;;
    *) exit 2 ;;
esac
triplet=$(cc -dumpmachine)
test "$triplet" = x86_64-alpine-linux-musl
# This produces an executable candidate, not a signed Alpine package.
set -- "--build=$triplet" "--host=$triplet" --prefix=/usr --sysconfdir=/etc \
    --libexecdir=/usr/lib --localstatedir=/var --disable-static --enable-compositor \
    --enable-poswin --enable-startup-notification --enable-xpresent --enable-xsync
{
    cat "$inputs/common"
    printf 'CFLAGS=%s\n' "$CFLAGS"
    printf 'SOURCE_DATE_EPOCH=%s\n' "$SOURCE_DATE_EPOCH"
    printf 'configure=%s\n' "$*"
    printf 'compiler=%s\n' "$(cc -dumpfullversion -dumpversion)"
    printf 'apk_repositories_sha256=%s\n' "$(sha256sum /etc/apk/repositories | cut -d ' ' -f 1)"
    echo 'APK_BUILD_DEPENDENCIES_BEGIN'
    apk info -v | sort
    echo 'APK_BUILD_DEPENDENCIES_END'
} > "$out/common"
./configure "$@"
make -j2
test -x src/xfwm4
install -m 0755 src/xfwm4 "$out/xfwm4"
strip --strip-unneeded "$out/xfwm4"
{
    printf 'candidate=%s\n' "$(cat "$inputs/mode")"
    printf 'build_comparability_sha256=%s\n' "$(sha256sum "$out/common" | cut -d ' ' -f 1)"
    printf 'settings_source_sha256=%s\n' "$(sha256sum src/settings.c | cut -d ' ' -f 1)"
    printf 'candidate_sha256=%s\n' "$(sha256sum "$out/xfwm4" | cut -d ' ' -f 1)"
    cat "$out/common"
} >"$out/xfwm4-build-manifest.txt"
INNER

image="naseed-xfwm-candidate:$(basename "$scratch" | tr '[:upper:]' '[:lower:]' | tr -cd 'a-z0-9-')-$$"
docker import --platform linux/amd64 "$scratch/alpine.tar.gz" "$image" >/dev/null
cid=$(docker create --platform linux/amd64 "$image" /bin/sh /tmp/xfwm-input/build.sh)
docker cp "$assets/." "$cid:/tmp/xfwm-input"
docker start -a "$cid"
test "$(docker inspect --format='{{.State.ExitCode}}' "$cid")" = 0
docker cp "$cid:/tmp/xfwm-output/xfwm4" "$scratch/xfwm4"
docker cp "$cid:/tmp/xfwm-output/xfwm4-build-manifest.txt" "$scratch/manifest"
test -f "$scratch/xfwm4" && test ! -L "$scratch/xfwm4"
test -f "$scratch/manifest" && test ! -L "$scratch/manifest"
LC_ALL=C readelf -h "$scratch/xfwm4" | grep -Eq 'Machine:.*X86-64'
LC_ALL=C readelf -lW "$scratch/xfwm4" | grep -Fq '/lib/ld-musl-x86_64.so.1]'
digest=$(sha256sum "$scratch/xfwm4" | cut -d ' ' -f 1)
grep -Fxq "candidate_sha256=$digest" "$scratch/manifest"
grep -Fxq "candidate=$mode" "$scratch/manifest"
grep -Eq '^build_comparability_sha256=[a-f0-9]{64}$' "$scratch/manifest"
install -m 0644 "$scratch/manifest" "$scratch/manifest-published"
chmod 0755 "$scratch/xfwm4"
# A reused/stale output is refused and no half-built executable is exposed.
ln -- "$scratch/manifest-published" "$out/xfwm4-build-manifest.txt"
if ! ln -- "$scratch/xfwm4" "$out/xfwm4"; then
    rm -f -- "$out/xfwm4-build-manifest.txt"
    exit 1
fi
cat "$out/xfwm4-build-manifest.txt"
