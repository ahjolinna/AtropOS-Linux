#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Ask OBS to sync the packages that a push changed.
#
# Every OBS package of AtropOS takes its sources from a directory of this
# repository (<scmsync>...AtropOS-Linux.git?subdir=DIR#main), and OBS does
# not poll git. The Tyche testing ISO, agama-installer-Tyche, takes
# installer/ from the testing branch instead (#testing). One webhook per package ran into GitHub's limit of 20
# webhooks per event at the 21st package. This script maps the changed
# directories to their packages and triggers just those, with one
# runservice token that is not bound to a package. It is what
# .github/workflows/obs-sync.yml runs.
#
#   scripts/obs-sync.sh                           from the workflow's environment
#   scripts/obs-sync.sh --dry-run BEFORE AFTER    what a push from BEFORE to AFTER syncs
#   scripts/obs-sync.sh --dry-run --all           every package
#   scripts/obs-sync.sh --list                    the directory to package table
#
# Environment (from the workflow): OBS_TOKEN, EVENT (push or
# workflow_dispatch), BEFORE, AFTER, REQUESTED (package names or
# directories for a manual run; empty means all), BRANCH (the branch
# pushed or run from: main, the default, or testing). Each branch has its
# own table: BRANCH=testing scripts/obs-sync.sh --list

set -euo pipefail

api=https://api.opensuse.org

# Repository directory, OBS project, OBS package. Read from each package's
# <scmsync> on 2026-12-01. A new package needs a line here, and
# scripts/validate-configs.sh fails when a packaging directory has none.
table="
aether                        home:ahjolinna        aether
assistant                     home:ahjolinna        assistant
atychia                       home:ahjolinna        atychia
check                         home:ahjolinna        atropos-check
grub                          home:ahjolinna        grub
howdy                         home:ahjolinna        atropos-howdy
hub                           home:ahjolinna        atropos-hub
installer                     home:ahjolinna:images agama-installer-AtropOS
nvidia                        home:ahjolinna        atropos-nvidia
otium                         home:ahjolinna        otium
packagekit                    home:ahjolinna        packagekit
patterns                      home:ahjolinna        patterns-atropos
performance                   home:ahjolinna        atropos-performance
plasma6-login-manager         home:ahjolinna        plasma-login-manager
plymouth                      home:ahjolinna        plymouth
products                      home:ahjolinna:images agama-products-atropos
release                       home:ahjolinna        atropos-release
splash                        home:ahjolinna        splash
vole                          home:ahjolinna        atropos-vole
wallpapers                    home:ahjolinna        wallpapers
zsh-autosuggestions           home:ahjolinna        zsh-autosuggestions
zsh-completions               home:ahjolinna        zsh-completions
zsh-history-substring-search  home:ahjolinna        zsh-history-substring-search
zsh-syntax-highlighting       home:ahjolinna        zsh-syntax-highlighting
"

# The packages that follow the testing branch: only the Tyche testing ISO.
# The rest of a testing push reaches OBS when it is merged into main.
testing_table="
installer                     home:ahjolinna:images agama-installer-Tyche
"

branch=${BRANCH:-main}
case $branch in
main) ;;
testing) table=$testing_table ;;
*)
    echo "obs-sync: no OBS package follows the branch '$branch'" >&2
    exit 1
    ;;
esac

rows() { printf '%s\n' "$table" | awk 'NF == 3'; }

# Rows for directories DIR..., in table order, each once.
rows_for_dirs() {
    local want=" $* "
    rows | while read -r dir prj pkg; do
        if [[ $want == *" $dir "* ]]; then printf '%s %s %s\n' "$dir" "$prj" "$pkg"; fi
    done
    return 0
}

# Rows for names that are packages or directories. An unknown name fails.
rows_for_names() {
    local name dir prj pkg found
    for name in "$@"; do
        found=
        while read -r dir prj pkg; do
            if [[ $name == "$pkg" || $name == "$dir" ]]; then
                printf '%s %s %s\n' "$dir" "$prj" "$pkg"
                found=1
            fi
        done < <(rows)
        [[ -n $found ]] || { echo "obs-sync: no package or directory named $name" >&2; return 1; }
    done
}

# The top-level directories with changes from BEFORE to AFTER, or "--all"
# when BEFORE is not usable: a new branch sends all zeros, and a forced
# push can name a commit that is no longer here.
changed_dirs() {
    local before=$1 after=$2
    if [[ -z $before || $before =~ ^0+$ ]] || ! git cat-file -e "$before^{commit}" 2>/dev/null; then
        echo --all
        return
    fi
    git diff --name-only "$before" "$after" | awk -F/ 'NF > 1 { print $1 }' | sort -u | tr '\n' ' '
}

select_rows() { # BEFORE AFTER
    local dirs
    dirs=$(changed_dirs "$1" "$2")
    if [[ $dirs == --all ]]; then
        rows
    else
        # shellcheck disable=SC2086 # one word per directory
        rows_for_dirs $dirs
    fi
}

trigger() { # PROJECT PACKAGE
    curl -fsS --retry 3 --retry-all-errors --max-time 60 -X POST \
        -H "Authorization: Token $OBS_TOKEN" \
        -H "Content-Type: application/octet-stream" \
        "$api/trigger/runservice?project=$1&package=$2" >/dev/null
}

case "${1:-}" in
--list)
    rows
    exit 0
    ;;
--dry-run)
    shift
    if [[ ${1:-} == --all ]]; then
        rows
    else
        [[ $# -eq 2 ]] || { echo "usage: $0 --dry-run BEFORE AFTER | --dry-run --all" >&2; exit 2; }
        select_rows "$1" "$2"
    fi
    exit 0
    ;;
"") ;;
*)
    echo "usage: $0 [--list | --dry-run BEFORE AFTER | --dry-run --all]" >&2
    exit 2
    ;;
esac

if [[ -z ${OBS_TOKEN:-} ]]; then
    echo "::error::The OBS_TOKEN secret is not set (osc token --create --operation runservice)."
    exit 1
fi

case "${EVENT:-}" in
workflow_dispatch)
    if [[ -n ${REQUESTED:-} ]]; then
        # shellcheck disable=SC2086 # one word per name
        selected=$(rows_for_names $REQUESTED)
    else
        selected=$(rows)
    fi
    ;;
push)
    selected=$(select_rows "${BEFORE:-}" "${AFTER:-HEAD}")
    ;;
*)
    echo "::error::obs-sync: unexpected event '${EVENT:-}'"
    exit 1
    ;;
esac

if [[ -z $selected ]]; then
    echo "No package directory changed; nothing to sync."
    exit 0
fi

failed=0
while read -r dir prj pkg; do
    if trigger "$prj" "$pkg"; then
        echo "Synced $prj/$pkg ($dir/)"
    else
        echo "::error::Could not trigger $prj/$pkg ($dir/)"
        failed=1
    fi
done <<< "$selected"
exit "$failed"
