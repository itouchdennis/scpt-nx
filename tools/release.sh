#!/usr/bin/env bash
# Publish the release that CMakeLists.txt and CHANGELOG.md name, from dev, and check that it all arrived:
#   dev and the tag pushed, the release workflow run (started by the tag; by hand should GitHub not start it), the
#   release there with its files, main pushed, and the builder image that the Windows and Docker builders download
#   (:latest) made from the tag's commit.
# Usage: tools/release.sh    on dev, everything committed
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

REPO=itouchdennis/scpt-nx
IMAGE=itouchdennis/scpt-nx-builder
fail() { echo "error: $*" >&2; exit 1; }

version="$(sed -nE 's/^ *project\(scpt VERSION ([0-9.]+) .*/\1/p' CMakeLists.txt | head -1)"
tag="v$version"
[ "$(git branch --show-current)" = dev ] || fail "not on dev"
[ -z "$(git status --porcelain)" ] || fail "uncommitted changes"
[ "$(grep -c "^## $tag\$" CHANGELOG.md)" = 1 ] || fail "CHANGELOG.md has no section '## $tag'"
git fetch -q origin
git merge-base --is-ancestor origin/main HEAD || fail "origin/main has commits dev has not"
if git ls-remote --exit-code origin "refs/tags/$tag" >/dev/null; then fail "$tag is on GitHub already"; fi
sha="$(git rev-parse HEAD)"

echo "== $tag from ${sha:0:7}"
git push origin dev
git tag -f "$tag" "$sha"
git push origin "refs/tags/$tag"

run_id() {
    gh run list -R "$REPO" --workflow release.yml --limit 10 --json databaseId,headSha \
        -q "[.[] | select(.headSha == \"$sha\")][0].databaseId // empty"
}
run=
for _ in $(seq 12); do
    run="$(run_id)"
    [ -n "$run" ] && break
    sleep 5
done
if [ -z "$run" ]; then
    echo "== GitHub did not start the release for the tag: starting it"
    gh workflow run release.yml -R "$REPO" --ref "$tag" -f tag="$tag"
    for _ in $(seq 12); do
        sleep 5
        run="$(run_id)"
        [ -n "$run" ] && break
    done
fi
[ -n "$run" ] || fail "no release run for $tag"
echo "== https://github.com/$REPO/actions/runs/$run"
gh run watch "$run" -R "$REPO" --exit-status --interval 20 >/dev/null || fail "the release run failed"

files="$(gh release view "$tag" -R "$REPO" --json assets -q '[.assets[].name] | sort | join(" ")')"
[ "$files" = "HOW_TO_BUILD.md build-nro-docker.sh build-nro-windows.bat" ] || fail "the release's files: $files"
# the digest of an image's tag, from the registry as anyone may read it
digest() {
    local token
    token="$(curl -fsS "https://ghcr.io/token?scope=repository:$IMAGE:pull" | sed -nE 's/.*"token":"([^"]+)".*/\1/p')"
    curl -fsSI -H "Authorization: Bearer $token" -H "Accept: application/vnd.oci.image.index.v1+json" \
        -H "Accept: application/vnd.docker.distribution.manifest.list.v2+json" \
        -H "Accept: application/vnd.oci.image.manifest.v1+json" \
        "https://ghcr.io/v2/$IMAGE/manifests/$1" | tr -d '\r' | sed -nE 's/^docker-content-digest: //Ip'
}
# main last: its own image build then finds the release's there and leaves it
git push origin dev:main
latest="$(digest latest)" made="$(digest "$sha")"
[ -n "$made" ] && [ "$latest" = "$made" ] || fail "$IMAGE:latest is not the image of $tag"
echo "== $tag is out, and the builders download its image ($latest)"
