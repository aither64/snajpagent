#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu

changed=false
base=
if [ "$#" -eq 0 ]; then
    :
elif [ "$#" -eq 1 ] && [ "$1" = "--changed" ]; then
    changed=true
elif [ "$#" -eq 1 ] && [ "${1#--changed=}" != "$1" ]; then
    changed=true
    base=${1#--changed=}
elif [ "$#" -eq 2 ] && [ "$1" = "--changed" ]; then
    changed=true
    base=$2
else
    echo "usage: $0 [--changed <base>]" >&2
    exit 2
fi
if [ "$changed" = true ] && [ -z "$base" ]; then
    echo "$0: --changed requires an explicit base revision" >&2
    exit 2
fi

dir=$(CDPATH= cd "$(dirname "$0")" && pwd)
fail=0

find src tests tools -type f \( -name '*.c' -o -name '*.h' -o -name '*.sh' \) -print |
{
    bad=0
    while IFS= read -r file; do
        case "$file" in
        *.c|*.h)
            awk -v file="$file" '
                NR == 1 && $0 != "/* SPDX-License-Identifier: GPL-2.0-only */" {
                    print file ":1: expected GPL-2.0-only SPDX header" > "/dev/stderr"
                    bad = 1
                }
                index($0, "\r") {
                    print file ":" NR ": carriage return" > "/dev/stderr"
                    bad = 1
                }
                index($0, "\t") {
                    print file ":" NR ": tab character" > "/dev/stderr"
                    bad = 1
                }
                /[[:blank:]]$/ {
                    print file ":" NR ": trailing whitespace" > "/dev/stderr"
                    bad = 1
                }
                $0 == "" && blank {
                    print file ":" NR ": repeated blank line" > "/dev/stderr"
                    bad = 1
                }
                $0 == "" && prev ~ /\{[[:space:]]*$/ {
                    print file ":" NR ": blank line after an opening brace" > "/dev/stderr"
                    bad = 1
                }
                prev == "" && $0 ~ /^[[:space:]]*\}[[:space:]]*$/ {
                    print file ":" (NR - 1) ": blank line before a closing brace" > "/dev/stderr"
                    bad = 1
                }
                { blank = $0 == ""; prev = $0 }
                END { exit bad }
            ' "$file" || bad=1
            test "$(tail -c 1 "$file" | wc -l | tr -d ' ')" = 1 || {
                echo "missing final newline: $file" >&2
                bad=1
            }
            ;;
        *.sh)
            grep -q 'SPDX-License-Identifier: GPL-2.0-only' "$file" || {
                echo "missing GPL-2.0-only SPDX tag: $file" >&2
                bad=1
            }
            ;;
        esac
    done
    exit "$bad"
} || fail=1

if [ "$changed" = true ]; then
    python3 "$dir/check_style.py" --changed "$base" || fail=$?
else
    python3 "$dir/check_style.py" || fail=$?
fi

if [ "$fail" -ne 0 ]; then
    exit "$fail"
fi

printf '%s\n' 'stylecheck: ok'

# Ordinary requests use the shared cache-key derivation. The supervised IRC reply
# request has no shared prefix and supplies neither a cache key nor a continuation.
# Require each new request producer to declare which contract it follows.
envelopes=$(grep -l '"store", 0, "stream", 1' src/*.c | sort | tr '\n' ' ')
test "$envelopes" = "src/app_compact.c src/app_irc_attention.c src/context.c " || {
    echo "unexpected provider request envelope set: $envelopes" >&2
    exit 1
}
for file in src/app_compact.c src/context.c; do
    grep -q '"prompt_cache_key"' "$file" || {
        echo "$file builds a provider request envelope without prompt_cache_key" >&2
        exit 1
    }
done
if grep -q '"prompt_cache_key"' src/app_irc_attention.c; then
    echo "the private IRC request must not set a prompt cache key" >&2
    exit 1
fi
grep -q 'snag_context_cache_key' src/context.h || {
    echo "src/context.h must declare the shared cache key derivation" >&2
    exit 1
}
grep -q 'snag_context_cache_key(' src/app_compact.c || {
    echo "the compaction request must take its key from the shared derivation" >&2
    exit 1
}
