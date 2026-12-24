#!/bin/sh
#
# Builds the 9days lab kernel (sys/src/9/pc64/qa64) and the bootfs archive
# it boots from, with the 6c/6l/6a toolchain produced by crossbuild.sh.
#
# Usage: scripts/kernelbuild.sh
#
set -e

R=`cd \`dirname $0\`/.. && pwd`
B=$R/toolchain
PLAN9=${PLAN9:-/tmp/p9p}

PATH=$PLAN9/bin:$PATH
export PATH

CC=$B/bin/6c
LD=$B/bin/6l
AS=$B/bin/6a
CFLAGS='-FVw'
UINC="-I$R/amd64/include -I$R/sys/include"
KINC="$UINC -I$R/sys/src/9/pc64 -I$R/sys/src/9/pc -I$R/sys/src/9/port"
IINC="-I$B/build/ki"

ktoc() {
	for d in pc64 pc port; do
		[ -f $R/sys/src/9/$d/$1.c ] && { echo $R/sys/src/9/$d/$1.c; return; }
	done
	for d in pc64 pc port; do
		[ -f $R/sys/src/9/$d/$1.s ] && { echo $R/sys/src/9/$d/$1.s; return; }
	done
	echo "kernelbuild: no source for $1" 1>&2
	exit 1
}

gen_i() {
	echo "uchar $2[]={"
	xd -1x < "$1" | sed -e 's/^[0-9a-f][0-9a-f]* //' -e 's/ ([0-9a-f][0-9a-f])/0x\1,/g'
	echo "};"
}

kbuild() {
	for o in "$@"; do
		f=`ktoc $o`
		case $f in
		*.s) (cd `dirname $f` && $AS $CFLAGS $KINC `basename $f`);;
		*)   (cd `dirname $f` && $CC $CFLAGS $KINC $IINC `basename $f`);;
		esac
	done
}

ubin() {
	f=$1
	shift
	out=$1
	shift
	d=`dirname $f`
	o=`basename $f .c`
	(cd "$d" && $CC $CFLAGS $UINC $o.c)
	$LD -l -o "$out" "$d/$o.6" "$@"
}

(cd "$R/sys/src/libc/port" && $CC $CFLAGS $UINC _assert.c)

