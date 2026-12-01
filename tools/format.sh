#!/usr/bin/env bash
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"
args=(--dry-run --Werror)
case "${1:---check}" in
    --write) args=(-i) ;;
    --check) ;;
    *) echo "Usage: $0 [--check|--write]" >&2; exit 2 ;;
esac
# Git omits ignored build products and does not descend into submodules.
git ls-files --cached --others --exclude-standard -z -- \
    '*.c' '*.cc' '*.cpp' '*.cxx' '*.h' '*.hh' '*.hpp' '*.hxx' '*.inc' '*.inl' '*.ipp' \
    ':(exclude)vendor/**' ':(exclude)third_party/**' |
    while IFS= read -r -d '' file; do
        if [[ -f "$file" && ! -L "$file" ]]; then printf '%s\0' "$file"; fi
    done |
    xargs -0 -r clang-format --style=file:.clang-format "${args[@]}" --
