ifneq ($(KERNELRELEASE),)
obj-m := sbpipe.o
else
KDIR ?= /lib/modules/$(shell uname -r)/build
CC ?= cc

.PHONY: all module userspace negative clean
all: module userspace negative

module:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" W=1 modules

userspace: tests/sbpipe_test

tests/sbpipe_test: tests/sbpipe_test.c tests/records.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -O2 -Wall -Wextra -Werror -pthread $< -o $@ $(LDFLAGS)

negative:
	mkdir -p .negative
	cp sbpipe.c .negative/sbpipe.c
	printf '%s\n' 'obj-m := sbpipe.o' 'ccflags-y += -DSBPIPE_TEST_BOUNDED_WAIT' > .negative/Kbuild
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)/.negative" W=1 modules

clean:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" clean
	if test -d .negative; then $(MAKE) -C "$(KDIR)" M="$(CURDIR)/.negative" clean; fi
	$(RM) tests/sbpipe_test
endif
