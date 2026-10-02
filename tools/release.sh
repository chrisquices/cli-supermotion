#!/usr/bin/env bash
# Called only by the manual private release job after it verifies both ZIP parts.
set -euo pipefail

umask 077
export GH_REPO="${GITHUB_REPOSITORY:?Missing release repository}"
repo="repos/$GH_REPO"
if [[ "${GITHUB_EVENT_NAME:-}" != workflow_dispatch || "$(gh api "$repo" --jq .visibility)" != private ]]; then
    echo "The executable contains a license. Only manual releases to private repositories are allowed." >&2
    exit 1
fi
assets="$repo/releases/assets"
is_current() {
    local head
    head=$(gh api "$repo/git/ref/heads/main" --jq '.object.sha') || exit 1
    [[ "$head" == "$GITHUB_SHA" ]]
}

if ! is_current; then
    echo "A newer build is pending. Skipping publication."
    exit 0
fi

id=$(gh api "$repo/releases" --jq '.[] | select(.tag_name == "latest") | .id')
if [[ -z "$id" ]]; then
    id=$(gh api --method POST "$repo/releases" -f tag_name=latest -f name=Supermotion \
        -f target_commitish="$GITHUB_SHA" -F draft=true --jq '.id')
fi

# Upload under temporary names so a failed upload leaves both current links intact.
parts=(supermotion.zip.001 supermotion.zip.002)
discard_uploads() {
    for file in "${parts[@]}"; do
        gh release delete-asset latest "$file.next" --yes || true
    done
}
for file in "${parts[@]}"; do
    ln -f "dist/$file" "dist/$file.next"
done
trap discard_uploads EXIT
gh release upload latest dist/supermotion.zip.001.next dist/supermotion.zip.002.next --clobber
release=$(gh api "$repo/releases/$id")
for i in 0 1; do
    file=${parts[i]}
    digest="sha256:$(openssl dgst -sha256 -r "dist/$file" | awk '{print $1}')"
    next[i]=$(jq -er --arg file "$file.next" --arg digest "$digest" \
        '.assets[] | select(.name == $file and .state == "uploaded" and .digest == $digest) | .id' <<< "$release")
    old[i]=$(jq -r --arg file "$file" '.assets[] | select(.name == $file) | .id' <<< "$release")
done
if ! is_current; then
    exit 0
fi

rename() {
    gh api --silent --method PATCH "$assets/$1" -f name="$2"
}

# Take both old parts out of circulation before installing either new part.
rollback() {
    for i in 0 1; do rename "${next[i]}" "${parts[i]}.next" || true; done
    for i in 0 1; do
        if [[ -n "${old[i]}" ]]; then rename "${old[i]}" "${parts[i]}" || true; fi
    done
    discard_uploads
}
trap rollback EXIT
for i in 0 1; do
    if [[ -n "${old[i]}" ]]; then rename "${old[i]}" "${parts[i]}.previous-${old[i]}"; fi
done
for i in 0 1; do rename "${next[i]}" "${parts[i]}"; done

git push --force origin "$GITHUB_SHA:refs/tags/latest"
# The tag and both verified files now match. A failed notes update must
# never roll back the downloads independently of their source revision.
trap - EXIT
for asset in "${old[@]}"; do
    if [[ -n "$asset" ]]; then gh api --method DELETE "$assets/$asset"; fi
done
gh api --silent --method PATCH "$repo/releases/$id" -F draft=false -f make_latest=true -f body='Download **supermotion.zip.001** and **supermotion.zip.002** into the same folder. Open Terminal there and run

```bash
cat supermotion.zip.001 supermotion.zip.002 | /usr/bin/tar -xf - && chmod 700 supermotion
./supermotion --help
```

Requires Apple silicon and macOS 15 or later. Keep both parts and the executable private. They contain your private license.'
