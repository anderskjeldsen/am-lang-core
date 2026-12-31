#!/bin/sh
# focos_link.sh LINK-COMMAND ARGS...
# Links a focOS module with the given command, then makes it smaller with
# focos_slim.pl. The module keeps all it needs for the loader.
"$@" || exit $?
out=
prev=
for a in "$@"; do
    [ "$prev" = -o ] && out=$a
    prev=$a
done
[ -n "$out" ] || exit 0
exec perl "$(dirname "$0")/focos_slim.pl" "$out"
