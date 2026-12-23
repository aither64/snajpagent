# SPDX-License-Identifier: GPL-2.0-only
{ pkgs, source }:
let
  lib = pkgs.lib;
  darwin = pkgs.stdenv.hostPlatform.isDarwin;
  cxxRuntime = if darwin then "-lc++" else "-lstdc++";
  unicodeHeader = pkgs.writeText "snajpagent-unicode.h"
    (builtins.readFile (source + "/src/unicode.h"));
  terminal = pkgs.stdenv.mkDerivation ((import ./libvterm-source.nix { inherit pkgs; }) // {
    nativeBuildInputs = [ pkgs.cmake pkgs.ninja ];
    cmakeFlags = [
      "-DSNAG_UNICODE_HEADER=${unicodeHeader}"
      "-DCMAKE_INSTALL_LIBDIR=lib"
      "-DCMAKE_INSTALL_INCLUDEDIR=include"
    ];
  });
  # Keep the header version matched to the curated 0.11.23 patch series.
  miniaudio = import ./miniaudio-source.nix {
    inherit pkgs;
    src = pkgs.fetchFromGitHub {
      owner = "mackron";
      repo = "miniaudio";
      tag = "0.11.23";
      hash = "sha256-ZrfKw5a3AtIER2btCKWhuvygasNaHNf9EURf1Kv96Vc=";
    };
  };
  voice = import ./voice-rtc.nix { inherit pkgs; target = pkgs; };
  whisper = pkgs.stdenv.mkDerivation ((import ./whisper-source.nix { inherit pkgs; }) // {
    nativeBuildInputs = [ pkgs.cmake pkgs.ninja ];
    cmakeFlags = (import ./whisper-flags.nix) ++ [
      "-DGGML_BLAS=OFF"
      "-DCMAKE_INSTALL_LIBDIR=lib"
    ];
  });
  speech = import ./development-speech.nix { inherit pkgs source; };
  libraries = [
    pkgs.jansson pkgs.libyaml pkgs.zlib pkgs.zstd
    (pkgs.curl.override { websocketSupport = true; })
    pkgs.ffmpeg-headless pkgs.poppler pkgs.libpng pkgs.libarchive pkgs.libxml2
    terminal voice.rtc voice.juice voice.tls voice.srtp voice.speex voice.opus pkgs.usrsctp
  ] ++ lib.optionals pkgs.stdenv.hostPlatform.isLinux [ pkgs.alsa-lib pkgs.libpulseaudio ];
  tools = [
    pkgs.pkg-config pkgs.gnumake pkgs.python3 pkgs.git pkgs.cmake pkgs.ninja
    pkgs.cargo pkgs.rustc pkgs.tmux pkgs.unixtools.ps pkgs.less pkgs.groff pkgs.mandoc pkgs.nix
  ] ++ lib.optionals pkgs.stdenv.hostPlatform.isLinux [ pkgs.libreoffice ];
  environment = ''
    export MINIAUDIO_CFLAGS="-isystem ${miniaudio}"
    export RTC_CFLAGS="-DRTC_STATIC -I${lib.getDev voice.rtc}/include"
    export RTC_LIBS="-L${lib.getLib voice.rtc}/lib -ldatachannel \
      -L${lib.getLib voice.juice}/lib -ljuice \
      $(pkg-config --static --libs opus libsrtp2 usrsctp mbedtls) ${cxxRuntime}"
    export AEC_CFLAGS="$(pkg-config --cflags speexdsp)"
    export AEC_LIBS="$(pkg-config --libs speexdsp)"
    export PDF_LIBS="$(pkg-config --libs poppler libpng) ${cxxRuntime}"
    export CURL_CFLAGS="$(pkg-config --cflags libcurl)"
    export CURL_LIBS="$(pkg-config --libs libcurl)"
    export WHISPER_CFLAGS="-I${whisper}/include"
    export WHISPER_LIBS="${whisper}/lib/libwhisper.a ${whisper}/lib/libggml.a \
      ${whisper}/lib/libggml-cpu.a ${whisper}/lib/libggml-base.a ${cxxRuntime}"
    export WITH_RESIDENT_VOICE=1
    export RESIDENT_SPEECH_LIB="${speech}/lib/libsnajpagent_speech.a"
    ${lib.optionalString pkgs.stdenv.hostPlatform.isLinux ''
      audioLibraries=${lib.makeLibraryPath [ pkgs.alsa-lib pkgs.libpulseaudio ]}
      export LD_LIBRARY_PATH="$audioLibraries''${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    ''}
  '';
in {
  shell = pkgs.mkShell {
    name = "snajpagent-development";
    # Debug builds use -O0; glibc fortify requires optimization.
    hardeningDisable = [ "fortify" ];
    nativeBuildInputs = tools;
    buildInputs = libraries;
    # Channel-free nix-shell falls back to PATH before sourcing stdenv/setup.
    PATH = lib.makeBinPath [ pkgs.bashInteractive pkgs.coreutils ];
    env = lib.optionalAttrs pkgs.stdenv.hostPlatform.isLinux {
      SNAJPAGENT_TEST_STATIC_LIBC = "${pkgs.stdenv.cc.libc.static}/lib";
    };
    shellHook = environment;
  };
  check = pkgs.stdenv.mkDerivation {
    name = "snajpagent-development-check";
    hardeningDisable = [ "fortify" ];
    src = lib.cleanSource source;
    nativeBuildInputs = tools;
    buildInputs = libraries;
    dontConfigure = true;
    buildPhase = ''
      runHook preBuild
      ${environment}
      export HOME="$TMPDIR/home"
      mkdir -p "$HOME"
      sh tools/check_nix_development.sh
      runHook postBuild
    '';
    installPhase = ''
      mkdir -p "$out"
      touch "$out/passed"
    '';
  };
}
