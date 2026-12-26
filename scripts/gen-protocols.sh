#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_H="$ROOT/pkg/vein/c/vein_wl_protocols.gen.h"
OUT_C="$ROOT/pkg/vein/c/vein_wl_protocols.gen.c"
OUT_BLOOD="$ROOT/pkg/vein/proto/protocols.gen.blood"

usage() {
  cat <<'EOF'
usage: scripts/gen-protocols.sh [--check]

Regenerate the committed Wayland protocol bindings.

  --check   generate into a temporary directory, verify two consecutive runs
            are byte-identical, and diff against the committed generated files
            without modifying build/ or the committed outputs.
EOF
}

CHECK=0
case "${1:-}" in
  "") ;;
  --check) CHECK=1 ;;
  -h|--help) usage; exit 0 ;;
  *)
    echo "error: unknown argument: $1" >&2
    usage >&2
    exit 2
    ;;
esac
if [ "$#" -gt 1 ]; then
  echo "error: too many arguments" >&2
  usage >&2
  exit 2
fi

if [ -z "${WAYLAND_XML:-}" ] || [ -z "${WAYLAND_PROTOCOLS_DIR:-}" ]; then
  echo "error: WAYLAND_XML and WAYLAND_PROTOCOLS_DIR must be set (run inside nix develop)" >&2
  exit 2
fi

XMLS=(
  "$WAYLAND_XML"
  "$WAYLAND_PROTOCOLS_DIR/stable/linux-dmabuf/linux-dmabuf-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/stable/presentation-time/presentation-time.xml"
  "$WAYLAND_PROTOCOLS_DIR/stable/tablet/tablet-v2.xml"
  "$WAYLAND_PROTOCOLS_DIR/stable/viewporter/viewporter.xml"
  "$WAYLAND_PROTOCOLS_DIR/stable/xdg-shell/xdg-shell.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/alpha-modifier/alpha-modifier-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/color-management/color-management-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/color-representation/color-representation-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/commit-timing/commit-timing-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/content-type/content-type-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/cursor-shape/cursor-shape-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/drm-lease/drm-lease-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/ext-background-effect/ext-background-effect-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/ext-data-control/ext-data-control-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/ext-idle-notify/ext-idle-notify-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/ext-image-capture-source/ext-image-capture-source-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/ext-session-lock/ext-session-lock-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/ext-workspace/ext-workspace-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/fifo/fifo-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/fractional-scale/fractional-scale-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/pointer-warp/pointer-warp-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/security-context/security-context-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/single-pixel-buffer/single-pixel-buffer-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/tearing-control/tearing-control-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/xdg-activation/xdg-activation-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/xdg-dialog/xdg-dialog-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/xdg-system-bell/xdg-system-bell-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/xdg-toplevel-icon/xdg-toplevel-icon-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/xdg-toplevel-tag/xdg-toplevel-tag-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/staging/xwayland-shell/xwayland-shell-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/unstable/keyboard-shortcuts-inhibit/keyboard-shortcuts-inhibit-unstable-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/unstable/pointer-gestures/pointer-gestures-unstable-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/unstable/primary-selection/primary-selection-unstable-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/unstable/relative-pointer/relative-pointer-unstable-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/unstable/text-input/text-input-unstable-v3.xml"
  "$WAYLAND_PROTOCOLS_DIR/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/unstable/xdg-foreign/xdg-foreign-unstable-v2.xml"
  "$WAYLAND_PROTOCOLS_DIR/unstable/xdg-output/xdg-output-unstable-v1.xml"
  "$WAYLAND_PROTOCOLS_DIR/unstable/xwayland-keyboard-grab/xwayland-keyboard-grab-unstable-v1.xml"
  "$ROOT/protocols/gtk-primary-selection.xml"
  "$ROOT/protocols/input-method-unstable-v2.xml"
  "$ROOT/protocols/server-decoration.xml"
  "$ROOT/protocols/virtual-keyboard-unstable-v1.xml"
  "$ROOT/protocols/wlr-data-control-unstable-v1.xml"
  "$ROOT/protocols/wlr-foreign-toplevel-management-unstable-v1.xml"
  "$ROOT/protocols/wlr-gamma-control-unstable-v1.xml"
  "$ROOT/protocols/wlr-layer-shell-unstable-v1.xml"
  "$ROOT/protocols/wlr-output-management-unstable-v1.xml"
  "$ROOT/protocols/wlr-output-power-management-unstable-v1.xml"
  "$ROOT/protocols/wlr-screencopy-unstable-v1.xml"
  "$ROOT/protocols/wlr-virtual-pointer-unstable-v1.xml"
)

