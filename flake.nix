{
  description = "vein — Smithay-equivalent Wayland compositor library in Blood";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    flake-utils.url = "github:numtide/flake-utils";
  };

  outputs = { self, nixpkgs, flake-utils }:
    flake-utils.lib.eachDefaultSystem (system:
      let
        pkgs = import nixpkgs { inherit system; };

        cLibs = with pkgs; [
          wayland
          wayland-protocols
          libxkbcommon
          libdrm
          mesa
          libgbm
          libglvnd
          udev
          libinput
          seatd
          libei
          pam
          libxcb
          xcbutilwm
          vulkan-headers
          vulkan-loader
          xwayland
        ];

        veinCFlags = pkgs.runCommand "vein-c-flags" {
          nativeBuildInputs = [ pkgs.pkg-config ];
          buildInputs = cLibs;
        } ''
          set -euo pipefail
          mkdir -p $out
          cflags=""
          ldflags=""
          for pkg in wayland-server libdrm gbm egl glesv2 vulkan libseat libudev libinput xkbcommon xcb xcb-icccm xcb-ewmh xcb-xfixes xcb-composite xcb-render xcb-res; do
            c="$(pkg-config --cflags "$pkg")"
            l="$(pkg-config --libs-only-L "$pkg")"
            if [ -n "$c" ]; then cflags="$cflags $c"; fi
            if [ -n "$l" ]; then ldflags="$ldflags $l"; fi
          done
          printf '%s' "$cflags" > $out/cflags
          printf '%s' "$ldflags" > $out/ldflags
        '';

        bloodCc = pkgs.writeShellScriptBin "blood-cc" ''
          set -euo pipefail
          extra_cflags="$(cat ${veinCFlags}/cflags)"
          extra_ldflags="$(cat ${veinCFlags}/ldflags)"
          is_probe=0
          is_compile_only=0
          for a in "$@"; do
            case "$a" in
              -###|--version|-v|-print-search-dirs|-dumpmachine) is_probe=1 ;;
              -c|-S|-E) is_compile_only=1 ;;
            esac
          done
          if [ "$is_probe" -eq 1 ]; then
            exec ${pkgs.llvmPackages.clang}/bin/clang "$@"
          elif [ "$is_compile_only" -eq 1 ]; then
            exec ${pkgs.llvmPackages.clang}/bin/clang -Wno-unused-command-line-argument $extra_cflags "$@"
          else
            exec ${pkgs.llvmPackages.clang}/bin/clang -Wno-unused-command-line-argument $extra_cflags "$@" $extra_ldflags
          fi
        '';
      in
      let
        bloodOfficialSrc = pkgs.fetchurl {
          url = "https://github.com/anomalyco/blood/archive/refs/tags/v0.0.21.tar.gz";
          hash = "sha256-LKzx5iMjU1Lq6JYbFE41nig5EGx1qQXlvPa0In381O4=";
        };

        bloodToolchain = pkgs.stdenv.mkDerivation {
          pname = "blood";
          version = "0.0.21";
          src = pkgs.fetchurl {
            url = "https://github.com/anomalyco/blood/releases/download/v0.0.21/blood-0.0.21-linux-x86_64.tar.gz";
            hash = "sha256-0E2lBSYUqDXYiouPjmpJ0aA1G9uNILBCj3HTlyR6tTw=";
          };
          nativeBuildInputs = [
            pkgs.autoPatchelfHook
            pkgs.llvmPackages.clang
            pkgs.llvmPackages.compiler-rt
            pkgs.llvmPackages.lld
          ];
          buildInputs = [ pkgs.stdenv.cc.cc.lib pkgs.zlib ];
          dontConfigure = true;
          dontBuild = true;
          dontStrip = true;
          dontAutoPatchelf = true;
          sourceRoot = ".";
          installPhase = ''
            runHook preInstall
            mkdir -p $out/bin $out/share
            cp -r . $out/share/blood
            rm -rf $out/share/blood/std-store
            ln -s $out/share/blood/blood $out/bin/blood
            [ -x $out/share/blood/blood-dev ] && ln -s $out/share/blood/blood-dev $out/bin/blood-dev
            runHook postInstall
          '';
          postFixup = ''
            autoPatchelf $out/share/blood
            export HOME="$TMPDIR/home"
            mkdir -p "$HOME" "$TMPDIR/blood-src" "$TMPDIR/blood-db" "$TMPDIR/blood-cache"
            tar -xzf ${bloodOfficialSrc} --strip-components=1 -C "$TMPDIR/blood-src"
            (
              cd "$TMPDIR/blood-src"
              BLOOD_TOOLCHAIN=local \
              BLOOD_STD_STORE=0 \
              BLOOD_DB="$TMPDIR/blood-db" \
              BLOOD_PKG_CACHE="$TMPDIR/blood-cache" \
              BLOOD_CC="${pkgs.llvmPackages.clang}/bin/clang" \
              "$out/share/blood/blood" build --std-store "$out/share/blood/std-store"
            )
            ln -s $out/share/blood/std-store $out/std-store
          '';
        };

        bloodCheckEnv = ''
          set -euo pipefail
          export HOME="$TMPDIR/home"
          mkdir -p "$HOME" "$TMPDIR/blood-cache" "$TMPDIR/blood-db" "$TMPDIR/blood-official"
          tar -xzf ${bloodOfficialSrc} --strip-components=1 -C "$TMPDIR/blood-official"
          (
            cd "$TMPDIR/blood-official"
            git init -q
            git config user.name nix
            git config user.email nix@localhost
            git add -A
            git commit -qm v0.0.21
            git tag v0.0.21
          )
          export BLOOD_TOOLCHAIN=local
          export BLOOD_STD_STORE="${bloodToolchain}/std-store"
          export BLOOD_PKG_OFFICIAL_REPO="$TMPDIR/blood-official"
          export BLOOD_PKG_CACHE="$TMPDIR/blood-cache"
          export BLOOD_DB="$TMPDIR/blood-db"
          export BLOOD_CC="${bloodCc}/bin/blood-cc"
          export WAYLAND_XML="${pkgs.wayland-scanner}/share/wayland/wayland.xml"
          export WAYLAND_PROTOCOLS_DIR="${pkgs.wayland-protocols}/share/wayland-protocols"
        '';

        bloodCheckInputs = [
          bloodToolchain
          pkgs.git
          pkgs.pkg-config
          pkgs.wayland-scanner
          pkgs.llvmPackages.clang
          pkgs.llvmPackages.compiler-rt
          pkgs.llvmPackages.lld
          bloodCc
        ];

        mkBloodCheck = name: script: pkgs.stdenv.mkDerivation {
          inherit name;
          src = ./.;
          nativeBuildInputs = bloodCheckInputs;
          buildInputs = cLibs;
          dontConfigure = true;
          buildPhase = ''
            runHook preBuild
            ${bloodCheckEnv}
            rm -f package.lock
            blood pkg lock
            ${script}
            runHook postBuild
          '';
          installPhase = ''
            runHook preInstall
            mkdir -p $out
            touch $out/ok
            runHook postInstall
          '';
        };
      in
      {
        packages.default = pkgs.stdenv.mkDerivation {
          pname = "vein";
          version = "0.1.0";
          src = ./.;
          nativeBuildInputs = [
            bloodToolchain
            pkgs.git
            pkgs.pkg-config
            pkgs.wayland-scanner
            pkgs.llvmPackages.clang
            pkgs.llvmPackages.compiler-rt
            pkgs.llvmPackages.lld
            bloodCc
          ];
          buildInputs = cLibs;
          dontConfigure = true;
          buildPhase = ''
            runHook preBuild
            export HOME="$TMPDIR/home"
            mkdir -p "$HOME" "$TMPDIR/blood-cache" "$TMPDIR/blood-db" "$TMPDIR/blood-official"
            tar -xzf ${bloodOfficialSrc} --strip-components=1 -C "$TMPDIR/blood-official"
            (
              cd "$TMPDIR/blood-official"
              git init -q
              git config user.name nix
              git config user.email nix@localhost
              git add -A
              git commit -qm v0.0.21
              git tag v0.0.21
            )
            export BLOOD_TOOLCHAIN=local
            export BLOOD_STD_STORE="${bloodToolchain}/std-store"
            export BLOOD_PKG_OFFICIAL_REPO="$TMPDIR/blood-official"
            export BLOOD_PKG_CACHE="$TMPDIR/blood-cache"
            export BLOOD_DB="$TMPDIR/blood-db"
            export BLOOD_CC="${bloodCc}/bin/blood-cc"
            export WAYLAND_XML="${pkgs.wayland-scanner}/share/wayland/wayland.xml"
            export WAYLAND_PROTOCOLS_DIR="${pkgs.wayland-protocols}/share/wayland-protocols"
            rm -f package.lock
            blood pkg lock
            blood check --all-errors
            blood build vein.scanner.main -o vein-scanner 2>/dev/null || true
            runHook postBuild
          '';
          installPhase = ''
            runHook preInstall
            mkdir -p $out/share/vein $out/bin
            cp -r pkg/vein LICENSE $out/share/vein/
            [ -x vein-scanner ] && install -m755 vein-scanner $out/bin/vein-scanner || true
            runHook postInstall
          '';
        };

        devShells.default = pkgs.mkShell {
          packages = [
            bloodToolchain
          ] ++ (with pkgs; [
            pkg-config
            wayland-scanner
            glslang
            llvmPackages.clang
            llvmPackages.compiler-rt
            llvmPackages.lld
            bloodCc
          ]) ++ cLibs;

          shellHook = ''
            export PATH="${bloodToolchain}/bin:$HOME/.blood/bin:$PATH"
            export BLOOD_TOOLCHAIN=local
            export BLOOD_STD_STORE="${bloodToolchain}/std-store"
            export BLOOD_CC="${bloodCc}/bin/blood-cc"
            export WAYLAND_XML="${pkgs.wayland-scanner}/share/wayland/wayland.xml"
            export WAYLAND_PROTOCOLS_DIR="${pkgs.wayland-protocols}/share/wayland-protocols"
          '';
        };

        checks = {
          blood-check = mkBloodCheck "vein-blood-check" ''
            blood check --all-errors
          '';

          blood-test = mkBloodCheck "vein-blood-test" ''
            blood test pkg/vein tools/scanner
          '';

          gen-protocols = mkBloodCheck "vein-gen-protocols-check" ''
            bash scripts/gen-protocols.sh --check
          '';

          c-compile = pkgs.stdenv.mkDerivation {
            name = "vein-c-clang-check";
            src = ./.;
            nativeBuildInputs = [
              pkgs.pkg-config
              pkgs.llvmPackages.clang
            ];
            buildInputs = cLibs;
            dontConfigure = true;
            buildPhase = ''
              set -euo pipefail
              mkdir -p clang-check
              cflags=""
              for pkg in wayland-server libdrm gbm egl glesv2 vulkan libseat libudev libinput xkbcommon xcb xcb-icccm xcb-ewmh xcb-xfixes xcb-composite xcb-render xcb-res; do
                cflags="$cflags $(pkg-config --cflags "$pkg")"
              done
              for f in pkg/vein/c/*.c; do
                # The scanner-generated protocol tables pass const arrays to
                # wl_message.types; keep that one diagnostic non-fatal while
                # every other -Wall -Wextra warning remains an error.
                ${pkgs.llvmPackages.clang}/bin/clang \
                  -std=c11 -Wall -Wextra -Werror \
                  -Wno-error=incompatible-pointer-types-discards-qualifiers \
                  -I pkg/vein/c $cflags \
                  -c "$f" -o "clang-check/$(basename "$f").o"
              done
            '';
            installPhase = ''
              mkdir -p $out
              touch $out/ok
            '';
          };
        };
      }
    );
}
