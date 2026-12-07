CC      ?= cc
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra

all: musicctl

musicctl: musicctl.o music_control.o
	$(CC) $(CFLAGS) -o $@ $^

%.o: %.c music_control.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f *.o musicctl

.PHONY: all clean