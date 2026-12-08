#!/bin/bash

set -eu

dir="$1"
COPPERMINE_DATE=$(date -u)
COPPERMINE_COMMIT=$( \
  cd "$dir"; \
  if test -e .git; then \
    git rev-parse HEAD 2>/dev/null | tr -d '\n'; \
  elif test -e COPPERMINE_COMMIT; then \
    cat COPPERMINE_COMMIT; \
  fi)
COPPERMINE_VERSION=$( \
  cd "$dir"; \
  if test -e .git; then \
    git describe --tags --match 'v*' | cut -c 2- | tr -d '\n'; \
  elif test -e COPPERMINE_VERSION; then \
    cat COPPERMINE_VERSION; \
  fi)

if [[ "${COPPERMINE_VERSION}" == "" ]]; then
  COPPERMINE_VERSION="0.0.0"
fi

get_version_field() {
  echo ${COPPERMINE_VERSION}-0 | cut -d- -f$1
}

get_version_dot () {
  echo $(get_version_field 1) | cut -d. -f$1
}

COPPERMINE_VERSION_MAJOR=$(get_version_dot 1)
COPPERMINE_VERSION_MINOR=$(get_version_dot 2)
COPPERMINE_VERSION_PATCH=$(get_version_dot 3)
COPPERMINE_VERSION_COMMIT=$(get_version_field 2)

cat <<EOF
#define COPPERMINE_VERSION       "$COPPERMINE_VERSION"
#define COPPERMINE_VERSION_MAJOR $COPPERMINE_VERSION_MAJOR
#define COPPERMINE_VERSION_MINOR $COPPERMINE_VERSION_MINOR
#define COPPERMINE_VERSION_PATCH $COPPERMINE_VERSION_PATCH
#define COPPERMINE_VERSION_COMMIT $COPPERMINE_VERSION_COMMIT
#define COPPERMINE_COMMIT        "$COPPERMINE_COMMIT"
#define COPPERMINE_DATE          "$COPPERMINE_DATE"
EOF
