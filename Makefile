# VimSync Makefile
#
#   make            build the server, the launcher and the editor plugin(s)
#   make test       run the whole test suite with Neovim
#   make test-tcp   same, but fail instead of falling back if TCP is blocked
#   make test-vim   run the test suite with classic Vim (needs Vim with +lua)
#   make clean      delete the build folder

CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
CPPFLAGS += -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -Isrc
WARNINGS = -std=c11 -Wall -Wextra -Wpedantic
COMPILE = $(CC) $(CPPFLAGS) $(CFLAGS) $(WARNINGS)
BUILD ?= build

# --- Lua -----------------------------------------------------------------
# The plugin is a Lua module, so it is compiled against the editor's Lua.
# Neovim always uses LuaJIT (which reports itself as Lua 5.1).
NVIM_LUA_PKG ?= luajit

# Classic Vim can be built with different Lua versions, and a plugin built
# for the wrong one silently fails to load. So we ask the installed Vim
# which Lua it has ("5.4", "5.5", or "5.1" for LuaJIT). You can still pick
# one yourself, e.g.  make test-vim VIM_LUA_PKG=lua5.4
ifndef VIM_LUA_PKG
VIMS_LUA := $(shell vim -Nu NONE -i NONE -es '+lua io.write(_VERSION:sub(5))' '+qa!' </dev/null 2>/dev/null)
ifeq ($(VIMS_LUA),5.1)
VIM_LUA_PKG = luajit
else ifneq ($(VIMS_LUA),)
VIM_LUA_PKG = lua$(VIMS_LUA)
else
# No Vim with +lua installed: fall back to Lua 5.4.
VIM_LUA_PKG = lua5.4
endif
endif

# The Lua version ("5.1", "5.4", ...) is part of the plugin's folder name,
# so the launcher can load the right one at runtime.
VIM_LUA_VERSION = $(if $(findstring luajit,$(VIM_LUA_PKG)),5.1,$(shell $(PKG_CONFIG) --modversion $(VIM_LUA_PKG) 2>/dev/null | cut -d. -f1,2))
HAVE_VIM_LUA := $(shell $(PKG_CONFIG) --exists $(VIM_LUA_PKG) 2>/dev/null && echo yes)

NVIM_LUA_CFLAGS = $$($(PKG_CONFIG) --cflags $(NVIM_LUA_PKG))
NVIM_LUA_LIBS = $$($(PKG_CONFIG) --libs $(NVIM_LUA_PKG))
VIM_LUA_CFLAGS = -DVIMSYNC_CLASSIC $$($(PKG_CONFIG) --cflags $(VIM_LUA_PKG))
VIM_LUA_LIBS = $$($(PKG_CONFIG) --libs $(VIM_LUA_PKG))

# --- Source files ----------------------------------------------------------
SHARED_SRC = src/protocol.c src/network.c
SERVER_SRC = src/server.c src/document.c $(SHARED_SRC)
PLUGIN_SRC = src/plugin.c src/editor.c $(SHARED_SRC)
HEADERS = src/protocol.h src/network.h src/document.h src/server.h src/editor.h

# --- What gets built -------------------------------------------------------
NVIM_PLUGIN = $(BUILD)/nvim/5.1/vimsync.so
VIM_PLUGIN = $(BUILD)/vim/$(VIM_LUA_VERSION)/vimsync.so

# The test versions of the plugin replace connect_to_server() and
# finish_connecting() with tests/connected.c (the linker's --wrap option),
# so the tests still work on machines that block loopback TCP.
TEST_WRAP = -Wl,--wrap=connect_to_server,--wrap=finish_connecting

.PHONY: all server client nvim vim test test-tcp test-vim clean

all: server nvim $(if $(HAVE_VIM_LUA),vim)
server: $(BUILD)/vimsync-server
client: $(BUILD)/vimsync
nvim: client $(NVIM_PLUGIN)
vim: client $(VIM_PLUGIN)

$(BUILD)/vimsync-server: src/server_main.c $(SERVER_SRC) $(HEADERS)
	@mkdir -p $(@D)
	$(COMPILE) $(LDFLAGS) -o $@ src/server_main.c $(SERVER_SRC) $(LDLIBS)

$(BUILD)/vimsync: src/launcher.c $(SHARED_SRC) $(HEADERS)
	@mkdir -p $(@D)
	$(COMPILE) $(LDFLAGS) -o $@ src/launcher.c $(SHARED_SRC) $(LDLIBS)

$(NVIM_PLUGIN): $(PLUGIN_SRC) $(HEADERS)
	@mkdir -p $(@D)
	$(COMPILE) -fPIC -shared $(NVIM_LUA_CFLAGS) $(LDFLAGS) -o $@ $(PLUGIN_SRC) $(NVIM_LUA_LIBS) $(LDLIBS)

$(VIM_PLUGIN): $(PLUGIN_SRC) $(HEADERS)
	@mkdir -p $(@D)
	$(COMPILE) -fPIC -shared $(VIM_LUA_CFLAGS) $(LDFLAGS) -o $@ $(PLUGIN_SRC) $(VIM_LUA_LIBS) $(LDLIBS)

# --- Tests -----------------------------------------------------------------
$(BUILD)/test-suite: tests/test.c $(SERVER_SRC) $(HEADERS)
	@mkdir -p $(@D)
	$(COMPILE) $(LDFLAGS) -o $@ tests/test.c $(SERVER_SRC) -lutil $(LDLIBS)

$(BUILD)/test-nvim.so: $(PLUGIN_SRC) tests/connected.c $(HEADERS)
	@mkdir -p $(@D)
	$(COMPILE) -fPIC -shared $(NVIM_LUA_CFLAGS) $(LDFLAGS) $(TEST_WRAP) -o $@ $(PLUGIN_SRC) tests/connected.c $(NVIM_LUA_LIBS) $(LDLIBS)

$(BUILD)/test-vim-$(VIM_LUA_VERSION).so: $(PLUGIN_SRC) tests/connected.c $(HEADERS)
	@mkdir -p $(@D)
	$(COMPILE) -fPIC -shared $(VIM_LUA_CFLAGS) $(LDFLAGS) $(TEST_WRAP) -o $@ $(PLUGIN_SRC) tests/connected.c $(VIM_LUA_LIBS) $(LDLIBS)

# Arguments: server, plugin, test plugin, editor, and "tcp" (TCP only) or
# "auto" (fall back to Unix socket pairs if TCP is blocked).
test test-tcp: server nvim $(BUILD)/test-suite $(BUILD)/test-nvim.so
	$(BUILD)/test-suite $(BUILD)/vimsync-server $(NVIM_PLUGIN) $(BUILD)/test-nvim.so nvim $(if $(filter test-tcp,$@),tcp,auto)

test-vim: server vim $(BUILD)/test-suite $(BUILD)/test-vim-$(VIM_LUA_VERSION).so
	@command -v vim >/dev/null || { echo "test-vim requires classic Vim with +lua and +timers" >&2; exit 1; }
	$(BUILD)/test-suite $(BUILD)/vimsync-server $(VIM_PLUGIN) $(BUILD)/test-vim-$(VIM_LUA_VERSION).so vim auto

clean:
	$(RM) -r $(BUILD)
