#!/usr/bin/env bash
set -euo pipefail

image="ghcr.io/${GITHUB_REPOSITORY,,}"
release="$image:$GITHUB_REF_NAME"
authfile="$HOME/.docker/config.json"
archives="$RUNNER_TEMP/relay-images"
manifest="$RUNNER_TEMP/published-index.json"
error="$RUNNER_TEMP/registry-error"

# A rerun after image publication must retain the version's original digest.
if skopeo inspect --raw "docker://$release" > "$manifest" 2> "$error"; then
  digest=$(skopeo manifest-digest "$manifest")
else
  cat "$error" >&2
  # GHCR also reports DENIED for a repository before its first push.
  grep -Eiq 'manifest unknown|name unknown|denied' "$error"
  sudo buildah manifest create localhost/relay-release
  for arch in amd64 arm64; do
    sudo buildah manifest add localhost/relay-release "docker-archive:$archives/$arch.tar"
  done
  sudo buildah manifest push --all --authfile "$authfile" \
    --digestfile "$RUNNER_TEMP/relay-digest" localhost/relay-release "docker://$release"
  digest=$(cat "$RUNNER_TEMP/relay-digest")
  skopeo inspect --raw "docker://$image@$digest" > "$manifest"
fi

jq -e '[.manifests[].platform | .os + "/" + .architecture] | sort == ["linux/amd64","linux/arm64"]' "$manifest"
for arch in amd64 arm64; do
  skopeo --override-os linux --override-arch "$arch" inspect --config "docker://$image@$digest" |
    jq -e --arg sha "$GITHUB_SHA" --arg version "${GITHUB_REF_NAME#v}" \
      '.config.Labels["org.opencontainers.image.revision"] == $sha and
       .config.Labels["org.opencontainers.image.version"] == $version'
done
skopeo copy --all --preserve-digests "docker://$image@$digest" "docker://$image:sha-$GITHUB_SHA"
