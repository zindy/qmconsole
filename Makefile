# qmconsole — `qm vncproxy` + KMS/DRM console viewer (no SDL, no libdrm)
#
#   make            build ./qmconsole, fully static
#   make debug      build with -O0 -g -fsanitize=address,undefined (dynamic)
#   make test       build, run the input unit test and the session test
#   make run VMID=101
#   make install    install to $(PREFIX)/bin (default /usr/local/bin)
#
# Requires: g++ (C++17), static libc and libstdc++ (libc6-dev and
# libstdc++-*-dev ship the .a files on Debian/Ubuntu), linux-libc-dev headers.
# Nothing else: the result has no runtime dependencies.

CXX      ?= g++

PREFIX   ?= /usr/local
BINDIR   ?= $(PREFIX)/bin

CXXSTD   ?= -std=c++17
WARNINGS := -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion
OPT      ?= -O2 -flto
CXXFLAGS ?= $(CXXSTD) $(OPT) $(WARNINGS) -Isrc
LDFLAGS  ?= $(OPT) -static
LDLIBS   := -lpthread

SRC_DIR  := src
OBJ_DIR  := build
BIN      := qmconsole

SRCS := $(SRC_DIR)/main.cpp $(SRC_DIR)/rfb_transport.cpp $(SRC_DIR)/display_drm.cpp \
        $(SRC_DIR)/input_evdev.cpp $(SRC_DIR)/vnc_auth.cpp $(SRC_DIR)/pointer_router.cpp
OBJS := $(patsubst $(SRC_DIR)/%.cpp,$(OBJ_DIR)/%.o,$(SRCS))
DEPS := $(OBJS:.o=.d)

.PHONY: all clean install uninstall run debug check test help

all: $(BIN)

$(BIN): $(OBJS)
	@echo "  LD      $@"
	$(CXX) $(LDFLAGS) $(OBJS) -o $@ $(LDLIBS)

$(OBJ_DIR)/%.o: $(SRC_DIR)/%.cpp | $(OBJ_DIR)
	@echo "  CXX     $<"
	$(CXX) $(CXXFLAGS) -MMD -MP -c $< -o $@

$(OBJ_DIR):
	@mkdir -p $(OBJ_DIR)

debug: CXXFLAGS := $(CXXSTD) -O0 -g3 $(WARNINGS) -Isrc -fsanitize=address,undefined -fno-omit-frame-pointer
debug: LDFLAGS := -O0 -g3 -fsanitize=address,undefined -fno-omit-frame-pointer
debug: clean $(BIN)
	@echo "debug build ready"

run: $(BIN)
	@test -n "$(VMID)" || { echo "usage: make run VMID=<vmid>"; exit 2; }
	./$(BIN) $(VMID) $(ARGS)

# Input translation (keymap, escape chord, wheel bits) against synthetic kernel
# events, then the end-to-end session test against the stub proxy.
tests/test_input: tests/test_input.cpp $(SRC_DIR)/input_evdev.cpp $(SRC_DIR)/input_evdev.hpp
	$(CXX) $(CXXSTD) -O1 $(WARNINGS) -Isrc tests/test_input.cpp $(SRC_DIR)/input_evdev.cpp -o $@

tests/test_vnc_auth: tests/test_vnc_auth.cpp $(SRC_DIR)/vnc_auth.cpp $(SRC_DIR)/vnc_auth.hpp
	$(CXX) $(CXXSTD) -O1 $(WARNINGS) -Isrc tests/test_vnc_auth.cpp $(SRC_DIR)/vnc_auth.cpp -o $@

tests/test_display: tests/test_display.cpp $(SRC_DIR)/display_drm.cpp $(SRC_DIR)/display_drm.hpp
	$(CXX) $(CXXSTD) -O1 $(WARNINGS) -Isrc tests/test_display.cpp $(SRC_DIR)/display_drm.cpp -o $@

tests/test_pointer: tests/test_pointer.cpp $(SRC_DIR)/pointer_router.cpp $(SRC_DIR)/pointer_router.hpp $(SRC_DIR)/display_drm.cpp
	$(CXX) $(CXXSTD) -O1 $(WARNINGS) -Isrc tests/test_pointer.cpp $(SRC_DIR)/pointer_router.cpp $(SRC_DIR)/display_drm.cpp -o $@

test: $(BIN) tests/test_input tests/test_vnc_auth tests/test_display tests/test_pointer
	./tests/test_input
	./tests/test_vnc_auth
	./tests/test_display
	./tests/test_pointer
	bash tests/run_session_test.sh

# Compile-only check: catches syntax/API errors without needing a Proxmox host.
check: $(OBJS)
	@echo "all translation units compiled cleanly"

install: $(BIN)
	install -d $(DESTDIR)$(BINDIR)
	install -m 0755 $(BIN) $(DESTDIR)$(BINDIR)/qmconsole

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/qmconsole

clean:
	rm -rf $(OBJ_DIR) $(BIN) tests/test_input tests/test_vnc_auth tests/test_display tests/test_pointer

help:
	@echo "targets: all, debug, run VMID=<vmid>, check, install, uninstall, clean"

-include $(DEPS)
