#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# test_lean_build.sh - the modality-off combinations must keep compiling.
#
# `make check` builds only the default full profile, so a -Werror break in an
# off combination reaches the shipping line unnoticed (src/office.c did, at the
# all-off pair). This compiles every unit carrying a modality guard in the two
# off states the default build never exercises, using the project's own flags
# taken from `make -n`, and writes the objects into a temporary directory so the
# tree and its build products are left alone.

set -u

[ -f Makefile ] || { printf '%s\n' 'test_lean_build: skipped (no Makefile)'; exit 0; }
make_cmd=${MAKE:-make}
command -v "$make_cmd" >/dev/null 2>&1 || { printf '%s\n' 'test_lean_build: skipped (no make)'; exit 0; }

units=$(grep -l -E 'SNAJPAGENT_(AV|PDF|AUDIO_DEVICE|OFFICE)' src/*.c 2>/dev/null |
	sed 's#^src/##; s#\.c$##' | sort)
[ -n "$units" ] || { printf '%s\n' 'test_lean_build: skipped (no modality-guarded units)'; exit 0; }

tmp=${TMPDIR:-/tmp}/snajpagent-lean-build.$$
mkdir -p "$tmp" || { printf '%s\n' 'test_lean_build: FAIL cannot create a temp dir'; exit 1; }
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

fails=0
ok=0

compile_state() {
	desc=$1
	shift
	for u in $units; do
		cmd=$("$make_cmd" -n WITH_RESIDENT_VOICE=0 "$@" "src/$u.o" 2>/dev/null | grep -m1 -- " -c src/$u.c")
		if [ -z "$cmd" ]; then
			printf 'test_lean_build: FAIL %s: no compile rule for src/%s.o\n' "$desc" "$u"
			fails=$((fails + 1))
			continue
		fi
		run=$(printf '%s' "$cmd" | sed "s#-o src/$u.o#-o $tmp/$u.o#")
		if sh -c "$run" >"$tmp/$u.log" 2>&1; then
			ok=$((ok + 1))
		else
			printf 'test_lean_build: FAIL %s: src/%s.c: %s\n' "$desc" "$u" \
				"$(grep -m1 'error:' "$tmp/$u.log" | sed 's/.*error: //')"
			fails=$((fails + 1))
		fi
	done
}

compile_state 'all modalities off' \
	WITH_AV=0 WITH_PDF=0 WITH_AUDIO_DEVICE=0 WITH_OFFICE=0 WITH_OFFICE_COMMANDS=0
compile_state 'commanded Office, others off' \
	WITH_AV=0 WITH_PDF=0 WITH_AUDIO_DEVICE=0 WITH_OFFICE=0 WITH_OFFICE_COMMANDS=1


# Compile-only probes miss cross-unit link failures. Build and launch the actual
# workspace-free CLI in an isolated tree, even when the parent build enables VM.
(
	set -e
	mkdir -p "$tmp/minimal/src"
	cp Makefile META config.mk configure "$tmp/minimal/"
	cp src/*.c src/*.h src/*.inc "$tmp/minimal/src/"
	cd "$tmp/minimal"
	unset MAKEFLAGS MFLAGS MAKEOVERRIDES
	# Model a development shell that usually enables resident voice.
	export WITH_RESIDENT_VOICE=1
	sh ./configure --minimal
	"$make_cmd" -j2 BUILD_VERSION=0.0.0-minimal-fixture all
	[ "$(./snajpagent -V)" = 'snajpagent 0.0.0-minimal-fixture' ]
	if ./snajpagent vm > vm.log 2>&1; then exit 1; fi
	grep -Fq 'Vim mode is unavailable in this build (WITH_VM=0)' vm.log
	# A version change must reach the executable without rebuilding unrelated C objects.
	"$make_cmd" -j2 BUILD_VERSION=0.0.0-next-fixture all > version.log 2>&1 || {
		cat version.log
		exit 1
	}
	actual=$(./snajpagent -V)
	if [ "$actual" != 'snajpagent 0.0.0-next-fixture' ]; then
		printf 'test_lean_build: stale version: %s\n' "$actual"
		exit 1
	fi
	if grep -F ' -c src/base.c ' version.log; then
		printf '%s\n' 'test_lean_build: a version-only change recompiled src/base.c'
		exit 1
	fi
	"$make_cmd" -j2 BUILD_VERSION=0.0.0-next-fixture all > noop.log 2>&1
	if grep -F ' -c src/' noop.log; then
		printf '%s\n' 'test_lean_build: no-op make recompiled objects'
		exit 1
	fi
) >"$tmp/minimal.log" 2>&1
if [ "$?" -ne 0 ]; then
	tail -n 16 "$tmp/minimal.log"
	printf '%s\n' 'test_lean_build: FAIL minimal build or CLI smoke test'
	exit 1
fi
printf '%s\n' 'test_lean_build: minimal executable linked and ran'

if [ "$fails" -ne 0 ]; then
	printf 'test_lean_build: %s of %s compiles failed\n' "$fails" "$((fails + ok))"
	exit 1
fi

# The workspace-off UI should not depend on the JSON route decoder.
if ! "${NM:-nm}" -P -u "$tmp/minimal/src/ui.o" >"$tmp/ui.undefined"; then
	printf '%s\n' 'test_lean_build: FAIL workspace off: cannot inspect src/ui.o symbols'
	exit 1
fi
if grep -Eq '^_?snag_irc_conversation_read[[:space:]]' "$tmp/ui.undefined"; then
	printf '%s\n' 'test_lean_build: FAIL workspace off: src/ui.o requires the route decoder'
	exit 1
fi

printf 'test_lean_build: ok (%s off-state compiles)\n' "$ok"
exit 0
