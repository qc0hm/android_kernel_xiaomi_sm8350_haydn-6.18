# SPDX-License-Identifier: GPL-2.0-only
#
# Kleaf's kernel_module() runs `make -C <this dir> M=... O=... KERNEL_SRC=...`
# directly, outside the kernel's top-level Makefile, so KBUILD_EXTMOD, srctree
# and the kernel .config are not set up and the vendor Kbuild below cannot
# evaluate its CONFIG_* / KBUILD_EXTMOD branches.
# Forward such invocations to the kernel kbuild; it then picks Kbuild (the
# vendor makefile, renamed) exactly like build.sh's M= build does.
ifneq ($(KERNEL_SRC),)
.PHONY: all modules modules_install clean
all modules modules_install clean:
# rmnet_core's Module.symvers is produced by the datarmnet/core kernel_module
# target in the same OUT_DIR.
	$(MAKE) -C $(KERNEL_SRC) M=$(M) O=$(O) MO=$(MO) \
		KBUILD_EXTRA_SYMBOLS=$(O)/techpack/datarmnet/core/Module.symvers \
		$(MAKECMDGOALS)
else
include Kbuild
endif
