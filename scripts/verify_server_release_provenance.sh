#!/usr/bin/env bash
set -euo pipefail

VERSION="${1:?usage: verify_server_release_provenance.sh <version> [ref] [head_sha] [cmake_file]}"
RELEASE_REF="${2:-${GITHUB_REF:-}}"
HEAD_SHA="${3:-$(git rev-parse HEAD)}"
CMAKE_FILE="${4:-native/CMakeLists.txt}"

if [[ ! "$VERSION" =~ ^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$ ]]; then
  echo "PROVENANCE_ERROR: expected MAJOR.MINOR.PATCH without leading zeros" >&2
  exit 1
fi

if [[ ! "$HEAD_SHA" =~ ^[0-9a-f]{40}$ ]]; then
  echo "PROVENANCE_ERROR: invalid commit SHA '$HEAD_SHA' (expected 40-char lowercase hex)" >&2
  exit 1
fi

ACTUAL_HEAD="$(git rev-parse --verify HEAD)"
if [[ "$ACTUAL_HEAD" != "$HEAD_SHA" ]]; then
  echo "PROVENANCE_ERROR: event commit ${HEAD_SHA} does not match checkout ${ACTUAL_HEAD}" >&2
  exit 1
fi
if [[ ! -f "$CMAKE_FILE" ]]; then
  echo "PROVENANCE_ERROR: missing CMake version source '$CMAKE_FILE'" >&2
  exit 1
fi
CMAKE_VERSION="$(sed -nE 's/^[[:space:]]*project\(HolosReaderServer[[:space:]]+VERSION[[:space:]]+([0-9]+\.[0-9]+\.[0-9]+)([[:space:]]|\)).*/\1/p' "$CMAKE_FILE")"
if [[ "$CMAKE_VERSION" != "$VERSION" ]]; then
  echo "PROVENANCE_ERROR: requested version '$VERSION' must match HolosReaderServer VERSION in '$CMAKE_FILE'" >&2
  exit 1
fi

TAG="v${VERSION}"
if [[ "$RELEASE_REF" != "refs/heads/main" && "$RELEASE_REF" != "refs/tags/${TAG}" ]]; then
  echo "PROVENANCE_ERROR: release build disallowed on ref '$RELEASE_REF' (only refs/heads/main or refs/tags/${TAG} on main is permitted)" >&2
  exit 1
fi

if MAIN_SHA="$(git rev-parse -q --verify refs/remotes/origin/main)"; then
  MAIN_REF=refs/remotes/origin/main
elif MAIN_SHA="$(git rev-parse -q --verify refs/heads/main)"; then
  MAIN_REF=refs/heads/main
else
  echo "PROVENANCE_ERROR: cannot resolve main to verify release lineage" >&2
  exit 1
fi
if [[ "$RELEASE_REF" == "refs/heads/main" ]]; then
  if [[ "$HEAD_SHA" != "$MAIN_SHA" ]]; then
    echo "PROVENANCE_ERROR: commit ${HEAD_SHA} is not the tip of ${MAIN_REF}" >&2
    exit 1
  fi
elif ! git merge-base --is-ancestor "$HEAD_SHA" "$MAIN_SHA"; then
  echo "PROVENANCE_ERROR: commit ${HEAD_SHA} for tag '${TAG}' is not reachable from ${MAIN_REF}" >&2
  exit 1
fi

if git rev-parse -q --verify "refs/tags/${TAG}" >/dev/null 2>&1; then
  TAG_COMMIT="$(git rev-parse --verify "refs/tags/${TAG}^{commit}")"
  if [[ "$TAG_COMMIT" != "$HEAD_SHA" ]]; then
    echo "PROVENANCE_ERROR: existing tag '${TAG}' resolves to ${TAG_COMMIT}, but checkout HEAD is ${HEAD_SHA}. Bump version before releasing." >&2
    exit 1
  fi
  echo "PROVENANCE_OK: verified commit-to-tag binding for ${TAG} (${HEAD_SHA}) on ${RELEASE_REF}"
else
  if [[ "$RELEASE_REF" == "refs/tags/${TAG}" ]]; then
    echo "PROVENANCE_ERROR: tag ref '${RELEASE_REF}' does not resolve in local git repository" >&2
    exit 1
  fi
  echo "PROVENANCE_OK: new release tag ${TAG} for ${HEAD_SHA} on ${RELEASE_REF}"
fi
