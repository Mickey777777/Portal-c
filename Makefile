# Portal-c - first-person rift puzzle game (ELEC462 System Programming)

CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -Wall -Wextra -Wno-format-truncation -D_GNU_SOURCE -pthread -Icommon
LDLIBS  += -pthread -lm

CLIENT  := portal-c
OBJDIR  := build
COBJDIR := $(OBJDIR)/client

CLIENT_SRCS := $(wildcard client/*.c)
CLIENT_OBJS := $(CLIENT_SRCS:client/%.c=$(COBJDIR)/%.o)
DEPS        := $(CLIENT_OBJS:.o=.d)

# headless physics tests (no terminal needed)
TEST_BIN  := $(OBJDIR)/simtest
KEY_TEST  := $(OBJDIR)/keystest
PACE_TEST := $(OBJDIR)/pacetest
TEST_OBJS := $(OBJDIR)/simtest.o $(COBJDIR)/game.o $(COBJDIR)/level.o $(COBJDIR)/util.o \
             $(COBJDIR)/replay.o $(COBJDIR)/records.o $(COBJDIR)/coop.o $(COBJDIR)/look.o

.PHONY: all client clean run test input-e2e term-e2e e2e lines FORCE

all: client

client: $(CLIENT)
	@echo "built $(CLIENT)"

# rebuild everything when the compiler flags change
FLAGS_STAMP := $(OBJDIR)/.flags
$(FLAGS_STAMP): FORCE | $(OBJDIR)
	@echo '$(CC) $(CFLAGS) $(LDLIBS)' | cmp -s - $@ || echo '$(CC) $(CFLAGS) $(LDLIBS)' > $@

$(CLIENT): $(CLIENT_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(COBJDIR)/%.o: client/%.c $(FLAGS_STAMP) | $(COBJDIR)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(OBJDIR)/%.o: tests/%.c $(FLAGS_STAMP) | $(OBJDIR)
	$(CC) $(CFLAGS) -Iclient -MMD -MP -c -o $@ $<

$(OBJDIR) $(COBJDIR):
	mkdir -p $@

$(TEST_BIN): $(TEST_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(KEY_TEST): $(OBJDIR)/keystest.o $(COBJDIR)/keys.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(PACE_TEST): $(OBJDIR)/pacetest.o $(COBJDIR)/pace.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

test: $(TEST_BIN) $(KEY_TEST) $(PACE_TEST)
	./$(TEST_BIN) levels
	./$(KEY_TEST)
	./$(PACE_TEST)

# actual legacy, kitty and win32-input-mode key bytes through a pseudo terminal (needs python3)
input-e2e: $(CLIENT)
	python3 tests/input_e2e.py ./$(CLIENT)

# the same picture on terminals that repeat characters differently (needs python3)
term-e2e: $(CLIENT)
	python3 tests/term_e2e.py ./$(CLIENT)

# two real game processes play every co-op chamber over TCP (needs python3)
e2e: $(CLIENT)
	python3 tests/coop_e2e.py ./$(CLIENT)

run: $(CLIENT)
	./$(CLIENT)

# count non-blank, non-comment lines of C code
lines:
	@cat client/*.[ch] common/*.h | sed -e 's://.*$$::' | \
	  awk 'BEGIN{c=0} { if (c) { if ($$0 ~ /\*\//) { c=0 } ; next } \
	       if ($$0 ~ /^[ \t]*\/\*/) { if ($$0 !~ /\*\//) c=1; next } \
	       if ($$0 ~ /^[ \t]*\*/) next; if ($$0 ~ /^[ \t]*$$/) next; n++ } END { print n " lines of code (no comments/blank)" }'

clean:
	rm -rf $(OBJDIR) $(CLIENT)

-include $(DEPS) $(OBJDIR)/simtest.d $(OBJDIR)/keystest.d $(OBJDIR)/pacetest.d
