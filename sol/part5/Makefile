CC = gcc
CFLAGS = -g -Wall
LDFLAGS = -pthread

TARGETS = cowchat cowchat-poll
OBJS = cowchat.o cowchat-poll.o

PHONY += all
all: $(TARGETS)

$(TARGETS):
$(OBJS):

PHONY += clean
clean:
	rm -rf $(TARGETS) a.out *.o

.PHONY: $(PHONY)
