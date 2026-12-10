# VimSync Makefile
#
#   make            build the server, the launcher and the Vim plugin
#   make test       build everything and run the test suite in Vim
#   make clean      delete the build folder
#
# "make test-vim" and "make test-tcp" still work; they are the same as
# "make test". The tests use real TCP connections on 127.0.0.1.

CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
CPPFLAGS += -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -Isrc
WARNINGS = -std=c11 -Wall -Wextra -Wpedantic
COMPILE = $(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS)
BUILD ?= build

# --- Lua -----------------------------------------------------------------
# The plugin is a Lua module, so it is compiled against Vim's Lua.
# Vim can be built with different Lua versions, and a plugin built for the
# wrong one silently fails to load. So we ask the installed Vim which Lua
# it has ("5.4", "5.5", or "5.1" for LuaJIT). You can still pick one
# yourself, e.g.  make VIM_LUA_PKG=lua5.4
ifndef VIM_LUA_PKG
VIMS_LUA := $(shell vim -Nu NONE -i NONE -es '+lua io.write(_VERSION:sub(5))' '+qa!' </dev/null 2>/dev/null)
ifeq ($(VIMS_LUA),5.1)
VIM_LUA_PKG = luajit
else ifneq ($(VIMS_LUA),)
VIM_LUA_PKG = lua$(VIMS_LUA)
endif
endif

# The Lua version ("5.1", "5.4", ...) is part of the plugin's folder name,
# so the launcher can load the right one at runtime.
VIM_LUA_VERSION = $(if $(findstring luajit,$(VIM_LUA_PKG)),5.1,$(shell $(PKG_CONFIG) --modversion $(VIM_LUA_PKG) 2>/dev/null | cut -d. -f1,2))
LUA_CFLAGS = $$($(PKG_CONFIG) --cflags $(VIM_LUA_PKG))
LUA_LIBS = $$($(PKG_CONFIG) --libs $(VIM_LUA_PKG))

# --- Source files ----------------------------------------------------------
SHARED_SRC = src/protocol.c src/network.c
SERVER_SRC = src/server.c src/document.c $(SHARED_SRC)
PLUGIN_SRC = src/plugin.c src/editor.c $(SHARED_SRC)
HEADERS = src/protocol.h src/network.h src/document.h src/server.h src/editor.h

# --- What gets built -------------------------------------------------------
PLUGIN = $(BUILD)/vim/$(VIM_LUA_VERSION)/vimsync.so

.PHONY: all server client plugin check-lua test test-tcp test-vim clean

all: server client plugin
server: $(BUILD)/vimsync-server
client: $(BUILD)/vimsync
plugin: $(PLUGIN)

# Stop with a clear message instead of a confusing compiler error when
# Vim has no Lua, or the Lua development files are missing.
check-lua:
	@test -n "$(VIM_LUA_PKG)" || { echo "VimSync needs Vim with +lua and +timers (check: vim --version | grep lua). On Ubuntu/Debian, install vim-nox or vim-gtk3." >&2; exit 1; }
	@$(PKG_CONFIG) --exists $(VIM_LUA_PKG) || { echo "Your Vim uses $(VIM_LUA_PKG), but pkg-config can't find it. Install its development files (on Ubuntu/Debian: lib$(VIM_LUA_PKG)-dev, or libluajit-5.1-dev for LuaJIT)." >&2; exit 1; }

$(BUILD)/vimsync-server: src/server_main.c $(SERVER_SRC) $(HEADERS)
	@mkdir -p $(@D)
	$(COMPILE) $(LDFLAGS) -o $@ src/server_main.c $(SERVER_SRC) $(LDLIBS)

$(BUILD)/vimsync: src/launcher.c $(SHARED_SRC) $(HEADERS)
	@mkdir -p $(@D)
	$(COMPILE) $(LDFLAGS) -o $@ src/launcher.c $(SHARED_SRC) $(LDLIBS)

# "| check-lua" runs the check first, without forcing a rebuild every time.
$(PLUGIN): $(PLUGIN_SRC) $(HEADERS) | check-lua
	@mkdir -p $(@D)
	$(COMPILE) -fPIC -shared $(LUA_CFLAGS) $(LDFLAGS) -o $@ $(PLUGIN_SRC) $(LUA_LIBS) $(LDLIBS)

# --- Tests -----------------------------------------------------------------
$(BUILD)/test-suite: tests/test.c $(SHARED_SRC) src/protocol.h src/network.h
	@mkdir -p $(@D)
	$(COMPILE) $(LDFLAGS) -o $@ tests/test.c $(SHARED_SRC) -lutil $(LDLIBS)

# The test suite finds the launcher and the plugin next to the server.
test test-tcp test-vim: all $(BUILD)/test-suite
	$(BUILD)/test-suite $(BUILD)/vimsync-server

clean:
	$(RM) -r $(BUILD)
