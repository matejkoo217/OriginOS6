# SPDX-License-Identifier: GPL-2.0-only
obj-m += vivo_rsc.o
vivo_rsc-y := vivo_rsc_main.o rsc_engine.o rsc_attrs.o
KASAN_SANITIZE := n
# rsc_wlog() sits at the top of every store(), above that function's
# declarations, so allow declarations after it
CFLAGS_rsc_attrs.o := -Wno-declaration-after-statement
CFLAGS_vivo_rsc_main.o := -Wno-declaration-after-statement
