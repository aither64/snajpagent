#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# test_configure.sh - option handling of the ./configure entry point.
#
# Two load-bearing properties:
#   1. an option the script does not know fails loudly (rc=2) and leaves the
#      tracked config.mk byte-identical, so a rejected invocation cannot turn a
#      hard failure into a silently lean artifact;
#   2. the GNU-standard packaging set a distro recipe passes is accepted, with
#      --mandir mapping onto MANPREFIX. The all-off case records the expected
#      defaults and disabled features, preserves other lines, and is idempotent.
# Skips cleanly when ./configure is absent, like tools/check_portability.py.

set -u

# Exercise configure's native defaults independently of the enclosing make.
# Explicit cross/audio compiler cases set their own compiler below.
CC=cc
CXX=c++
export CC CXX

if [ ! -f ./configure ]; then
	printf '%s\n' 'test_configure: skipped (no ./configure in this tree)'
	exit 0
fi
if [ ! -f ./config.mk ]; then
	printf '%s\n' 'test_configure: FAIL config.mk missing'
	exit 1
fi

tmp=${TMPDIR:-/tmp}/snajpagent-configure-test.$$
mkdir -p "$tmp" || { printf '%s\n' 'test_configure: FAIL cannot make a temp dir'; exit 1; }
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

cp ./configure "$tmp/configure" || exit 1
# Start with features on even when the checkout has already been configured.
sed -E 's/^(WITH_(VM|AV|PDF|AUDIO_DEVICE|OFFICE|OFFICE_COMMANDS|RESIDENT_VOICE)) [?]?= [01]$/\1 ?= 1/' \
	./config.mk >"$tmp/pristine.mk" || exit 1
chmod +x "$tmp/configure"

# These option tests exercise the compile-time ABI probe, not the VM linker.
mkdir "$tmp/vterm-include" || exit 1
printf '#define SNAJPAGENT_VTERM_ABI 1\n' > "$tmp/vterm-include/vterm.h"
VTERM_CFLAGS="-I$tmp/vterm-include"
export VTERM_CFLAGS

fails=0
fail() { printf 'test_configure: FAIL %s\n' "$1"; fails=$((fails + 1)); }
note() { printf 'test_configure: skip %s\n' "$1"; }

check_input="$tmp/pristine.mk"
# check DESCRIPTION EXPECTED_RC unchanged|changed|either [options...]
check() {
	desc=$1
	want_rc=$2
	want_file=$3
	shift 3
	cp "$check_input" "$tmp/config.mk"
	(cd "$tmp" && sh ./configure "$@" >"$tmp/out" 2>&1)
	rc=$?
	cmp -s "$check_input" "$tmp/config.mk" && file=unchanged || file=changed
	if [ "$rc" != "$want_rc" ]; then
		fail "$desc: exit $rc, expected $want_rc"
		cat "$tmp/out"
	fi
	[ "$want_file" = either ] || [ "$file" = "$want_file" ] ||
		fail "$desc: config.mk $file, expected $want_file"
}

check 'unknown option is rejected' 2 unchanged --frobnicate
check 'unknown modality spelling is rejected' 2 unchanged --enable-pdf
check 'unsupported modality spelling is rejected' 2 unchanged --disable-av
sed -e 's|^PREFIX = .*|PREFIX = /fixture-prefix|' \
	-e 's|^MANPREFIX = .*|MANPREFIX = /fixture-man|' \
	"$tmp/pristine.mk" > "$tmp/packaging.mk" || exit 1
check_input="$tmp/packaging.mk"
check 'packaging set is accepted' 0 changed \
	--prefix=/usr --bindir=/usr/bin --sbindir=/usr/sbin --libdir=/usr/lib \
	--sysconfdir=/etc --mandir=/usr/share/man --build=x86_64-linux-gnu \
	--disable-dependency-tracking
grep -Fqx 'PREFIX = /usr' "$tmp/config.mk" ||
	fail '--prefix was not recorded as PREFIX'
grep -Fqx 'MANPREFIX = /usr/share/man' "$tmp/config.mk" ||
	fail '--mandir was not recorded as MANPREFIX'
check_input="$tmp/pristine.mk"

triple=$(cc -dumpmachine 2>/dev/null) || triple=
if [ -n "$triple" ]; then
	# A native --host deliberately keeps the native compiler. Whether probes
	# rewrite config.mk depends on the shipped defaults and installed optional
	# dependencies, so acceptance—not an incidental byte change—is the contract.
	check "native --host=$triple is accepted" 0 either --host="$triple"
else
	note 'cc -dumpmachine unavailable, native --host case'
fi
check 'unknown triple is rejected' 1 unchanged --host=zzz-unknown-triple

