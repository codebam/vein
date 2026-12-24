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
          mkdir -p $out
          cflags=""
          ldflags=""
          for pkg in wayland-server libdrm gbm egl glesv2 vulkan libseat libudev libinput xkbcommon xcb xcb-icccm xcb-ewmh xcb-xfixes xcb-composite xcb-render xcb-res; do
            c="$(pkg-config --cflags "$pkg" 2>/dev/null || true)"
            l="$(pkg-config --libs-only-L "$pkg" 2>/dev/null || true)"
            [ -n "$c" ] && cflags="$cflags $c"
            [ -n "$l" ] && ldflags="$ldflags $l"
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
      {
        devShells.default = pkgs.mkShell {
          packages = with pkgs; [
            pkg-config
            wayland-scanner
            glslang
            llvmPackages.clang
            llvmPackages.compiler-rt
            llvmPackages.lld
            bloodCc
          ] ++ cLibs;

          shellHook = ''
            export PATH="$HOME/.blood/bin:$PATH"
            export BLOOD_CC="${bloodCc}/bin/blood-cc"
            export WAYLAND_XML="${pkgs.wayland-scanner}/share/wayland/wayland.xml"
            export WAYLAND_PROTOCOLS_DIR="${pkgs.wayland-protocols}/share/wayland-protocols"
          '';
        };
      }
    );
}
