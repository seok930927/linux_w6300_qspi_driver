ifneq ($(KERNELRELEASE),)
obj-m += w6300.o
w6300-y := source/w6300.o
else
KDIR ?= /lib/modules/$(shell uname -r)/build
DTC ?= dtc
CC ?= cc
.PHONY: all modules overlays test clean install
all: modules
modules:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules
install:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules_install
	depmod -a
overlays:
	$(DTC) -@ -I dts -O dtb -o overlays/w6300-rpi5-qspi.dtbo overlays/w6300-rpi5-qspi-overlay.dts
	$(DTC) -@ -I dts -O dtb -o overlays/w6300-rpi5-spi.dtbo overlays/w6300-rpi5-spi-overlay.dts
test:
	$(CC) -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -g tests/test_proto.c -o tests/test_proto
	./tests/test_proto
clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	$(RM) tests/test_proto overlays/*.dtbo
endif
