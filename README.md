# VimSync

VimSync is a networking course project inspired by editing a Google Doc with a classmate. Two people can open the same server file in Vim or Neovim, type in their own terminals, and see each other's changes while still in Insert mode. The server, editor plugin, launcher, and tests are written in C11.

## Run a two-person demo

Build on Linux with a C compiler, GNU Make, pkg-config, Neovim, and LuaJIT development headers. On Debian-family systems the relevant packages are `build-essential`, `pkg-config`, `neovim`, and `libluajit-5.1-dev`. Use a UTF-8 editor encoding. The build also produces a classic Vim module when the corresponding Lua headers are available.

In the project directory, run the following in the server terminal. It creates a fresh demo file and prints a client command containing its absolute path.

```sh
make
share_dir=$(mktemp -d /tmp/vimsync-demo.XXXXXX)
printf 'Meeting notes\nAction items\n' > "$share_dir/notes.txt"
printf './build/vimsync 127.0.0.1:%s/notes.txt\n' "$share_dir"
./build/vimsync-server "$share_dir"
```

1. Run the printed command in two other terminals from the project directory. Each editor opens the server file in a dedicated tab.
2. In the first editor, press `A` on the first line and type a few words. Stay in Insert mode and watch the second editor update.
3. In the second editor, move to the last line and press `dd`. The line disappears in the first editor and on disk. Run `:VimSyncStatus` to see the revision.
4. Use `:wq` to save and close the shared tab. Use `:qa` to exit the editor and Ctrl-C in the server terminal to stop the server.

For two computers on a trusted LAN, bind to the server computer's LAN address and use the **server's absolute path** on both clients. Build the client on each participant's machine. Only the server machine needs the document. For example, given an existing file at `/home/user/course-share/notes.txt`, run these on the respective machines.

```sh
# On the server at 192.168.1.123
./build/vimsync-server -b 192.168.1.123 /home/user/course-share

# On each participant's machine
./build/vimsync 192.168.1.123:/home/user/course-share/notes.txt
```

The default is loopback on TCP port 4545. For a different port, start the server with `-p 5050` and use an address such as `192.168.1.123:5050:/home/user/course-share/notes.txt`. IPv6 literals use brackets, for example `[::1]:/home/user/course-share/notes.txt`. Quote a shell argument containing spaces. The class protocol uses plaintext and grants connected participants access to eligible files under the shared directory. Choose a directory containing just the files for the group.

## Editor commands and classic Vim

| Command | Effect |
| --- | --- |
| `./build/vimsync` | Start Neovim with the plugin loaded. |
| `:VimSync 127.0.0.1:/absolute/path` | Join a server document from inside the editor. |
| `:VimSyncStatus` | Show the endpoint, last known server revision, save status, and latest local recovery path if one exists. |
| `:w` | Send the latest buffer immediately and wait for the server's acknowledgement. |
| `:VimSyncDisconnect` | Flush pending edits and detach. The buffer stays open for inspection or export. |

