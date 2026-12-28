#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
APP="${ROOT}/build/BriansHypervisor.app"
KERNEL="${1:-${ROOT}/examples/hello_guest/build/hello_guest.elf}"
open -W -n "${APP}" --args --tty "$(tty)" --cpus 4 --kernel "${KERNEL}" --gui --net
