#!/bin/sh
# Run the PC tests with memory and undefined behaviour checks, in a container.
#   tools/check-pc.sh [seconds] [seed]
set -e
top=$(cd "$(dirname "$0")/.." && pwd)
podman run --rm --security-opt label=disable -v "$top:/src:ro" -w /tmp localhost/etnablit-pc sh -ec '
meson setup b /src --buildtype=debugoptimized -Db_sanitize=address,undefined -Db_lundef=false >/dev/null
meson compile -C b >log 2>&1 || { cat log; exit 1; }
grep warning: log || true
export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
b/test_reference
b/test_plan "$@" >plan.log 2>&1 & plan=$!
b/test_stream "$@" || failed=1
wait $plan || failed=1
cat plan.log
[ -z "$failed" ]' sh "$@"
