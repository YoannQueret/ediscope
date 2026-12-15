#!/bin/bash
# EDIScope release: sets the version, commits, tags and pushes - pushing the tag starts the
# Windows, Linux and macOS builds on GitHub Actions (release.yml); the tag's release appears, with
# the Windows and Linux files, once both builds succeeded - the macOS disk image is added later.
#
# Usage: ./release.sh [X.Y.Z]
#   without a version: the last tag's patch number + 1 (e.g. 2.0.6 -> 2.0.7)
#
# Checks first, changes nothing until confirmed: on master, nothing uncommitted, up to date
# with origin, the tag doesn't exist yet.

set -euo pipefail

cd "$(dirname "$0")"

REMOTE=origin
BRANCH=master
VERSION_FILE=src/version.h
REPO_URL=https://github.com/YoannQueret/ediscope

fail() {
	echo "release.sh: $*" >&2
	exit 1
}

# --- version ---
LAST_TAG=$(git describe --tags --abbrev=0 2>/dev/null || true)
if [ $# -ge 1 ]; then
	VERSION=$1
else
	[[ "$LAST_TAG" =~ ^([0-9]+)\.([0-9]+)\.([0-9]+)$ ]] || fail "no X.Y.Z tag to start from - give the version: ./release.sh X.Y.Z"
	VERSION="${BASH_REMATCH[1]}.${BASH_REMATCH[2]}.$((BASH_REMATCH[3] + 1))"
fi
[[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || fail "'$VERSION' is not a version (X.Y.Z)"

# --- checks ---
[ "$(git rev-parse --abbrev-ref HEAD)" = "$BRANCH" ] || fail "not on $BRANCH"
[ -z "$(git status --porcelain --untracked-files=no)" ] || fail "uncommitted changes - commit or stash them first"
git rev-parse -q --verify "refs/tags/$VERSION" >/dev/null && fail "tag $VERSION already exists"

echo "Fetching $REMOTE..."
git fetch -q "$REMOTE" --tags
git ls-remote --exit-code --tags "$REMOTE" "refs/tags/$VERSION" >/dev/null 2>&1 && fail "tag $VERSION already exists on $REMOTE"
LOCAL=$(git rev-parse "$BRANCH")
UPSTREAM=$(git rev-parse "$REMOTE/$BRANCH")
[ "$LOCAL" = "$UPSTREAM" ] || [ "$(git merge-base "$LOCAL" "$UPSTREAM")" = "$UPSTREAM" ] || fail "$BRANCH is behind $REMOTE/$BRANCH - pull first"

grep -q '^#define EDISCOPE_VERSION "' "$VERSION_FILE" || fail "no EDISCOPE_VERSION in $VERSION_FILE"
CURRENT=$(sed -n 's/^#define EDISCOPE_VERSION "\(.*\)"/\1/p' "$VERSION_FILE")

# --- summary, confirmation ---
echo
echo "Last tag:     ${LAST_TAG:-none}"
echo "New version:  $VERSION   ($VERSION_FILE: $CURRENT -> $VERSION)"
echo "Commits since ${LAST_TAG:-the start}:"
git log --oneline "${LAST_TAG:+$LAST_TAG..}HEAD" | sed 's/^/    /'
echo
echo "This commits \"Version $VERSION\" (unless $VERSION_FILE already says so), tags $VERSION (annotated) and pushes $BRANCH and the tag to $REMOTE."
read -r -p "Go? [y/N] " answer
[[ "$answer" =~ ^[yY]$ ]] || fail "cancelled - nothing changed"

# --- release ---
if [ "$CURRENT" != "$VERSION" ]; then
	sed -i "s/^#define EDISCOPE_VERSION \".*\"/#define EDISCOPE_VERSION \"$VERSION\"/" "$VERSION_FILE"
	git commit -q -m "Version $VERSION" "$VERSION_FILE"
fi
git tag -a "$VERSION" -m "EDIScope $VERSION"
git push -q "$REMOTE" "$BRANCH"
git push -q "$REMOTE" "$VERSION"

echo
echo "EDIScope $VERSION released."
echo "  Builds:  $REPO_URL/actions/workflows/release.yml"
echo "  Release: $REPO_URL/releases/tag/$VERSION (Windows and Linux first, macOS later)"