# Fail before building the scanner if any input XML is absent.
missing=0
for xml in "${XMLS[@]}"; do
  if [ ! -f "$xml" ]; then
    echo "error: missing protocol XML: $xml" >&2
    missing=1
  fi
done
if [ "$missing" -ne 0 ]; then
  echo "error: refusing to invoke vein-scanner with missing protocol XML inputs" >&2
  exit 1
fi

TMP_DIR=""
cleanup() {
  if [ -n "$TMP_DIR" ] && [ -d "$TMP_DIR" ]; then
    rm -rf -- "$TMP_DIR"
  fi
}
trap cleanup EXIT

if [ "$CHECK" -eq 1 ]; then
  TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/vein-gen-protocols.XXXXXX")"
  SCANNER="$TMP_DIR/vein-scanner"
else
  mkdir -p "$ROOT/build"
  SCANNER="$ROOT/build/vein-scanner"
fi

blood build vein.scanner.main -o "$SCANNER"

if [ "$CHECK" -eq 0 ]; then
  mkdir -p "$ROOT/pkg/vein/proto"
  "$SCANNER" "$OUT_H" "$OUT_C" "$OUT_BLOOD" "${XMLS[@]}"
  exit 0
fi

mkdir -p "$TMP_DIR/run1" "$TMP_DIR/run2"
"$SCANNER" \
  "$TMP_DIR/run1/vein_wl_protocols.gen.h" \
  "$TMP_DIR/run1/vein_wl_protocols.gen.c" \
  "$TMP_DIR/run1/protocols.gen.blood" \
  "${XMLS[@]}"
"$SCANNER" \
  "$TMP_DIR/run2/vein_wl_protocols.gen.h" \
  "$TMP_DIR/run2/vein_wl_protocols.gen.c" \
  "$TMP_DIR/run2/protocols.gen.blood" \
  "${XMLS[@]}"

failed=0

for rel in vein_wl_protocols.gen.h vein_wl_protocols.gen.c protocols.gen.blood; do
  if ! cmp -s "$TMP_DIR/run1/$rel" "$TMP_DIR/run2/$rel"; then
    echo "error: non-deterministic scanner output between two runs: $rel" >&2
    diff -u "$TMP_DIR/run1/$rel" "$TMP_DIR/run2/$rel" >&2 || true
    failed=1
  fi
done

diff_committed() {
  local committed="$1"
  local generated="$2"
  local label="$3"
  if [ ! -f "$committed" ]; then
    echo "error: committed generated file is missing: $label" >&2
    failed=1
    return
  fi
  if ! cmp -s "$committed" "$generated"; then
    echo "error: committed $label is out of date" >&2
    diff -u "$committed" "$generated" >&2 || true
    failed=1
  fi
}

diff_committed "$OUT_H" "$TMP_DIR/run1/vein_wl_protocols.gen.h" "pkg/vein/c/vein_wl_protocols.gen.h"
diff_committed "$OUT_C" "$TMP_DIR/run1/vein_wl_protocols.gen.c" "pkg/vein/c/vein_wl_protocols.gen.c"
diff_committed "$OUT_BLOOD" "$TMP_DIR/run1/protocols.gen.blood" "pkg/vein/proto/protocols.gen.blood"

if [ "$failed" -ne 0 ]; then
  echo "error: protocol bindings are out of date or non-deterministic (run scripts/gen-protocols.sh to regenerate)" >&2
  exit 1
fi

echo "ok: protocol bindings are up to date and deterministic"
