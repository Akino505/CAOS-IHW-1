CC     = gcc
CFLAGS = -std=gnu11 -Wall -Wextra -O2 -D_GNU_SOURCE
BINS   = server dispatcher sensor pump observer

all: $(BINS)
%: %.c common.c common.h
	$(CC) $(CFLAGS) -o $@ $< common.c -lm
clean:
	rm -f $(BINS)
	rm -rf logs