LIBOBJS=""
for f in `ls $B/obj/9syscall/*.6` $R/sys/src/libc/port/*.6 $R/sys/src/libc/9sys/*.6 \
	$R/sys/src/libc/fmt/*.6 $R/sys/src/libc/amd64/*.6 $R/sys/src/libc/ucd/*.6 $R/sys/src/libbio/*.6; do
	case $f in
	*libc/port/crypt.6|*libc/port/netcrypt.6) continue ;;
	$R/sys/src/libc/port/*.6)
		s=`basename $f .6`
		[ -f "$R/sys/src/libc/amd64/$s.6" ] && continue ;;
	esac
	LIBOBJS="$LIBOBJS $f"
done

KLIBOBJS=""
for f in `ls $R/sys/src/libc/fmt/*.6 $R/sys/src/libc/amd64/*.6 \
	$R/sys/src/libc/ucd/*.6 $R/sys/src/libc/port/*.6`; do
	case $f in
	*libc/port/crypt.6|*libc/port/netcrypt.6|*libc/port/lock.6|*libc/port/qlock.6|\
	*libc/port/malloc.6|*libc/port/free.6|*libc/port/calloc.6|*libc/port/realloc.6|\
	*libc/port/atnotify.6|*libc/port/procsetname.6|*libc/port/exits.6|*libc/port/abort.6|\
	*libc/port/sysfatal.6|*libc/port/_assert.6|\
	*libc/fmt/print.6|*libc/fmt/fmtlock.6|*libc/fmt/fmtunlock.6|\
	*libc/9sys/convD2M.6|*libc/9sys/convM2D.6|*libc/9sys/convM2S.6|\
	*libc/9sys/convS2M.6|*libc/9sys/dirmodefmt.6|*libc/9sys/fcallfmt.6|\
	*libc/9sys/read9pmsg.6) continue ;;
	$R/sys/src/libc/port/*.6)
		s=`basename $f .6`
		[ -f "$R/sys/src/libc/amd64/$s.6" ] && continue ;;
	esac
	KLIBOBJS="$KLIBOBJS $f"
done
for f in $R/sys/src/libc/9sys/convD2M.6 $R/sys/src/libc/9sys/convM2D.6 \
	$R/sys/src/libc/9sys/convM2S.6 $R/sys/src/libc/9sys/convS2M.6 \
	$R/sys/src/libc/9sys/dirmodefmt.6; do
	KLIBOBJS="$KLIBOBJS $f"
done

# --- kernel helper images ---------------------------------------------------

echo '* kernel: apbootstrap, rebootcode, initcode' 1>&2
mkdir -p "$B/build/ki"
KTZERO=0xffffffff80110000
APBOOTSTRAP=0xffffffff80007000
REBOOTADDR=0x11000

(cd "$R/sys/src/9/pc64" && $AS $CFLAGS $KINC apbootstrap.s \
	&& $LD -l -o "$B/build/apbootstrap" -T$APBOOTSTRAP -R1 -s apbootstrap.6)
gen_i "$B/build/apbootstrap" apbootstrap > "$B/build/ki/apbootstrap.i"

(cd "$R/sys/src/9/pc64" && $AS $CFLAGS $KINC rebootcode.s \
	&& $LD -l -o "$B/build/rebootcode" -T$REBOOTADDR -R1 -s rebootcode.6)
gen_i "$B/build/rebootcode" rebootcode > "$B/build/ki/rebootcode.i"

(cd "$R/sys/src/9/pc" && $CC $CFLAGS $KINC init9.c)
(cd "$R/sys/src/9/port" && $CC $CFLAGS $KINC initcode.c)
$LD -l -o "$B/build/initcode.out" -R1 -s \
	"$R/sys/src/9/pc/init9.6" "$R/sys/src/9/port/initcode.6" \
	$B/obj/9syscall/bind.6 $B/obj/9syscall/exec.6 $B/obj/9syscall/open.6 \
	$B/obj/9syscall/_exits.6 $B/obj/9syscall/errstr.6 \
	$R/sys/src/libc/9sys/rerrstr.6 $R/sys/src/libc/port/utfecpy.6 \
	$R/sys/src/libc/port/memccpy.6 $R/sys/src/libc/port/strecpy.6
gen_i "$B/build/initcode.out" initcode > "$B/build/ki/initcode.i"

echo '* kernel: libs' 1>&2
(cd "$R/sys/src/libaml" && for f in *.c; do $CC $CFLAGS $KINC $f; done)
(cd "$R/sys/src/libmp/port" && for f in *.c; do case $f in *test*) continue;; esac; $CC $CFLAGS $KINC $f; done)
(cd "$R/sys/src/libmp/amd64" && for s in *.s; do $AS $CFLAGS $KINC $s; done)
(cd "$R/sys/src/libsec/port" && for f in genrandom fastrand prng chacha chachablock md5block sha1block hmac sha1 aes aes_gcm tsmemcmp des ccpoly poly1305 pbkdf2 aesni; do $CC $CFLAGS $KINC -I$R/sys/src/libmp/port $f.c; done)

# --- bootfs userland --------------------------------------------------------

echo '* kernel: bootfs binaries' 1>&2
(cd "$R/sys/src/libauth" && for f in *.c; do $CC $CFLAGS $UINC $f; done)
(cd "$R/sys/src/libauthsrv" && for f in *.c; do case $f in *authpak*|*crt*) continue;; esac; $CC $CFLAGS $UINC $f; done)
(cd "$R/sys/src/libndb" && for f in *.c; do $CC $CFLAGS $UINC $f; done)
UB="$B/bootfs"
rm -rf "$UB" "$B/boot" && mkdir -p "$UB/bin" "$UB/rc/bin" "$UB/rc/lib" "$B/boot"
cp "$R/rc/lib/rcmain" "$UB/rc/lib/rcmain"
cp "$R/scripts/bootrc" "$UB/rc/bin/bootrc"

for f in bind unmount cat echo ls sleep chmod; do
	ubin $R/sys/src/cmd/$f.c "$UB/bin/$f" $LIBOBJS
done

(cd "$R/sys/src/cmd/rc" && /tmp/p9p/bin/yacc -d syn.y >/dev/null && for f in y.tab code exec getflags glob here io lex pcmd pfnc simple subr trap tree var havefork plan9; do $CC $CFLAGS $UINC -DPlan9 $f.c; done)
$LD -l -o "$UB/bin/rc" $R/sys/src/cmd/rc/*.6 $LIBOBJS

ubin $R/sys/src/cmd/init.c "$UB/bin/init" $LIBOBJS \
	$R/sys/src/libauth/*.6 `ls $R/sys/src/libauthsrv/*.6 | grep -v _asgetpakkey` \
	$R/sys/src/libndb/*.6 $R/sys/src/libip/*.6 \
	$R/sys/src/libsec/port/genrandom.6 $R/sys/src/libsec/port/fastrand.6 \
	$R/sys/src/libsec/port/prng.6 $R/sys/src/libsec/port/chacha.6 \
	$R/sys/src/libsec/port/chachablock.6 $R/sys/src/libsec/port/md5block.6 \
	$R/sys/src/libsec/port/sha1block.6 $R/sys/src/libsec/port/hmac.6 \
	$R/sys/src/libsec/port/sha1.6 $R/sys/src/libsec/port/aes.6 \
	$R/sys/src/libsec/port/aes_gcm.6 $R/sys/src/libsec/port/tsmemcmp.6 \
	$R/sys/src/libsec/port/des.6 $R/sys/src/libsec/port/aesni.6 \
	$R/sys/src/libsec/port/ccpoly.6 $R/sys/src/libsec/port/poly1305.6 \
	$R/sys/src/libsec/port/pbkdf2.6 $R/sys/src/libmp/port/*.6 \
	$R/sys/src/libc/port/crypt.6
ubin $R/sys/src/cmd/aux/cpuid.c "$UB/bin/cpuid" $LIBOBJS
(cd "$R/sys/src/libflate" && for f in *.c; do $CC $CFLAGS $UINC $f; done)
ubin $R/sys/src/cmd/paqfs/paqfs.c "$UB/bin/paqfs" $LIBOBJS \
	$R/sys/src/libflate/*.6 $R/sys/src/libsec/port/sha1.6 $R/sys/src/libsec/port/sha1block.6 $R/sys/src/libsec/port/hmac.6
ubin $R/sys/src/9/boot/boot.c "$B/boot/boot" $LIBOBJS
cp "$B/6.vmx" "$UB/bin/vmx"
if [ -f "$B/bzImage" ]; then cp "$B/bzImage" "$UB/bzImage"; fi
if [ -f "$B/initramfs" ]; then cp "$B/initramfs" "$UB/initramfs"; fi


# --- bootfs.paq -------------------------------------------------------------

echo '* kernel: bootfs.paq' 1>&2
gcc -O1 -o "$B/bin/mkpaqfs" -I$PLAN9/include -I"$R/sys/src/cmd/paqfs" \
	"$R/sys/src/cmd/paqfs/mkpaqfs.c" \
	$PLAN9/lib/libflate.a $PLAN9/lib/libbio.a $PLAN9/lib/libmp.a \
	$PLAN9/lib/libsec.a $PLAN9/lib/lib9.a
"$B/bin/mkpaqfs" -9 -b 65536 -o "$B/boot/bootfs.paq" "$UB"
cp "$UB/bin/paqfs" "$B/boot/paqfs"

# --- kernel objects ---------------------------------------------------------

echo '* kernel: compile' 1>&2
for h in mp.h io.h ahci.h; do
	[ -f "$R/sys/src/9/pc/$h" ] && cp "$R/sys/src/9/pc/$h" "$R/sys/src/9/pc64/$h"
done
sed 's/extern //;s,;.*/\* (.*) \*/, = "\1";,' "$R/sys/src/9/port/error.h" > "$R/sys/src/9/port/errstr.h"
python3 "$R/scripts/mksystab.py" "$R"
PORT='alarm alloc allocb auth cache chan dev edf fault iomap memmap page parse pgrp portclock print proc qio qlock random rdb rebootcmd segment syscallfmt sysfile sysproc taslock tod xalloc userinit'
DEVS='devroot devcons devswap devenv devpipe devproc devmnt devsrv devshr devdup devrtc devcap devsegment devuart devpnp devarch devkbd devvmx'
OBJ='l cga fpu i8253 i8259 main memory mmu irq trap bootargs squidboy'
MISC='pci pcipc archgeneric archacpi archmp mp apic ec hpet mtrr uarti8250 uartisa'
kbuild $PORT $DEVS $OBJ $MISC

