CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra
ifeq ($(shell uname -s),SunOS)
LDLIBS += -lsocket -lnsl -lsendfile
endif

.PHONY: all test clean

all: serve_games

serve_games: serve_games.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=gnu99 $(LDFLAGS) -o $@ $< $(LDLIBS)

test:
	$(MAKE) -C .. test

clean:
	rm -f serve_games
