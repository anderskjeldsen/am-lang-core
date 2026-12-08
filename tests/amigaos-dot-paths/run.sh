#!/usr/bin/env bash
set -euo pipefail

FIXTURE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WORKSPACE_DIR="$(cd "$FIXTURE_DIR/../../.." && pwd)"
AMLC_JAR="${AMLC_JAR:-$WORKSPACE_DIR/amlc.jar}"
RUNNER="${RUNNER:-$WORKSPACE_DIR/amiberry-headless/run.sh}"
STAGE="$(mktemp -d "${TMPDIR:-/tmp}/amlang-dot-paths.XXXXXX")"

cd "$FIXTURE_DIR"
rm -f builds/amigaos-docker/bin/app
java -jar "$AMLC_JAR" build . -bt amigaos-docker
cp builds/amigaos-docker/bin/app "$STAGE/app"
mkdir -p "$STAGE/framework" "$STAGE/work/sibling" "$STAGE/work/proj/sub"
for dir in "$STAGE" "$STAGE/framework" "$STAGE/work" "$STAGE/work/sibling" "$STAGE/work/proj/sub"; do
    printf 'x\n' > "$dir/marker"
done
printf 'Assign FW: DH1:framework\ncd DH1:work/proj\nDH1:app >DH1:output.log\n' > "$STAGE/app_starter"
printf 'Fixture staging and retained logs: %s\n' "$STAGE"
"$RUNNER" "$STAGE" "${RUN_TIMEOUT:-120}"
if ! grep -q '^AMIGAOS-DOT-PATHS PASSED' "$STAGE/output.log"; then
    cat "$STAGE/output.log"
    exit 1
fi
