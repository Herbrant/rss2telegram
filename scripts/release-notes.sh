#!/bin/sh
# Prints the section of CHANGELOG.md about one version; fails if missing or empty.
# Usage: scripts/release-notes.sh 1.2.3 [changelog]
set -eu

version=${1:?usage: release-notes.sh <version> [changelog]}
changelog=${2:-$(dirname "$0")/../CHANGELOG.md}

# $(...) drops the trailing blank lines, awk the leading ones.
notes=$(awk -v heading="## [$version]" '
    /^## / { found = index($0, heading) == 1; next }
    found && (started || NF) { started = 1; print }
' "$changelog")

# Subheadings alone do not describe anything.
if ! printf '%s\n' "$notes" | grep -v '^#' | grep -q '[^[:space:]]'; then
    echo "CHANGELOG.md has no notes for version $version" >&2
    exit 1
fi
printf '%s\n' "$notes"