# Reject both upstream headers and another private ABI before changing config.mk.
for abi in 0 2; do
	printf '#define SNAJPAGENT_VTERM_ABI %s\n' "$abi" > "$tmp/vterm-include/vterm.h"
	check "incompatible terminal ABI $abi" 1 unchanged --with-vm
	grep -q 'patched snajpagent-vterm dependency is required' "$tmp/out" ||
		fail "terminal ABI $abi failed outside the dependency probe"
done
printf '#define SNAJPAGENT_VTERM_ABI 1\n' > "$tmp/vterm-include/vterm.h"

check 'all-off run' 0 either \
	--without-vm --without-av --without-pdf --without-audio-device \
	--without-office --without-office-commands
if ! awk '
	BEGIN {
		expected["PREFIX"] = "/usr/local"
		expected["CC"] = "cc"
		expected["CXX"] = "c++"
		expected["DEBUG"] = "0"
		expected["WITH_VM"] = "0"
		expected["WITH_AV"] = "0"
		expected["WITH_PDF"] = "0"
		expected["HAVE_POPPLER_NEW_API"] = "0"
		expected["HAVE_POPPLER_SUBSTREAM_UNIQUE_PTR"] = "0"
		expected["WITH_AUDIO_DEVICE"] = "0"
		expected["WITH_RESIDENT_VOICE"] = "0"
		expected["WITH_OFFICE"] = "0"
		expected["WITH_OFFICE_COMMANDS"] = "0"
	}
	/^[A-Z_]+ (\?=|=) / && ($1 in expected) {
		seen[$1]++
		if ($1 == "WITH_RESIDENT_VOICE") $2 = "="
		print $1, $2, expected[$1]
		next
	}
	{ print }
	END {
		for (key in expected)
			if (seen[key] != 1) exit 1
	}
' "$tmp/pristine.mk" > "$tmp/all-off.mk"; then
	fail 'all-off run: expected one input assignment per configure key'
elif ! cmp -s "$tmp/all-off.mk" "$tmp/config.mk"; then
	fail 'all-off run: config.mk differs from the expected output'
fi

cp "$tmp/config.mk" "$tmp/once.mk"
(cd "$tmp" && sh ./configure --without-vm --without-av --without-pdf --without-audio-device \
	--without-office --without-office-commands >"$tmp/out2" 2>&1)
rc=$?
[ "$rc" = 0 ] || fail "second all-off run: exit $rc, expected 0"
cmp -s "$tmp/once.mk" "$tmp/config.mk" || fail 'all-off run is not idempotent'

# Exercise both VM transitions from the same all-off modality profile.
check_input="$tmp/once.mk"
check 'workspace is included explicitly' 0 changed --with-vm --without-av --without-pdf \
	--without-audio-device --without-office --without-office-commands
grep -q '^WITH_VM ?= 1$' "$tmp/config.mk" || fail '--with-vm was not recorded'
cp "$tmp/config.mk" "$tmp/vm-on.mk" || exit 1
check_input="$tmp/vm-on.mk"
check 'workspace can be omitted' 0 changed --without-vm --without-av --without-pdf \
	--without-audio-device --without-office --without-office-commands
cmp -s "$tmp/once.mk" "$tmp/config.mk" || fail '--without-vm did not restore the all-off profile'
check_input="$tmp/pristine.mk"

check 'minimal profile resets even preceding requirements' 0 changed \
	--with-vm --with-av --with-pdf --with-audio-device --with-office --minimal
cmp -s "$tmp/once.mk" "$tmp/config.mk" || fail '--minimal differs from explicit feature disables'
for key in WITH_VM WITH_AV WITH_PDF WITH_AUDIO_DEVICE WITH_OFFICE WITH_OFFICE_COMMANDS; do
	grep -Fxq "$key ?= 0" "$tmp/config.mk" || fail "--minimal did not set $key=0"
done
grep -Fxq 'WITH_RESIDENT_VOICE = 0' "$tmp/config.mk" || fail '--minimal did not disable resident voice'
check 'workspace can be restored after minimal' 0 changed --minimal --with-vm
grep -Fxq 'WITH_VM ?= 1' "$tmp/config.mk" || fail 'option after --minimal did not take effect'

# Cross builds select a target pkg-config explicitly.  Every query, including
# API-generation checks, must use it rather than an unrelated native command
# found through PATH.
mkdir "$tmp/native-bin"
cat >"$tmp/native-bin/pkg-config" <<'EOF'
#!/bin/sh
case "$1" in
	--atleast-version=26) exit 0 ;;
	*) exit 1 ;;
