#!/usr/bin/env bash
# Copies this tree to be built: "main" with main's own core and node, "pr" as it is, "eager" keeping a value written by id before it is handed out.
set -euo pipefail
way=$1 to=$2 main=c6a70aa1f259aa230bc1a22cc9a260b27ae79b44
cp -a . "$to"
cd "$to"
if [ "$way" = main ]; then
  git fetch -q --depth 1 origin "$main"
  git restore --source="$main" --staged --worktree -- core node
  git diff --stat "$main" -- core node
  test ! -e core/src/kept.cpp
fi
if [ "$way" = eager ]; then git apply bench/changes/eager.patch; fi
