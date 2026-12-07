#!/usr/bin/env bash
# git ls-remote returns 2 only when the requested ref is absent.
set -eu
if git ls-remote --exit-code --refs origin "refs/tags/$1" > /dev/null; then
  echo "Tag $1 already exists" >&2
  exit 1
else
  status=$?
  if [[ $status != 2 ]]; then
    exit "$status"
  fi
fi
