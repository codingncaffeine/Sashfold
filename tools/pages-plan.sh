#!/usr/bin/env bash
# What a run of the Pages workflow has to do: render the Sashfold 100 again,
# or publish docs/ with the dashboards the last rendering run left behind.
#
# The hundred are rendered by the engine, so a push that changes only docs/
# or a Markdown file has nothing new to render them with. Such a push, and a
# run started by hand with rendering switched off, reuses the newest
# dashboards that are still kept as artifacts. Every other run renders, and
# so does any run for which the question cannot be answered.
#
# Reads EVENT (the event's name), BEFORE and AFTER (a push's two commits),
# ASKED (the "render" input of a run started by hand) and GH_REPO; needs gh
# with a token that may read the repository and its Actions artifacts.
# Writes render, windows_run and linux_run to $GITHUB_OUTPUT.
set -eu

render=true
case "${EVENT:-}" in
push)
    # Every path the push touched, a renamed file under both of its names.
    # One answer lists at most 300 files; a longer one is not trusted.
    files=$(gh api "repos/$GH_REPO/compare/${BEFORE:-}...${AFTER:-}" \
        --jq 'if (.files | length) < 300 then (.files[] | .filename, (.previous_filename // empty)) else "?" end' \
        2>/dev/null) || files='?'
    if [ -n "$files" ] && ! printf '%s\n' "$files" | grep -Evq '^docs/|\.md$'; then
        render=false
    fi
    ;;
workflow_dispatch)
    if [ "${ASKED:-true}" = false ]; then
        render=false
    fi
    ;;
esac

# The run whose artifact of that name is the newest one still kept.
newest_run() {
    gh api "repos/$GH_REPO/actions/artifacts?name=$1&per_page=30" \
        --jq '[.artifacts[] | select(.expired | not) | select(.workflow_run.head_branch == "main")]
              | sort_by(.created_at) | last | .workflow_run.id // empty' 2>/dev/null || true
}

windows_run=
linux_run=
if [ "$render" = false ]; then
    windows_run=$(newest_run sashfold100)
    linux_run=$(newest_run sashfold100-linux)
    if [ -z "$windows_run" ] || [ -z "$linux_run" ]; then
        render=true
    fi
fi

{
    printf 'render=%s\n' "$render"
    printf 'windows_run=%s\n' "$windows_run"
    printf 'linux_run=%s\n' "$linux_run"
} >> "$GITHUB_OUTPUT"
printf 'render=%s windows_run=%s linux_run=%s\n' "$render" "$windows_run" "$linux_run"
