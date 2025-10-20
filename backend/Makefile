CC := gcc
CFLAGS := -Wall -Wextra -Wpedantic -std=c11 -O2 -pthread
LDFLAGS := -pthread

.PHONY: all clean

all: server

server: server.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f server
