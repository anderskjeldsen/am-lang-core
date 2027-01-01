#!/usr/bin/env bash
# Pass the path to the built regression program.
set -euo pipefail
"$1" | cmp - <(printf '\303\251\000\303\245a\000b\n')