For **Vim 9** with `+lua` and `+timers`, the plugin must be compiled against the same Lua version that Vim embeds. The Makefile asks the installed Vim which version that is (the same thing `:lua print(_VERSION)` shows), so you only need that version's development headers. To choose by hand, pass its pkg-config package, for example `VIM_LUA_PKG=lua5.4`, `lua5.5` or `luajit`. Without a Vim to ask, the Makefile uses `lua5.4`. Debian's `vim-nox` is one Vim distribution with Lua support. [Vim's Lua interface](https://vimhelp.org/if_lua.txt.html) · [Debian vim-nox package](https://packages.debian.org/trixie/vim-nox)

```sh
make server vim
./build/vimsync --vim 192.168.1.123:/home/user/course-share/notes.txt
```

You can also load the compiled module in an existing editor and then use `:VimSync`. For Neovim, replace the example path below with your actual build path. For classic Vim, select the matching file under `build/vim/`.

```vim
:lua assert(package.loadlib('/absolute/path/to/VimSync/build/nvim/5.1/vimsync.so', 'luaopen_vimsync'))()
```

## What happens when edits overlap?

The last complete edit processed by the server wins for the **whole document**. Suppose Alice and Ben both start at revision 7. Alice's update arrives first and becomes revision 8. Ben's update still refers to revision 7. The server saves a conflict copy of revision 8, commits Ben's text as revision 9, and distributes revision 9 to both editors. Even edits on different lines can replace one another under this policy.

There are two places to recover work.

- **On the server**, `.vimsync-history/notes.txt/previous` beside `notes.txt` contains the immediately preceding contents. Each stale edit that displaces different text also creates a separate `conflict-*` file there. These conflict copies survive later saves and server restarts. To review one, copy it to a new filename and compare it to the live file.
- **In the editor**, VimSync writes a private `vimsync-draft-*` file before a remote update displaces outstanding local text. It also tries to save outstanding text when a connection fails. The editor prints the path, and `:VimSyncStatus` retains the latest one. Drafts use `$TMPDIR` or `/tmp`. A disconnected buffer stays open and can be exported with `:write! /path/to/my-draft.txt`.

The server checks the current file against its in-memory copy before accepting an edit. If another program changed it, the server ends that document's sessions so everyone can review their drafts and rejoin the disk version. Use one server as the writer for active shared files. Filesystem replacement preserves the basic permission bits.

## How the synchronization works

1. **The native plugin samples the shared buffer every 75 ms** when the editor event loop can run. Each time it reads the whole buffer, compares it with the text it saw last time, and submits at most one outstanding snapshot. Typing during a pending save stays in the buffer. An acknowledgement for earlier text lets the client send the newer edit. [Client implementation](src/plugin.c)
2. **The server uses a nonblocking `poll()` loop** for up to 32 connected clients. Each open document has its own current bytes, revision, and subscribers. The server commits an update to disk before acknowledging the author and sending the new state to the other subscribers. Identical submissions receive an acknowledgement at the same revision. A fresh session starts at revision 1 when the first participant opens the file after everyone has left. [Server](src/server.c) · [Persistence and recovery](src/document.c)
3. **The plugin applies received text directly to its numbered buffer**, including when that buffer is in a background tab. It also remembers that text as the last one it saw, so an incoming update does not bounce back to the server. [Editor integration](src/editor.c)

Each message begins with a 12-byte header. The first four bytes are `V`, `S`, protocol version 1, and the message type. Two unsigned 32-bit values follow in network byte order, first the text length, then the revision. The receiver collects bytes until the whole message has arrived. [Protocol](src/protocol.c)

| Type | Direction | Payload and revision |
| --- | --- | --- |
| `OPEN` (1) | Client → server | Absolute server path, revision 0 |
| `EDIT` (2) | Client → server | Full text and the base revision the client edited |
| `STATE` (3) | Server → client | Initial or peer snapshot and its committed revision |
| `SAVED` (4) | Server → author | Acknowledged snapshot and its committed revision |
| `FAILURE` (5) | Server → client | Explanation, followed by disconnection |

The project supports existing UTF-8 text files up to 256 KiB, consistent LF or CRLF endings, and files with or without a final newline. Each editor joins one document at a time. The server serves regular files in its selected directory and refuses symlinks, hard-linked files, parent-directory traversal, and its own recovery files.

## Verification

```sh
make test
make test-tcp
make test-vim
```

`make test` launches real Neovim processes in pseudo-terminals, types into them, and checks peer buffers and server files. It also tests split and combined frames, simultaneous writers with the same base revision, recovery copies, a late join, separate documents, restart persistence, the 256 KiB limit, delayed acknowledgements, and disconnection with pending text.

The suite uses the production TCP listener and launcher where local binding is permitted. In a network-restricted environment, it reports its fallback and connects the same server and plugin logic through Unix stream pairs. `make test-tcp` requires real loopback TCP. `make test-vim` runs the suite with classic Vim and its matching module.

The development run passed with two Neovim 0.12.7 processes over real loopback TCP and over Unix stream pairs, using both GCC and Clang builds. The same scenarios passed with AddressSanitizer and UndefinedBehaviorSanitizer enabled. The suite also passed with two Vim 9.2 processes (Lua 5.5) over loopback TCP and over Unix stream pairs.

## Reading the code

Every file starts with a comment that says what it does. A good reading order:

| File | What it does |
| --- | --- |
| [`src/protocol.h`](src/protocol.h) / [`.c`](src/protocol.c) | The message format, the byte queue that collects partial messages, and the UTF-8 check. Start here. |
| [`src/network.h`](src/network.h) / [`.c`](src/network.c) | Parsing `IP:port:/path`, non-blocking TCP sockets, and small helpers like `write_all()`. |
| [`src/document.h`](src/document.h) / [`.c`](src/document.c) | Opening a shared file safely and saving edits with history, conflict copies, and atomic `rename()`. |
| [`src/server.h`](src/server.h) / [`.c`](src/server.c) | The `poll()` loop: accepts clients, handles OPEN and EDIT, and sends STATE, SAVED, or FAILURE. |
| [`src/server_main.c`](src/server_main.c) | `vimsync-server`: options, locking the folder, and the main loop. |
| [`src/plugin.c`](src/plugin.c) | The editor side: the 75 ms timer, sending edits, applying updates, and saving drafts. Read the "three texts" example at the top first. |
| [`src/editor.h`](src/editor.h) / [`.c`](src/editor.c) | Small wrappers that call Vim functions, such as `getbufline()` and `setbufline()`. `call_vim()` works like `printf()`, so only the first section uses the Lua stack. |
| [`src/launcher.c`](src/launcher.c) | `vimsync`: starts Neovim or Vim with the plugin loaded. |
| [`tests/test.c`](tests/test.c) | The test suite. [`tests/connected.c`](tests/connected.c) lets it run without TCP. |

## Implementation references

- Vim's Lua interface exposes editor functions and timer callbacks. Neovim documents native shared-library loading and its bridge to the same buffer functions. VimSync registers C functions through this interface. [Vim Lua interface](https://vimhelp.org/if_lua.txt.html#lua-funcref) · [Neovim Lua engine](https://neovim.io/doc/user/lua/) · [Lua C API](https://www.lua.org/manual/5.1/manual.html#3)
- The editor timer runs when the input loop is available. This supports live updates in Insert and Normal mode while letting a busy editor coalesce changes. [Vim timer documentation](https://vimhelp.org/builtin.txt.html#timer_start%28%29)
- TCP preserves byte order and leaves application message boundaries to the application. This motivates the length prefix and partial-read/write handling in `src/protocol.c`. [RFC 9293, section 3.7](https://www.rfc-editor.org/rfc/rfc9293.html#section-3.7)
- The storage code stages a file in the same directory, flushes it, renames it over the target, and flushes the directory. These steps provide atomic replacement and persist the directory entry. [Linux rename manual](https://man7.org/linux/man-pages/man2/rename.2.html) · [Linux fsync manual](https://man7.org/linux/man-pages/man2/fsync.2.html)
