#!/usr/bin/env bash
set -euo pipefail

repo="${GITHUB_WORKSPACE:?}"
git fetch origin '+refs/heads/main:refs/remotes/origin/main' '+refs/heads/pi/I4b:refs/remotes/origin/pi/I4b'
main_sha=$(git rev-parse origin/main)
pr_sha=$(git rev-parse origin/pi/I4b)
printf 'main_sha=%s\npr27_sha=%s\n' "$main_sha" "$pr_sha"

main_src="$RUNNER_TEMP/i4b-main-src"
pr_src="$RUNNER_TEMP/i4b-pr27-src"
main_build="$RUNNER_TEMP/i4b-main-build"
pr_build="$RUNNER_TEMP/i4b-pr27-build"
git worktree add --detach "$main_src" "$main_sha"
git worktree add --detach "$pr_src" "$pr_sha"
git -C "$main_src" submodule update --init --recursive
git -C "$pr_src" submodule update --init --recursive
python3 "$repo/bench/i4b/prepare.py" "$main_src"
python3 "$repo/bench/i4b/prepare.py" "$pr_src"

cmake -S "$main_src" -B "$main_build" -DCMAKE_BUILD_TYPE=Release -DDV_BUILD_BENCH=ON -DDV_BUILD_TESTS=OFF -DDV_BUILD_NODE=OFF -DDV_I4B_BENCH_BASELINE=ON
cmake --build "$main_build" --target bench_input_router -j 4
cmake -S "$pr_src" -B "$pr_build" -DCMAKE_BUILD_TYPE=Release -DDV_BUILD_BENCH=ON -DDV_BUILD_TESTS=OFF -DDV_BUILD_NODE=OFF -DDV_I4B_BENCH_BASELINE=OFF
cmake --build "$pr_build" --target bench_input_router -j 4

set -o pipefail
"$main_build/bench/bench_input_router" | tee "$repo/i4b-router-main-${RUNNER_OS}.txt"
"$pr_build/bench/bench_input_router" | tee "$repo/i4b-router-pr27-${RUNNER_OS}.txt"
