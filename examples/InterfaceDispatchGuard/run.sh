#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
root=$(cd ../../.. && pwd)
slot=/home/anders/Projects/AmLangCompilerEnv/tools/build-slot.sh
export TMPDIR="$root/scratch/tmp"
export JAVA_TOOL_OPTIONS="-Djava.io.tmpdir=$TMPDIR"
ulimit -c 0

check() {
    local name=$1
    shift
    local log="$TMPDIR/interface-dispatch-guard-$name.log"
    local status=0
    "$slot" "$@" run . -bt linux-x64 -lpp "$root" >"$log" 2>&1 || status=$?
    if [[ "$status" == 0 ]] || ! grep -F 'AmLang: missing interface dispatch table for Probe.Dispatch' "$log"; then
        cat "$log"
        return 1
    fi
}

check v1 java -jar "$root/am-lang-compiler-code/target/amlc-latest.jar"
check v2 "$root/am-lang-compiler-code-v2/builds/linux-x64/bin/app"
