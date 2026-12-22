#!/usr/bin/env bash
# What a run of the Pages workflow has to do: render the Sashfold 100 again,
# or publish docs/ with the dashboards the last rendering run left behind.
#
# The hundred are rendered by the engine, so a push has something new to
# render them with only if the engine changed. The question is asked of the
# dashboards themselves, not of the push: the newest ones still kept as
# artifacts name the commit they were rendered from, and when nothing but
# docs/ and Markdown files has changed between that commit and this one,
# they are published again as they are. Asking it that way also covers a
# render that failed, or one that a later push took the place of while it
# waited. The nightly run always renders; a run started by hand renders
# unless its "render" input is off. Any run for which the question cannot
# be answered renders.
#
# Reads EVENT (the event's name), AFTER (the commit being published), ASKED
# (the "render" input of a run started by hand) and GH_REPO; needs gh with a
# token that may read the repository and its Actions artifacts. Writes
# render, windows_run and linux_run to $GITHUB_OUTPUT.
set -eu

# "<run id> <commit>" of the newest artifact of that name still kept.
newest() {
    gh api "repos/$GH_REPO/actions/artifacts?name=$1&per_page=30" \
        --jq '[.artifacts[] | select(.expired | not) | select(.workflow_run.head_branch == "main")]
              | sort_by(.created_at) | last
              | if . then "\(.workflow_run.id) \(.workflow_run.head_sha)" else empty end' 2>/dev/null || true
}

# Whether nothing but the website changed from one commit to another. Every
# path touched counts, a renamed file under both of its names; one answer
# lists at most 300 files, and a longer one is not trusted.
only_site_changed() {
    [ "$1" = "$2" ] && return 0
    local files
    files=$(gh api "repos/$GH_REPO/compare/$1...$2" \
        --jq 'if (.files | length) < 300 then (.files[] | .filename, (.previous_filename // empty)) else "?" end' \
        2>/dev/null) || return 1
    [ -z "$files" ] && return 0
    ! printf '%s\n' "$files" | grep -Evq '^docs/|\.md$'
}

read -r windows_run windows_commit <<< "$(newest sashfold100)"
read -r linux_run linux_commit <<< "$(newest sashfold100-linux)"

render=true
if [ -n "$windows_run" ] && [ -n "$linux_run" ]; then
    case "${EVENT:-}" in
    push)
        if only_site_changed "$windows_commit" "${AFTER:-}" && only_site_changed "$linux_commit" "${AFTER:-}"; then
            render=false
        fi
        ;;
    workflow_dispatch)
        if [ "${ASKED:-true}" = false ]; then
            render=false
        fi
        ;;
    esac
fi
if [ "$render" = true ]; then
    windows_run=
    linux_run=
fi

{
    printf 'render=%s\n' "$render"
    printf 'windows_run=%s\n' "$windows_run"
    printf 'linux_run=%s\n' "$linux_run"
} >> "$GITHUB_OUTPUT"
printf 'render=%s windows_run=%s linux_run=%s\n' "$render" "$windows_run" "$linux_run"
