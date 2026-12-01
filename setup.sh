#!/usr/bin/env bash
# BitwigOS setup — точка входа. Делегирует setup/setup.sh.
set -euo pipefail
DIR="$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")"
exec bash "$DIR/setup/setup.sh" "$@"