# --- root files and final link ---------------------------------------------

echo '* kernel: root files' 1>&2
python3 "$R/scripts/mkroot.py" "$R/sys/src/9/pc64/qa64" \
	"$B/build/ki/qa64.root.s" "$B/build/ki/qa64.rootc.c" "$B/boot"
(cd "$B/build/ki" && $AS $CFLAGS $KINC qa64.root.s && $CC $CFLAGS $KINC qa64.rootc.c)

echo '* kernel: link' 1>&2
KO=
for o in $PORT $DEVS $OBJ $MISC; do
	KO="$KO `ktoc $o | sed 's,\.[cs]$,.6,'`"
done
KO="$KO $B/build/ki/qa64.root.6 $B/build/ki/qa64.rootc.6"
KO="$KO $R/sys/src/libaml/*.6 $R/sys/src/libmp/port/*.6 \
	$R/sys/src/libmp/amd64/mpvecadd.6 $R/sys/src/libmp/amd64/mpvecdigmuladd.6 \
	$R/sys/src/libmp/amd64/mpvecdigmulsub.6 $R/sys/src/libmp/amd64/mpvecsub.6 \
	$R/sys/src/libmp/amd64/mpdigdiv.6 \
	$R/sys/src/libsec/port/genrandom.6 $R/sys/src/libsec/port/fastrand.6 \
	$R/sys/src/libsec/port/prng.6 $R/sys/src/libsec/port/chacha.6 \
	$R/sys/src/libsec/port/chachablock.6 $R/sys/src/libsec/port/md5block.6 \
	$R/sys/src/libsec/port/sha1block.6 $R/sys/src/libsec/port/hmac.6 \
	$R/sys/src/libsec/port/sha1.6 $R/sys/src/libsec/port/aes.6 \
	$R/sys/src/libsec/port/aes_gcm.6 $R/sys/src/libsec/port/tsmemcmp.6 \
	$R/sys/src/libsec/port/des.6"
$LD -l -o "$B/9qa64" -T$KTZERO -R4096 -l $KO $KLIBOBJS
ls -l "$B/9qa64"
echo '* done: ' "$B/9qa64" "$B/boot/bootfs.paq"
