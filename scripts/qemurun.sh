#!/bin/sh
#
# Boots the lab kernel (toolchain/9qa64, built by kernelbuild.sh) under qemu
# with TCG and feeds rc commands over the serial console; -append console=0
# drives /dev/cons through eia0, so the guest UART bridged by vmx -c lands on
# the same stream.
#
# Usage: scripts/qemurun.sh [commands-file] [vcpus]
#
set -e

R=`cd \`dirname $0\`/.. && pwd`
B=$R/toolchain
CMDS=${1:-/dev/null}
NV=${2:-1}

{
	sleep ${QBOOTWAIT:-60}
	while IFS= read -r line; do
		printf '%s\n' "$line"
		sleep ${QCMDWAIT:-10}
	done < "$CMDS"
	sleep ${QTAILWAIT:-60}
} | exec "$B/bin/qemu" -accel tcg -cpu max -smp 2 -m 1024 \
	-kernel "$B/9qa64" -append "console=0" \
	-display none -monitor none -serial stdio
