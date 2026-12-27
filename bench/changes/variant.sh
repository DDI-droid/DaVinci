#!/usr/bin/env bash
# Copies this tree to be built: "main" with main's own core and node, "pr" as it is.
set -euo pipefail
way=$1 to=$2 main=3ab294d39bc7171501256ec5bca3716b57cc4600
cp -a . "$to"
cd "$to"
if [ "$way" = main ]; then
  git fetch -q --depth 1 origin "$main"
  git restore --source="$main" --staged --worktree -- core node
  git diff --stat "$main" -- core node
  test ! -e core/src/kept.cpp
fi
