CC = gcc
CFLAGS = -g -Wall
LDFLAGS = -g -pthread

TARGETS = netchat
OBJS = netchat.o

$(TARGETS):
$(OBJS):

PHONY += clean
clean:
	rm -rf $(TARGETS) a.out *.o netchat-* server_table
	rm -f /dev/shm/sem.server_table.sem

.PHONY: $(PHONY)
