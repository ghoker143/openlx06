#!/bin/sh
# Fail if internal state, credentials, proprietary payloads, or dangling private
# references enter the public tree. Run from anywhere inside the repository.
set -eu
cd "$(dirname "$0")/.."

fail() { echo "release check: $*" >&2; exit 1; }

[ "$(git ls-files '*.md' | sort)" = "README.md
README.zh-CN.md" ] || fail "only the two concise README translations may be published"

[ -z "$(git ls-files docs local vendor output dl tools/uart.py)" ] || \
	fail "internal state, local inputs, build outputs, or one-off tools are tracked"

if git grep -n -i -e 'cl[a]ude' -- .; then
	fail "assistant-specific development traces found"
fi
if git grep -n -E -e 'git show [0-9a-f]{7,}:|docs/(DESIGN|TODO|MIPNS)' -- .; then
	fail "reference to private history or documentation found"
fi
if git grep -n -E -e '-----BEGIN (RSA |EC |OPENSSH )?PRIVATE KEY-----' -- .; then
	fail "private key material found"
fi
if git grep -n -i -E -e 'magpie|/tmp/opencode|/home/[^/]+/|/Users/[^/]+/' -- . ':(exclude)tools/check-release.sh'; then
	fail "environment-specific name or path found"
fi

# The source distribution is text-only apart from intentional symlinks and the
# empty data-directory placeholder. This catches accidentally committed blobs.
if git ls-files -z -- ':!buildroot' | xargs -0 file --mime-type | \
	grep -v -E ':[[:space:]]+(text/[^[:space:]]+|application/(mbox|javascript|json|xml)|inode/(x-empty|symlink))$'; then
	fail "non-text payload found; inspect the files listed above"
fi

git diff --check
git diff --check --cached
echo "release checks passed"
