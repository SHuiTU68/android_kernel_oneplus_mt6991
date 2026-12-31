# SPDX-License-Identifier: GPL-2.0-only
zram-y	:=	zcomp.o zram_drv.o
zram-$(CONFIG_ZRAM_LZ4KDS)	+=	lz4kds_codec.o lz4kds_sddc.o

obj-$(CONFIG_ZRAM)	+=	zram.o