esac
EOF
cat >"$tmp/target-pkg-config" <<'EOF'
#!/bin/sh
case "$1" in
	--exists) exit 0 ;;
	--atleast-version=26) exit 1 ;;
	*) exit 1 ;;
esac
EOF
chmod +x "$tmp/native-bin/pkg-config" "$tmp/target-pkg-config"
cp "$tmp/pristine.mk" "$tmp/config.mk"
fixture_yaml_cflags=${YAML_CFLAGS:-$(pkg-config --cflags yaml-0.1 2>/dev/null)}
fixture_yaml_libs=${YAML_LIBS:-$(pkg-config --libs yaml-0.1 2>/dev/null)}
fixture_zstd_cflags=${ZSTD_CFLAGS:-$(pkg-config --cflags libzstd 2>/dev/null)}
fixture_zstd_libs=${ZSTD_LIBS:-$(pkg-config --libs libzstd 2>/dev/null)}
(cd "$tmp" && YAML_CFLAGS="$fixture_yaml_cflags" YAML_LIBS="$fixture_yaml_libs" \
	ZSTD_CFLAGS="$fixture_zstd_cflags" ZSTD_LIBS="$fixture_zstd_libs" \
	PATH="$tmp/native-bin:$PATH" PKG_CONFIG="$tmp/target-pkg-config" \
	sh ./configure --without-av --with-pdf --without-audio-device \
	--without-vm --without-office --without-office-commands >"$tmp/out3" 2>&1)
rc=$?
[ "$rc" = 0 ] || fail "target pkg-config run exited $rc"
grep -Fqx 'HAVE_POPPLER_NEW_API ?= 0' "$tmp/config.mk" ||
	fail 'Poppler API detection did not use the selected target pkg-config'
grep -Fqx 'HAVE_POPPLER_SUBSTREAM_UNIQUE_PTR ?= 0' "$tmp/config.mk" ||
	fail 'Poppler substream API detection did not use the selected target pkg-config'

# Device audio requires echo processing through target metadata.
cat >"$tmp/audio-cc" <<'EOF'
#!/bin/sh
for argument do
    case "$argument" in
        */audio.c)
            if grep -q 'speex_echo_state_init' "$argument"; then
                [ "$SPEEX_AVAILABLE" != no ] || exit 1
                case " $* " in *' -I/target-speex '*) ;; *) exit 1 ;; esac
                case " $* " in *' -L/target-speex -lspeexdsp '*) ;; *) exit 1 ;; esac
            fi
            ;;
    esac
done
exit 0
EOF
cat >"$tmp/audio-pkg-config" <<'EOF'
#!/bin/sh
case "$*" in
    '--exists speexdsp') exit 0 ;;
    '--cflags speexdsp') printf '%s\n' '-I/target-speex' ;;
    '--libs speexdsp') printf '%s\n' '-L/target-speex -lspeexdsp' ;;
    *) exit 1 ;;
esac
EOF
chmod +x "$tmp/audio-cc" "$tmp/audio-pkg-config"
for available in yes no; do
    cp "$tmp/pristine.mk" "$tmp/config.mk"
    (cd "$tmp" && unset AEC_CFLAGS AEC_LIBS &&
        CC="$tmp/audio-cc" PKG_CONFIG="$tmp/audio-pkg-config" SPEEX_AVAILABLE="$available" \
        sh ./configure --without-av --without-pdf --with-audio-device \
        --without-office --without-office-commands >"$tmp/audio-out" 2>&1)
    rc=$?
    if [ "$available" = yes ]; then
        [ "$rc" = 0 ] || fail 'audio probe did not use target DSP flags'
        grep -Fqx 'WITH_AUDIO_DEVICE ?= 1' "$tmp/config.mk" || fail 'audio was not enabled'
        grep -Fqx 'WITH_RESIDENT_VOICE ?= 0' "$tmp/config.mk" || fail 'audio lost the voice default'
    else
        [ "$rc" = 1 ] || fail 'required audio accepted missing DSP'
        cmp -s "$tmp/pristine.mk" "$tmp/config.mk" || fail 'failed audio changed config.mk'
        grep -q SpeexDSP "$tmp/audio-out" || fail 'missing echo dependency was not explained'
    fi
done

# The pinned macOS Poppler is newer than the legacy host default even though
# its version is below the Poppler 26 threshold used by configure.
grep -Fq "'HAVE_POPPLER_SUBSTREAM_UNIQUE_PTR=1'" ./nix/macos.nix ||
	fail 'macOS recipe does not select its pinned Poppler API generation'

if [ "$fails" -ne 0 ]; then
	printf 'test_configure: %s check(s) failed\n' "$fails"
	exit 1
fi
printf '%s\n' 'test_configure: ok'
exit 0
