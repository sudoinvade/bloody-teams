#!/bin/sh
# Copies the parts of Blood's own repository that this workspace builds itself into pkg/
# (see workspace.blood), at the commit of the pinned release. Run it once after cloning.
set -eu

commit=f3fc22cb0beab5bef698feaf274a7d472deb61af # v0.0.23
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
stamp="$here/pkg/.commit"

if [ -f "$stamp" ] && [ "$(cat "$stamp")" = "$commit" ]; then
    echo "pkg/ is already at $commit"
    exit 0
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
git init -q "$tmp"
git -C "$tmp" fetch -q --depth 1 https://github.com/anomalyco/blood "$commit"
git -C "$tmp" archive FETCH_HEAD LICENSE pkg/ui pkg/abi pkg/gpu pkg/motion pkg/verify | tar -x -C "$tmp"

rm -rf "$here/pkg"
mv "$tmp/pkg" "$here/pkg"
mv "$tmp/LICENSE" "$here/pkg/LICENSE"
printf '%s\n' "$commit" > "$stamp"
echo "pkg/ is now at $commit"
