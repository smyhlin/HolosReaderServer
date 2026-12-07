#!/usr/bin/env bash
set -euo pipefail

VERSION="${1:?usage: verify_server_release_provenance.sh <version> [ref] [head_sha] [cmake_file]}"
RELEASE_REF="${2:-${GITHUB_REF:-}}"
HEAD_SHA="${3:-$(git rev-parse HEAD)}"
CMAKE_FILE="${4:-native/CMakeLists.txt}"

if [[ ! "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  echo "PROVENANCE_ERROR: invalid semver version '$VERSION' (expected MAJOR.MINOR.PATCH)" >&2
  exit 1
fi

if [[ ! "$HEAD_SHA" =~ ^[0-9a-f]{40}$ ]]; then
  echo "PROVENANCE_ERROR: invalid commit SHA '$HEAD_SHA' (expected 40-char lowercase hex)" >&2
  exit 1
fi

if [[ -f "$CMAKE_FILE" ]]; then
  CMAKE_VERSION="$(sed -nE 's/^[[:space:]]*project\(HolosReaderServer[[:space:]]+VERSION[[:space:]]+([0-9]+\.[0-9]+\.[0-9]+).*/\1/p' "$CMAKE_FILE" | head -n 1)"
  if [[ -z "$CMAKE_VERSION" ]]; then
    echo "PROVENANCE_ERROR: failed to parse HolosReaderServer VERSION from '$CMAKE_FILE'" >&2
    exit 1
  fi
  if [[ "$CMAKE_VERSION" != "$VERSION" ]]; then
    echo "PROVENANCE_ERROR: requested version '$VERSION' does not match '$CMAKE_FILE' VERSION '$CMAKE_VERSION'" >&2
    exit 1
  fi
fi

TAG="v${VERSION}"

if [[ "$RELEASE_REF" == "refs/heads/main" ]]; then
  :
elif [[ "$RELEASE_REF" == "refs/tags/${TAG}" ]]; then
  MAIN_REF=""
  if git rev-parse -q --verify "refs/heads/main" >/dev/null 2>&1; then
    MAIN_REF="refs/heads/main"
  elif git rev-parse -q --verify "refs/remotes/origin/main" >/dev/null 2>&1; then
    MAIN_REF="refs/remotes/origin/main"
  else
    echo "PROVENANCE_ERROR: cannot verify tag '${TAG}' lineage because neither refs/heads/main nor refs/remotes/origin/main is present" >&2
    exit 1
  fi

  if ! git merge-base --is-ancestor "$HEAD_SHA" "$MAIN_REF"; then
    echo "PROVENANCE_ERROR: commit ${HEAD_SHA} for tag '${TAG}' is not reachable from ${MAIN_REF}" >&2
    exit 1
  fi
else
  echo "PROVENANCE_ERROR: release build disallowed on ref '$RELEASE_REF' (only refs/heads/main or refs/tags/${TAG} on main is permitted)" >&2
  exit 1
fi

if git rev-parse -q --verify "refs/tags/${TAG}" >/dev/null 2>&1; then
  TAG_COMMIT="$(git rev-list -n 1 "refs/tags/${TAG}")"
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
