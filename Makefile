# Portal-c - first-person rift puzzle game (ELEC462 System Programming)
#
#   make            both programs
#   make client     portal-c        the game; runs on each player's own machine
#   make server     portal-server   where two players find each other for co-op

WINCC   ?= x86_64-w64-mingw32-gcc
CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -Wall -Wextra -Wno-format-truncation -D_GNU_SOURCE -pthread -Icommon
LDLIBS  += -pthread -lm

CLIENT  := portal-c
SERVER  := portal-server
OBJDIR  := build
COBJDIR := $(OBJDIR)/client
SOBJDIR := $(OBJDIR)/server

CLIENT_SRCS := $(wildcard client/*.c)
SERVER_SRCS := $(wildcard server/*.c)
CLIENT_OBJS := $(CLIENT_SRCS:client/%.c=$(COBJDIR)/%.o)
SERVER_OBJS := $(SERVER_SRCS:server/%.c=$(SOBJDIR)/%.o)
DEPS        := $(CLIENT_OBJS:.o=.d) $(SERVER_OBJS:.o=.d)

# headless physics tests (no terminal needed)
TEST_BIN  := $(OBJDIR)/simtest
KEY_TEST  := $(OBJDIR)/keystest
PACE_TEST := $(OBJDIR)/pacetest
PAD_TEST  := $(OBJDIR)/padtest
TEST_OBJS := $(OBJDIR)/simtest.o $(COBJDIR)/game.o $(COBJDIR)/level.o $(COBJDIR)/util.o \
             $(COBJDIR)/replay.o $(COBJDIR)/records.o $(COBJDIR)/coop.o $(COBJDIR)/look.o

.PHONY: all client wsl-pad server clean run test server-test input-e2e pad-e2e term-e2e e2e lines FORCE

all: client server

client: $(CLIENT)
	@echo "built $(CLIENT)"

# The ordinary Linux build needs only a native C compiler.
# On WSL, include the helper in a regular client build when MinGW is installed.
ifneq ($(WSL_DISTRO_NAME),)
ifneq ($(shell command -v $(firstword $(WINCC)) 2>/dev/null),)
client: portal-pad.exe
endif
endif

wsl-pad: $(CLIENT) portal-pad.exe

portal-pad.exe: windows/pad.c
	$(WINCC) -std=c11 -O2 -Wall -Wextra -o $@ $< -lxinput9_1_0

server: $(SERVER)
	@echo "built $(SERVER)"

# rebuild everything when the compiler flags change
FLAGS_STAMP := $(OBJDIR)/.flags
$(FLAGS_STAMP): FORCE | $(OBJDIR)
	@echo '$(CC) $(CFLAGS) $(LDLIBS)' | cmp -s - $@ || echo '$(CC) $(CFLAGS) $(LDLIBS)' > $@

$(CLIENT): $(CLIENT_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(SERVER): $(SERVER_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(COBJDIR)/%.o: client/%.c $(FLAGS_STAMP) | $(COBJDIR)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(SOBJDIR)/%.o: server/%.c $(FLAGS_STAMP) | $(SOBJDIR)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(OBJDIR)/%.o: tests/%.c $(FLAGS_STAMP) | $(OBJDIR)
	$(CC) $(CFLAGS) -Iclient -MMD -MP -c -o $@ $<

$(OBJDIR) $(COBJDIR) $(SOBJDIR):
	mkdir -p $@

$(TEST_BIN): $(TEST_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(KEY_TEST): $(OBJDIR)/keystest.o $(COBJDIR)/keys.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(PACE_TEST): $(OBJDIR)/pacetest.o $(COBJDIR)/pace.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(PAD_TEST): $(OBJDIR)/padtest.o $(COBJDIR)/pad.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

test: $(TEST_BIN) $(KEY_TEST) $(PACE_TEST) $(PAD_TEST)
	./$(TEST_BIN) levels
	./$(KEY_TEST)
	./$(PACE_TEST)
	./$(PAD_TEST)

# the server alone: rooms, pairing and carrying bytes, with plain sockets as the players (needs python3)
server-test: $(SERVER)
	python3 tests/server_test.py ./$(SERVER)

# actual legacy, kitty and win32-input-mode key bytes through a pseudo terminal (needs python3)
input-e2e: $(CLIENT)
	python3 tests/input_e2e.py ./$(CLIENT)

# the reports of a gamepad through the real game, a named pipe standing in for the device (needs python3)
pad-e2e: $(CLIENT)
	python3 tests/pad_e2e.py ./$(CLIENT)

# the same picture on terminals that repeat characters differently (needs python3)
term-e2e: $(CLIENT)
	python3 tests/term_e2e.py ./$(CLIENT)

# two real game processes play every co-op chamber through a real server (needs python3)
e2e: $(CLIENT) $(SERVER)
	python3 tests/coop_e2e.py ./$(CLIENT) ./$(SERVER)

run: $(CLIENT)
	./$(CLIENT)

# count non-blank, non-comment lines of C code
lines:
	@cat client/*.[ch] server/*.[ch] common/*.h 2>/dev/null | sed -e 's://.*$$::' | \
	  awk 'BEGIN{c=0} { if (c) { if ($$0 ~ /\*\//) { c=0 } ; next } \
	       if ($$0 ~ /^[ \t]*\/\*/) { if ($$0 !~ /\*\//) c=1; next } \
	       if ($$0 ~ /^[ \t]*\*/) next; if ($$0 ~ /^[ \t]*$$/) next; n++ } END { print n " lines of code (no comments/blank)" }'

clean:
	rm -rf $(OBJDIR) $(CLIENT) $(SERVER) portal-pad.exe

-include $(DEPS) $(OBJDIR)/simtest.d $(OBJDIR)/keystest.d $(OBJDIR)/pacetest.d $(OBJDIR)/padtest.d
