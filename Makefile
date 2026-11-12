# Portal-c - first-person rift puzzle game (ELEC462 System Programming)

CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -Wall -Wextra -Wno-format-truncation -D_GNU_SOURCE -pthread
LDLIBS  += -pthread -lm

TARGET  := portal-c
SRCDIR  := src
OBJDIR  := build
SRCS    := $(wildcard $(SRCDIR)/*.c)
OBJS    := $(SRCS:$(SRCDIR)/%.c=$(OBJDIR)/%.o)
DEPS    := $(OBJS:.o=.d)

# headless physics tests (no terminal needed)
TEST_BIN  := $(OBJDIR)/simtest
KEY_TEST  := $(OBJDIR)/keystest
PACE_TEST := $(OBJDIR)/pacetest
TEST_OBJS := $(OBJDIR)/simtest.o $(OBJDIR)/game.o $(OBJDIR)/level.o $(OBJDIR)/util.o \
             $(OBJDIR)/replay.o $(OBJDIR)/records.o $(OBJDIR)/coop.o $(OBJDIR)/look.o

.PHONY: all clean run test input-e2e term-e2e e2e lines FORCE

all: $(TARGET)
	@echo "built $(TARGET)"

# rebuild everything when the compiler flags change
FLAGS_STAMP := $(OBJDIR)/.flags
$(FLAGS_STAMP): FORCE | $(OBJDIR)
	@echo '$(CC) $(CFLAGS) $(LDLIBS)' | cmp -s - $@ || echo '$(CC) $(CFLAGS) $(LDLIBS)' > $@

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(OBJDIR)/%.o: $(SRCDIR)/%.c $(FLAGS_STAMP) | $(OBJDIR)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(OBJDIR)/simtest.o: tests/simtest.c $(FLAGS_STAMP) | $(OBJDIR)
	$(CC) $(CFLAGS) -I$(SRCDIR) -MMD -MP -c -o $@ $<

$(OBJDIR)/keystest.o: tests/keystest.c $(FLAGS_STAMP) | $(OBJDIR)
	$(CC) $(CFLAGS) -I$(SRCDIR) -MMD -MP -c -o $@ $<

$(OBJDIR)/pacetest.o: tests/pacetest.c $(FLAGS_STAMP) | $(OBJDIR)
	$(CC) $(CFLAGS) -I$(SRCDIR) -MMD -MP -c -o $@ $<

$(OBJDIR):
	mkdir -p $(OBJDIR)

$(TEST_BIN): $(TEST_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(KEY_TEST): $(OBJDIR)/keystest.o $(OBJDIR)/keys.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

$(PACE_TEST): $(OBJDIR)/pacetest.o $(OBJDIR)/pace.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

test: $(TEST_BIN) $(KEY_TEST) $(PACE_TEST)
	./$(TEST_BIN) levels
	./$(KEY_TEST)
	./$(PACE_TEST)

# actual legacy, kitty and win32-input-mode key bytes through a pseudo terminal (needs python3)
input-e2e: $(TARGET)
	python3 tests/input_e2e.py ./$(TARGET)

# the same picture on terminals that repeat characters differently (needs python3)
term-e2e: $(TARGET)
	python3 tests/term_e2e.py ./$(TARGET)

# two real game processes play every co-op chamber over TCP (needs python3)
e2e: $(TARGET)
	python3 tests/coop_e2e.py ./$(TARGET)

run: $(TARGET)
	./$(TARGET)

# count non-blank, non-comment lines of C code
lines:
	@cat $(SRCDIR)/*.c $(SRCDIR)/*.h | sed -e 's://.*$$::' | \
	  awk 'BEGIN{c=0} { if (c) { if ($$0 ~ /\*\//) { c=0 } ; next } \
	       if ($$0 ~ /^[ \t]*\/\*/) { if ($$0 !~ /\*\//) c=1; next } \
	       if ($$0 ~ /^[ \t]*\*/) next; if ($$0 ~ /^[ \t]*$$/) next; n++ } END { print n " lines of code (no comments/blank)" }'

clean:
	rm -rf $(OBJDIR) $(TARGET)

-include $(DEPS) $(OBJDIR)/simtest.d $(OBJDIR)/keystest.d $(OBJDIR)/pacetest.d
