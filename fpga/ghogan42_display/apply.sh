#!/usr/bin/env bash
# Applies the [GHogan42] display patch (Extra Color Fix + Pixel Effects) to a gamebub/framework checkout.
#
#   fpga/ghogan42_display/apply.sh /path/to/framework        # framework v1.1.0 root (contains src/, mill, package.mill)
#
# Idempotent: refuses to run twice. Review the resulting `git diff` in the framework before building.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
fw="${1:?usage: apply.sh /path/to/gamebub-framework}"
top="$fw/src/main/scala/platform/handheld/HandheldTop.scala"
[ -f "$top" ] || { echo "not a gamebub/framework checkout: $fw" >&2; exit 1; }
if grep -q "controlColorFix" "$top"; then echo "already patched: $top" >&2; exit 1; fi
patch -d "$fw" -p1 --forward < "$here/framework-handheldtop.patch"
cp "$here/WhitePointFix.scala" "$fw/src/main/scala/lib/video/WhitePointFix.scala"
echo "Patched. Build the GB/GBA core against this framework (./mill root.buildCore --target gamebub_rev4)."
