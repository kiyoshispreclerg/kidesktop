# Unit tests for the shared/ helpers. `make -C shared/tests check`;
# `make -C shared/tests check SAN=1` adds ASan/UBSan.
CC ?= gcc
CFLAGS ?= -O1 -g
CFLAGS += -Wall -Wextra -Wshadow -I..
ifneq ($(SAN),)
CFLAGS += -fsanitize=address,undefined -fno-omit-frame-pointer
endif

check: test_safefile
	./test_safefile

test_safefile: test_safefile.c ../xis_safefile.c ../xis_safefile.h
	$(CC) $(CFLAGS) -o $@ test_safefile.c ../xis_safefile.c

# xns_spike is not a unit test: it talks to a live X server to check
# the X-NAMESPACE management protocol (see xns_spike.c). Built on
# demand only, never run by `check`.
spike: xns_spike

xns_spike: xns_spike.c ../xis_namespace.c ../xis_namespace.h
	$(CC) $(CFLAGS) -o $@ xns_spike.c ../xis_namespace.c -lX11

clean:
	rm -f test_safefile xns_spike

.PHONY: check clean spike
