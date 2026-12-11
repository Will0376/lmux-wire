#!/bin/sh
set -eu

# Run from the repository root. Only versioned reference/project scripts;
# ignored machine-local launchers must never be release/CI dependencies.
for script in examples/*.sh scripts/*.sh lmux-start-target.sh; do
    sh -n "$script"
done
