VERSION  := 0.1.0
KVER     ?= $(shell uname -r)
KDIR     ?= /lib/modules/$(KVER)/build
PREFIX   ?= /usr/local
SBINDIR  ?= $(PREFIX)/sbin
BINDIR   ?= $(PREFIX)/bin
SHAREDIR ?= $(PREFIX)/share/hogs
UNITDIR  ?= /etc/systemd/system
ifeq ($(origin CC),default)
CC       := gcc
endif
CC       ?= gcc
CFLAGS   ?= -O2 -Wall -Wextra -Werror -std=gnu11

.PHONY: all module daemon bench clean install install-bench rpm

all: module daemon bench

module:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)/kernel" modules

daemon: daemon/hogsd

daemon/hogsd: daemon/hogsd.c include/hogs_abi.h
	$(CC) $(CFLAGS) -Iinclude -o daemon/hogsd daemon/hogsd.c

bench: bench/oom-chaos-worker

bench/oom-chaos-worker: bench/oom-chaos-worker.c
	$(CC) $(CFLAGS) -o bench/oom-chaos-worker bench/oom-chaos-worker.c

install: module daemon
	install -d -m 0755 "$(DESTDIR)/lib/modules/$(KVER)/extra"
	install -m 0644 kernel/hogs.ko "$(DESTDIR)/lib/modules/$(KVER)/extra/hogs.ko"
	install -d -m 0755 "$(DESTDIR)$(SBINDIR)"
	install -m 0755 daemon/hogsd "$(DESTDIR)$(SBINDIR)/hogsd"
	install -d -m 0755 "$(DESTDIR)$(UNITDIR)"
	sed "s|@SBINDIR@|$(SBINDIR)|g" packaging/hogsd.service > "$(DESTDIR)$(UNITDIR)/hogsd.service"
	chmod 0644 "$(DESTDIR)$(UNITDIR)/hogsd.service"
	install -d -m 0755 "$(DESTDIR)/etc/modules-load.d"
	printf "hogs\n" > "$(DESTDIR)/etc/modules-load.d/hogs.conf"
	install -d -m 0755 "$(DESTDIR)$(SHAREDIR)/examples"
	install -m 0755 examples/slurm-epilog-hogs.sh "$(DESTDIR)$(SHAREDIR)/examples/slurm-epilog-hogs.sh"
	install -d -m 0755 "$(DESTDIR)/var/log/hogs"

install-bench: bench
	install -d -m 0755 "$(DESTDIR)$(BINDIR)"
	install -m 0755 bench/oom-chaos-worker "$(DESTDIR)$(BINDIR)/oom-chaos-worker"
	install -m 0755 bench/test-oom-scenarios.sh "$(DESTDIR)$(BINDIR)/test-oom-scenarios.sh"
	install -m 0755 bench/test-oom-chaos.sh "$(DESTDIR)$(BINDIR)/test-oom-chaos.sh"

clean:
	@if [ -d "$(KDIR)" ]; then $(MAKE) -C "$(KDIR)" M="$(CURDIR)/kernel" clean; fi
	rm -f daemon/hogsd bench/oom-chaos-worker

rpm:
	rm -rf build-rpm
	mkdir -p build-rpm/BUILD build-rpm/RPMS build-rpm/SOURCES build-rpm/SPECS build-rpm/SRPMS
	mkdir -p "build-rpm/hogs-$(VERSION)"
	cp -a Makefile dkms.conf LICENSE README.md include kernel daemon bench packaging examples "build-rpm/hogs-$(VERSION)/"
	tar -C build-rpm -czf "build-rpm/SOURCES/hogs-$(VERSION).tar.gz" "hogs-$(VERSION)"
	rpmbuild --define "_topdir $(CURDIR)/build-rpm" -ba packaging/hogs.spec
