#!/usr/bin/env bash
# Copies this tree for one way: "main" gets main's own core and node, 1 to 3 the three ways.
set -euo pipefail
way=$1 to=$2 main=5d143d5d54e9e987d2388864625e545fe6db945c
cp -a . "$to"
cd "$to"
if [ "$way" = main ]; then
  git fetch -q --depth 1 origin "$main"
  git restore --source="$main" --staged --worktree -- core node
  echo "core and node against main $main:"
  git diff --stat "$main" -- core node
  test -z "$(git status --porcelain --untracked-files=all -- core node | grep '^??')"
else
  sed -i "s/^#define DV_WAY .*/#define DV_WAY $way/" core/include/davinci/way.hpp
  grep '^#define DV_WAY' core/include/davinci/way.hpp
fi
