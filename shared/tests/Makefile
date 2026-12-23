# Unit tests for the shared/ helpers. `make -C shared/tests check`;
# `make -C shared/tests check SAN=1` adds ASan/UBSan.
CC ?= gcc
CFLAGS ?= -O1 -g
CFLAGS += -Wall -Wextra -Wshadow -I..
ifneq ($(SAN),)
CFLAGS += -fsanitize=address,undefined -fno-omit-frame-pointer
endif

check: test_safefile test_namespace_conf
	./test_safefile
	./test_namespace_conf

test_safefile: test_safefile.c ../xis_safefile.c ../xis_safefile.h
	$(CC) $(CFLAGS) -o $@ test_safefile.c ../xis_safefile.c

test_namespace_conf: test_namespace_conf.c ../xis_namespace_conf.c ../xis_namespace_conf.h ../xis_namespace.h ../xis_safefile.c
	$(CC) $(CFLAGS) -o $@ test_namespace_conf.c ../xis_namespace_conf.c ../xis_safefile.c

# xns_spike is not a unit test: it talks to a live X server to check
# the X-NAMESPACE management protocol (see xns_spike.c). Built on
# demand only, never run by `check`.
spike: xns_spike

xns_spike: xns_spike.c ../xis_namespace.c ../xis_namespace.h
	$(CC) $(CFLAGS) -o $@ xns_spike.c ../xis_namespace.c -lX11

clean:
	rm -f test_safefile test_namespace_conf xns_spike

.PHONY: check clean spike
