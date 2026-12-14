#!/bin/sh
# One-time setup per clone: enable the repo's git hooks.
cd "$(dirname "$0")/.." && git config core.hooksPath .githooks && echo "hooks enabled"
