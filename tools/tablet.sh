#!/bin/sh
# Build for the tablet and optionally run something there over SSH.
#   tools/tablet.sh build
#   tools/tablet.sh run <program> [args...]
set -e
top=$(cd "$(dirname "$0")/.." && pwd)
host=${TABLET:-root@172.16.42.1}
in_container() {
	podman run --rm --platform linux/arm/v7 --security-opt label=disable \
		-v "$top:/src" -w /src localhost/etnablit-armv7 "$@"
}
case "$1" in
build)
	[ -d "$top/build-armv7" ] || in_container meson setup build-armv7 --buildtype=release
	in_container meson compile -C build-armv7
	;;
run)
	shift
	prog=$1; shift
	bin=$(find "$top/build-armv7" -maxdepth 1 -type f -name "$prog")
	[ -n "$bin" ] || { echo "no such program: $prog" >&2; exit 1; }
	ssh "$host" 'mkdir -p /tmp/etnablit'
	scp -qO "$bin" "$host:/tmp/etnablit/"
	ssh "$host" "/tmp/etnablit/$prog $*"
	;;
*)
	sed -n 's/^# \{0,1\}//p' "$0" | tail -n +2
	exit 1
	;;
esac
