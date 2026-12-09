CFLAGS ?= -O2 -Wall -Wextra
PREFIX ?= $(HOME)/.local
kshare: kshare.c
	$(CC) $(CFLAGS) -o $@ $< -lpthread
install: kshare
	install -Dm755 kshare $(PREFIX)/bin/kshare
clean:
	rm -f kshare
