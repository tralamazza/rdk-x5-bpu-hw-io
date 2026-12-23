# Top-level entry points. All compilation happens in an arm64 Linux
# container because the artifact is an aarch64 Linux kernel module built
# against the stock 6.1.83 header tree (the Mac is arm64, so it is native).
#
# Board targets take BOARD=root@<board-ip>; there is no default address.

RUN := ./scripts/container.sh

.PHONY: all fetch module deb sparse ring-owner check formal-check check-board revert-board clean distclean

all: module

fetch:
	$(RUN) ./scripts/fetch-stock.sh

module:
	$(RUN) ./scripts/build-module.sh

deb: module
	$(RUN) ./scripts/build-deb.sh

sparse:
	$(RUN) ./scripts/check-sparse.sh

# Compile-only proof that the session-owner gate still builds against the ABI
# header; running it needs a live board (see docs/try-it-out.md).
ring-owner:
	$(RUN) sh -c 'mkdir -p build && gcc -O2 -Wall -Isrc tests/ring_owner.c -o build/ring-owner'

check:
	$(RUN) ./scripts/check.sh

formal-check:
	./formal/check.sh

# Read-only: does an installed board still match this build?
check-board:
	./scripts/install-module.sh --verify $(if $(BOARD),--host $(BOARD),)

revert-board:
	./scripts/install-module.sh --revert $(if $(BOARD),--host $(BOARD),)

clean:
	rm -rf build

distclean:
	rm -rf build .cache
