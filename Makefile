ifneq ($(KERNELRELEASE),)
obj-m := vs1003b.o
else
KERNELDIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

all:
	$(MAKE) -C $(KERNELDIR) M=$(PWD) modules
	dtc -@ -I dts -O dtb -o vs1003b.dtbo vs1003b-overlay.dts

clean:
	$(MAKE) -C $(KERNELDIR) M=$(PWD) clean
	rm -f *.dtbo
endif