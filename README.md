# VimSync

VimSync is a networking course project inspired by editing a Google Doc with a classmate. Two people can open the same server file in Vim or Neovim, type in their own terminals, and see each other's changes while still in Insert mode. Edits to different lines merge, so both people can type at the same time. The server, editor plugin, launcher, and tests are written in C11.

## Run a two-person demo

Build on Linux with a C compiler, GNU Make, pkg-config, and either editor:

- **Vim 9 with `+lua` and `+timers`.** Check both features with `vim --version`; not every Vim package includes Lua (on Debian and Ubuntu, `vim-nox` does). In Vim, run `:lua print(jit and jit.version or _VERSION)` and install the development headers for that Lua runtime. The default build uses Lua 5.4. If your Vim uses another runtime, use its pkg-config package name, for example `make VIM_LUA_PKG=lua5.3` or `make VIM_LUA_PKG=luajit`. [Vim's Lua interface](https://vimhelp.org/if_lua.txt.html)
- **Neovim 0.7 or later.** Install the LuaJIT development headers (`libluajit-5.1-dev` on Debian and Ubuntu).

`make` builds the module for each editor whose Lua headers it finds; `make vim` or `make nvim` builds one and reports what is missing. Use a UTF-8 editor encoding.

In the project directory, run the following in the server terminal. It creates a fresh demo file and prints a client command containing its absolute path.

```sh
make
share_dir=$(mktemp -d /tmp/vimsync-demo.XXXXXX)
printf 'Meeting notes\nAction items\n' > "$share_dir/notes.txt"
printf './build/vimsync 127.0.0.1:%s/notes.txt\n' "$share_dir"
./build/vimsync-server "$share_dir"
```

1. Run the printed command in two other terminals from the project directory. It starts Vim; add `--nvim` after `./build/vimsync` to use Neovim. Each editor opens the server file in a dedicated tab.
2. In the first editor, press `A` on the first line and type a few words. Stay in Insert mode and watch the second editor update.
3. While the first editor keeps typing, press `GA` in the second editor and type on the last line. Both lines keep every character.
4. In the second editor, press `dd` on the last line. The line disappears in the first editor and on disk. Run `:VimSyncStatus` to see the revision.
5. Use `:wq` to save and close the shared tab; the editor stays connected in the background until you quit it or run `:VimSyncDisconnect`. Use `:qa` to exit the editor and Ctrl-C in the server terminal to stop the server.

For two computers on a trusted LAN, bind to the server computer's LAN address and use the **server's absolute path** on both clients. Build the client on each participant's machine. Only the server machine needs the document. For example, given an existing file at `/home/user/course-share/notes.txt`, run these on the respective machines.

```sh
# On the server at 192.168.1.123
./build/vimsync-server -b 192.168.1.123 /home/user/course-share

# On each participant's machine
./build/vimsync 192.168.1.123:/home/user/course-share/notes.txt
```

The default is loopback on TCP port 4545. For a different port, start the server with `-p 5050` and use an address such as `192.168.1.123:5050:/home/user/course-share/notes.txt`. IPv6 literals use brackets, for example `[::1]:/home/user/course-share/notes.txt`. Quote a shell argument containing spaces. The class protocol uses plaintext and grants connected participants access to eligible files under the shared directory. Choose a directory containing just the files for the group.

## Editor commands

| Command | Effect |
| --- | --- |
| `./build/vimsync` | Start Vim with the plugin loaded. Add `--nvim` for Neovim. |
| `:VimSync 127.0.0.1:/absolute/path` | Join a server document from inside the editor. |
| `:VimSyncStatus` | Show the endpoint, last known server revision, save status, and latest local recovery path if one exists. |
| `:w` | Send the latest buffer immediately and wait up to 2.5 s for the server's acknowledgement. If it has not arrived, `:w` says so and VimSync keeps syncing. |
| `:VimSyncDisconnect` | Flush pending edits and detach. The buffer stays open for inspection or export. |

You can also load the compiled module in a running editor and then use `:VimSync`. Replace the example path with the absolute path to your build: the module matching your Vim's Lua runtime under `build/vim/`, or `build/nvim/vimsync.so` for Neovim.

```vim
:lua assert(package.loadlib('/absolute/path/to/VimSync/build/vim/5.4/vimsync.so', 'luaopen_vimsync'))()
```

## What happens when edits overlap?

**Edits to different lines merge.** Suppose Alice and Ben both start at revision 7. Alice types on line 1 and Ben on line 2. Alice's update arrives first and becomes revision 8. Ben's update still refers to revision 7, so the server compares both edits with revision 7 line by line (a three-way merge), commits revision 9 with both changes, and sends it to both editors. Edits to neighbouring lines merge too. The server keeps the last 16 revisions for this; an edit based on an older revision is treated as a conflict. [Merge](src/merge.c)

**Edits to the same lines conflict.** If Ben had also changed line 1, the last edit processed wins: the server saves a conflict copy of revision 8, commits Ben's text as revision 9, and sends it to both editors. Two insertions at the same place also conflict, because there is no single right order for them.

There are two places to recover work.

- **On the server**, `.vimsync-history/notes.txt/previous` beside `notes.txt` contains the immediately preceding contents. Each conflict also creates a separate `conflict-*` file there with the text that was replaced. These conflict copies survive later saves and server restarts. To review one, copy it to a new filename and compare it to the live file.
- **In the editor**, VimSync writes a private `vimsync-draft-*` file when an update from the server conflicts with text the server has not confirmed yet. It also tries to save outstanding text when a connection fails. The editor prints the path, and `:VimSyncStatus` retains the latest one. Drafts use `$TMPDIR` or `/tmp`. A disconnected buffer stays open and can be exported with `:write! /path/to/my-draft.txt`.

Updates from other editors are left out of the undo history, and each one clears it, so `u` undoes only your own changes since the last update from someone else. This keeps `u` from silently removing another person's work.

The server checks the current file against its in-memory copy before accepting an edit. If another program changed it, the server ends that document's sessions so everyone can review their drafts and rejoin the disk version. Use one server as the writer for active shared files. Filesystem replacement preserves the basic permission bits.

## How the synchronization works

1. **The native plugin samples the shared buffer every 75 ms** when the editor event loop can run. It checks the buffer's change counter and line-ending options, reads text when they change, and submits at most one outstanding snapshot. Typing during a pending save stays in the buffer. The acknowledgement carries the server's committed text, which may include other people's changes merged in; the plugin merges it into the buffer, keeping anything typed since, and sends that next. An update from another editor that arrives while a snapshot is in flight is skipped, because the acknowledgement will carry it. [Client implementation](src/plugin.c)
2. **The server uses a nonblocking `poll()` loop** for up to 32 connected clients. Each open document has its own current bytes, revision, recent revisions, and subscribers. The server merges an edit based on an older revision, commits the result to disk, then acknowledges the author and sends the new state to the other subscribers. Submissions that change nothing receive an acknowledgement at the same revision. A fresh session starts at revision 1 when the first participant opens the file after everyone has left. [Server](src/server.c) · [Persistence and recovery](src/storage.c)
3. **The plugin applies received text directly to its numbered buffer**, including when that buffer is in a background tab. It changes only the lines that differ, so the editor moves each cursor past lines added or removed above it. It remembers the installed change counter so an incoming update does not bounce back to the server. [Editor integration](src/editor.c)

Each wire frame begins with 12 bytes. The first four are `V`, `S`, protocol version 2, and the message type. Client and server must be built from the same version; a mismatch is reported as an error. Two unsigned 32-bit values follow in network byte order, first the payload length, then the revision. The receiver accumulates bytes until the frame is complete.

| Type | Direction | Payload and revision |
| --- | --- | --- |
| `OPEN` (1) | Client → server | Absolute server path, revision 0 |
| `EDIT` (2) | Client → server | Full text and the base revision the client edited |
| `STATE` (3) | Server → client | Initial or peer snapshot and its committed revision |
| `SAVED` (4) | Server → author | Committed text (the snapshot merged with any newer changes) and its revision |
| `FAILURE` (5) | Server → client | Explanation, followed by disconnection |

The project supports existing UTF-8 text files up to 256 KiB, consistent LF or CRLF endings, and files with or without a final newline. Each editor joins one document at a time. The server serves regular files in its selected directory and refuses symlinks, hard-linked files, parent-directory traversal, and its own recovery files.

## Verification

```sh
make test                         # Vim
make test-nvim                    # Neovim
make test-tcp                     # Vim, real loopback TCP only
make test-tcp TEST_EDITOR=nvim    # Neovim, real loopback TCP only
```

The suite launches two editor processes in pseudo-terminals and checks that changes appear while both editors stay in Insert mode. It also checks the line merge, edits to different and to the same lines from one base revision, cursor position when another editor adds lines, undo, background buffers, saving and quitting, slow and delayed acknowledgements, recovery copies, split and combined frames, late joins, separate documents, restart persistence, and the 256 KiB limit. The last line of output names the editor and the transport that ran.

The suite uses the production TCP listener and launcher where local binding is permitted. In a network-restricted environment, `make test` reports its fallback and connects the same server and plugin logic through Unix stream pairs. `make test-tcp` requires real loopback TCP. Set `VIM_LUA_PKG` on the test command if your Vim uses a Lua runtime other than 5.4.

## Implementation references

- Vim's Lua interface exposes editor functions and timer callbacks, and Neovim offers the same functions through `vim.call()`. VimSync uses them to register native C callbacks. [Vim Lua interface](https://vimhelp.org/if_lua.txt.html#lua-funcref) · [Neovim Lua](https://neovim.io/doc/user/lua.html) · [Lua C API](https://www.lua.org/manual/5.4/manual.html#4)
- The editor timer runs when the input loop is available. This supports live updates in Insert and Normal mode while letting a busy editor coalesce changes. [Vim timer documentation](https://vimhelp.org/builtin.txt.html#timer_start%28%29)
- TCP preserves byte order and leaves application message boundaries to the application. This motivates the length prefix and partial-read/write handling in `src/wire.c`. [RFC 9293, section 3.7](https://www.rfc-editor.org/rfc/rfc9293.html#section-3.7)
- The storage code stages a file in the same directory, flushes it, renames it over the target, and flushes the directory. These steps provide atomic replacement and persist the directory entry. [Linux rename manual](https://man7.org/linux/man-pages/man2/rename.2.html) · [Linux fsync manual](https://man7.org/linux/man-pages/man2/fsync.2.html)
