TARGET  = ax_usb_nic
KDIR    := /lib/modules/$(shell uname -r)/build
PWD     = $(shell pwd)
RULE_FILE = 50-ax_usb_nic.rules
RULE_PATH = /etc/udev/rules.d/

BLACKLIST_FILE = ax_usb_nic_blacklist.conf
BLACKLIST_PATH = /etc/modprobe.d/

obj-m := $(TARGET).o
$(TARGET)-objs := ax_main.o ax88179a_772d.o ax_ptp.o
EXTRA_CFLAGS = -fno-pie
TOOL_EXTRA_CFLAGS = -Werror

ifneq (,$(filter $(SUBLEVEL),14 15 16 17 18 19 20 21))
MDIR    = kernel/drivers/usb/net
else
MDIR    = kernel/drivers/net/usb
endif

KERNEL_CLANG := $(shell grep -qi clang /proc/version && command -v clang >/dev/null 2>&1 && echo 1)
ifeq ($(KERNEL_CLANG),1)
KBUILD_ARGS += LLVM=1
TOOL_CC := clang
endif

DANGLING_FLAG = $(call cc-option,-Wdangling)
ifneq ($(KERNELRELEASE),)
ifeq ($(call cc-option-yn,-Wdangling),n)
$(info [INFO] compiler ($(TOOL_CC)) does not support -Wdangling, ignoring option (issues can arise))
endif
endif

ccflags-y += $(EXTRA_CFLAGS)
ccflags-y += -O3 -march=x86-64-v2 -mtune=generic $(DANGLING_FLAG)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) $(KBUILD_ARGS) W=1 C=2 modules
	rm -f compile_commands.json
	$(MAKE) -C $(KDIR) M=$(PWD) $(KBUILD_ARGS) compile_commands.json
	python3 -c 'import json; f="compile_commands.json"; d=json.load(open(f)); [x.update({"directory": "$(realpath $(KDIR))"}) for x in d]; json.dump(d, open(f, "w"), indent=2)'
	$(TOOL_CC) $(TOOL_EXTRA_CFLAGS) ax88179_programmer.c -o ax88179_programmer
	$(TOOL_CC) $(TOOL_EXTRA_CFLAGS) ax88179a_programmer.c -o ax88179b_179a_772e_772d_programmer
	$(TOOL_CC) $(TOOL_EXTRA_CFLAGS) ax88179a_ieee.c -o ax88279_179ab_772e_ieee
	$(TOOL_CC) $(TOOL_EXTRA_CFLAGS) axcmd.c -o axcmd

install:
	$(MAKE) -C $(KDIR) M=$(PWD) $(KBUILD_ARGS) INSTALL_MOD_DIR=$(MDIR) modules_install
	depmod -a

install_all:
	$(MAKE) -C $(KDIR) M=$(PWD) $(KBUILD_ARGS) INSTALL_MOD_DIR=$(MDIR) modules_install
	install --group=root --owner=root --mode=0644 $(RULE_FILE) $(RULE_PATH)
	install --group=root --owner=root --mode=0644 $(BLACKLIST_FILE) $(BLACKLIST_PATH)
	depmod -a

uninstall:
ifneq (,$(wildcard /lib/modules/$(shell uname -r)/$(MDIR)/$(TARGET).ko))
	rm -f /lib/modules/$(shell uname -r)/$(MDIR)/$(TARGET).ko
endif

ifneq (,$(wildcard $(RULE_PATH)$(RULE_FILE)))
	rm -f $(RULE_PATH)$(RULE_FILE)
endif

ifneq (,$(wildcard $(BLACKLIST_PATH)$(BLACKLIST_FILE)))
	rm -f $(BLACKLIST_PATH)$(BLACKLIST_FILE)
endif
	depmod -a

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) $(KBUILD_ARGS) clean
	rm -rf *_programmer *_ieee axcmd .tmp_versions compile_commands.json

udev_install:
	install --group=root --owner=root --mode=0644 $(RULE_FILE) $(RULE_PATH)

blacklist_install:
	install --group=root --owner=root --mode=0644 $(BLACKLIST_FILE) $(BLACKLIST_PATH)
