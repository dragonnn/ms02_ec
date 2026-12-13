KDIR ?= /lib/modules/$(shell uname -r)/build

.PHONY: modules clean install
modules clean:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" $@

install:
	install -Dm644 -t /usr/src/ms02_ec-0.1.0 Kbuild ms02_ec.c dkms.conf LICENSE
	dkms install ms02_ec/0.1.0
