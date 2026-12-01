#
# SPDX-License-Identifier: BSD-2-Clause
#
# Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
#
# kwbox: the base shell of the wasm kernel (unkernel), the counterpart of
# the busybox in unkernel's Linux initramfs. One static crunched binary
# (crunchgen(1), as /rescue) with the programs a shell, the boot and the
# switch to a distro image need; every name is a link to it in /bin.
# Unlike /rescue it uses the normal paths (no -DRESCUE, except for init):
# the image it goes into links /sbin, /usr/bin and /usr/sbin to /bin.
#
# Not part of a world build (rescue/Makefile does not list it). A world
# built with LOCAL_TOOL_DIRS=rescue/kwbox has its host build tools; then,
# in that world's build environment (make buildenv):
#   make -C rescue/kwbox obj all
# The freebsd-unkernel script scripts/mkworld.sh does both.
#

.include <src.opts.mk>
.include <bsd.linker.mk>

PROG=	kwbox
BINDIR?=/bin
MAN=
MK_SSP=	no
MK_PIE=	no
NO_SHARED=	yes
# No Casper: a static crunch runs its programs without the sandbox
# helpers, as /rescue does.
CRUNCH_BUILDOPTS+=	MK_PIE=no NO_SHARED=yes MK_CASPER=no
.if ${LINKER_TYPE} == "lld" && ${LINKER_VERSION} >= 160000
LDFLAGS+=	-Wl,--allow-multiple-definition
.endif

CRUNCH_SRCDIRS+= bin
CRUNCH_PROGS_bin= cat chmod cp date dd df echo expr hostname kill ln ls \
	mkdir mv pkill ps pwd realpath rm rmdir sh sleep stty sync test
CRUNCH_BUILDTOOLS+= bin/sh
CRUNCH_ALIAS_test= [
CRUNCH_ALIAS_sh= -sh
CRUNCH_SUPPRESS_LINK_-sh= 1
CRUNCH_ALIAS_ln= link
CRUNCH_ALIAS_rm= unlink
CRUNCH_ALIAS_pkill= pgrep

CRUNCH_SRCDIRS+= sbin
CRUNCH_PROGS_sbin= dmesg fsck_ffs ifconfig init md5 mdconfig mount \
	mount_nullfs mount_unionfs newfs reboot route shutdown sysctl umount
# init re-roots (reboot -r) by copying its own binary: the normal init
# embeds a separate seed program that a crunched build does not have.
CRUNCH_BUILDOPTS_init= -DRESCUE
CRUNCH_ALIAS_reboot= halt
CRUNCH_ALIAS_shutdown= poweroff
CRUNCH_ALIAS_fsck_ffs= fsck_ufs
CRUNCH_ALIAS_md5= sha256
CRUNCH_LIBS+=		${OBJTOP}/lib/libifconfig/libifconfig.a
CRUNCH_BUILDOPTS+=	CRUNCH_CFLAGS+=-I${OBJTOP}/lib/libifconfig
CRUNCH_LIBS_ifconfig+=	${LIBNV}

CRUNCH_SRCDIRS+= usr.bin
CRUNCH_PROGS_usr.bin= awk basename cmp cut dirname du env fetch find grep \
	gzip head hexdump id less mktemp printf sed seq sort stat tail tar \
	tee time top touch tr uname uniq vi wc which xargs
CRUNCH_BUILDTOOLS+= usr.bin/awk
CRUNCH_ALIAS_grep= egrep fgrep
CRUNCH_ALIAS_gzip= gunzip zcat
CRUNCH_ALIAS_hexdump= od
CRUNCH_ALIAS_id= whoami
CRUNCH_ALIAS_less= more
CRUNCH_ALIAS_vi= ex
# A static binary cannot load iconv's modules; build vi without iconv.
CRUNCH_BUILDOPTS_vi= -DRESCUE

CRUNCH_SRCDIRS+= usr.sbin
CRUNCH_PROGS_usr.sbin= chown chroot
CRUNCH_ALIAS_chown= chgrp

CRUNCH_LIBS+= -l80211 -lfetch -larchive -lssl -lcrypto -lbz2 -llzma -lprivatezstd \
	-lz -lmd -lregex -lxo -lutil -ledit -ltinfow -lncursesw -lkvm \
	-lelf -ljail -lcrypt -lgeom -lbsdxml -lsbuf -lufs -lm -lpthread

.include <bsd.crunchgen.mk>
.include <bsd.prog.mk>
