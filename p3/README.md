# Storage Class Memory Manager

This program stores a word-counting AVL tree in a file. `scm.c` supplies
`malloc`-like functions whose allocations belong to that file. After `quit`,
another run can reopen the file and continue using the same tree.

## Build and run

From this directory:

```sh
make
./cs238 --nocolor words.scm
```

A missing or empty backing file is initialized to **16 MiB**. An existing
nonempty file keeps its size; an all-zero allocator header initializes a fresh
region. Other existing files must have valid SCM metadata. Use a dedicated
backing file, since initialization writes into it.

Try these commands inside the program:

```text
insert pear
insert apple
insert pear
exists pear
list
info
quit
```

`exists pear` reports two occurrences. `list` prints apple with count 1 and pear
with count 2, in alphabetical order. `info` reports three total words and two unique words.
Run `./cs238 --nocolor words.scm` again to recover those entries.

Other useful commands:

```text
help
load words.txt
```

`load` treats each nonempty, trimmed input line as one item. To clear a region:

```sh
./cs238 --truncate --nocolor words.scm
```

`--truncate` clears the mapped contents and resets allocation metadata; it keeps
an existing valid file size. A nonempty file too small for the metadata is
rejected even with this option. The shell needs an interactive terminal with
ANSI cursor-position support; piping commands into standard input will not work.

## What each file does

| Files | Purpose |
| --- | --- |
| `main.c` | Reads options, opens the AVL tree, dispatches commands, and closes it on `quit`. |
| `scm.h`, `scm.c` | Define and implement the persistent allocator API. |
| `avl.h`, `avl.c` | Maintain a balanced search tree, occurrence counts, and sorted traversal. |
| `shell.h`, `shell.c` | Read and edit terminal input, manage command history, and invoke a callback. |
| `term.h`, `term.c` | Print terminal color and formatting escape sequences. |
| `system.h`, `system.c` | Provide shared includes, error macros, and helpers for strings, files, alignment, page size, and sleeping. |
| `Makefile` | Compile the C files and link the executable. |

## The important implementation ideas

**Map the file into memory.** `mmap` with `MAP_SHARED` lets ordinary pointer
writes update file-backed pages. `scm_close` calls `msync(..., MS_SYNC)` to flush
the mapping, then unmaps it, closes the descriptor, and frees the ordinary
heap-allocated SCM handle.

**Keep bookkeeping in the file too.** Saving only strings and tree nodes would
lose the information needed to allocate more space after reopening. The file
therefore contains:

```text
[SCM header + padding]
[block header][payload]
[block header][payload]
...
```

The SCM header stores a format signature, file length, and utilized-byte count.
Each block header stores its payload size and whether it is free. The temporary
SCM handle stores the descriptor, mapping address, and region boundaries.

**Preserve pointer addresses.** The supplied AVL code saves actual pointers,
including child links and string addresses. Every process must therefore map
the file at the same virtual address. This implementation requests **1 TiB**
(`SCM_ADDRESS`), checks the returned address, and fails if it differs. It uses
an address hint rather than `MAP_FIXED`, so an occupied address is not replaced.
The format assumes the same executable data layout and a 64-bit process.

**Allocate aligned blocks.** `union block` includes `long double` and pointer
members for alignment. Header and payload sizes are rounded to multiples of
`sizeof (union block)`. This keeps returned addresses suitable for the tree's
structures and avoids unaligned memory access. As with `malloc`, callers must
initialize newly allocated payloads.

**Reuse freed space.** `scm_malloc` scans for the first free block large enough
for the rounded request. It splits the block only when the remainder can hold
another header and at least one allocation unit. Otherwise, it uses the whole
block. `scm_free` locates the exact payload address, marks the block free, and
merges neighboring free blocks. Both operations take linear time in the number
of blocks, keeping the design simple.

**Check bounds before walking saved metadata.** On reopen, `valid` checks the
signature, recorded length, block sizes, free flags, and utilized-byte total.
Allocation checks capacity before rounding, which also prevents size overflow.
Failures return `NULL`; failed allocation does not change existing blocks.
Allocator validation does not validate the saved AVL tree's contents.

## The API at a glance

| Function | Behavior |
| --- | --- |
| `scm_open(path, truncate)` | Opens or creates a regular file, maps it, initializes or validates metadata, and returns a handle. |
| `scm_close(scm)` | Flushes and releases resources; accepts `NULL`. Flush errors are reported through `TRACE` because the API returns `void`. |
| `scm_malloc(scm, n)` | Returns an aligned payload pointer, or `NULL` for zero size, insufficient space, or a null handle. |
| `scm_strdup(scm, s)` | Allocates and copies a string, including its terminating null byte; a null string returns `NULL`. |
| `scm_free(scm, p)` | Frees an allocation and merges adjacent free space. Null, unknown, and already-free addresses are ignored. |
| `scm_utilized(scm)` | Reports live payload bytes, including alignment padding and any unsplit remainder, excluding block headers. |
| `scm_capacity(scm)` | Reports the largest possible payload in a completely free region, excluding the SCM header and one block header. |
| `scm_mbase(scm)` | Returns the address where the first allocation in a fresh region starts. It does not allocate anything. |

Capacity is constant. Splitting introduces more block headers, so
`capacity - utilized` is not an exact measure of allocatable free space.
As with ordinary `free`, an old pointer must never be used after its allocation
is freed: if its address is reused, the allocator cannot recognize it as stale.

## A simple execution trace

1. `main` parses the filename and options, then calls `avl_open`.
2. `avl_open` calls `scm_open`. A fresh region starts with one large free block.
3. For a fresh tree, `avl_open` makes the first SCM allocation for its state:
   total count, unique count, and root pointer. It zeroes that state.
4. `insert pear` reaches `avl_insert`. Since the tree is empty, the AVL code
   allocates a node with `scm_malloc` and its string with `scm_strdup`.
   It connects the node to the saved root and updates both counters.
5. `insert apple` allocates another node and string. The AVL code compares words,
   links the node, updates depths, and rotates nodes if balancing requires it.
6. Another `insert pear` finds the existing node and increments its count and
   the total count. It needs no new allocation.
7. `list` walks left subtree, current node, then right subtree to print sorted
   output. `exists` follows comparisons to find a word.
8. `quit` ends the shell, restores terminal settings, and calls `avl_close`,
   which calls `scm_close` to flush and release the region.
9. On the next run, `scm_open` restores the mapping at the same address and
   validates its allocator metadata. Because utilization is nonzero, `avl_open`
   recovers the tree state using `scm_mbase` instead of allocating new state.

The supplied AVL application never frees individual nodes. The allocator still
implements `scm_free` so other users of the API can reuse allocations.

## What the Makefile does

- `SRCS := $(wildcard *.c)` finds C files in this directory; `OBJS` replaces
  their `.c` suffixes with `.o`.
- The `%.o: %.c` rule compiles each changed source file. `-ansi -pedantic`
  enforce the project's strict ANSI C style; `-Wall -Wextra -Werror
  -Wfatal-errors` enable warnings and stop on errors; `-O3` enables optimization;
  `-fpic` generates position-independent code.
- A second compiler invocation uses `-MM` to write a `.d` file listing header
  dependencies. The final `-include` loads those files so editing a header
  rebuilds affected object files. Missing `.d` files are fine on the first build.
- The default `all` rule links the objects into `cs238`. It relinks on each
  invocation because `all` is not an output file. `LDLIBS` is empty because no
  additional libraries are needed.
- `make clean` removes `cs238`, `.so`, `.o`, `.d`, and editor backup files.
  A backing file named `words.scm` survives cleaning.

Keep extra test programs with their own `main` outside this directory: the
wildcard would otherwise compile and link them into `cs238` too.

## System calls and scope

The starter's “Needs” list names operating-system interfaces to understand;
the functions to implement are the `scm_*` declarations in `scm.h`.

| Interface | Role here |
| --- | --- |
| `open`, `close` | Acquire and release the backing file descriptor. |
| `fstat`, `S_ISREG` | Obtain its size and reject non-regular files. |
| `ftruncate` | Give a missing or empty file its initial 16 MiB size. |
| `mmap`, `munmap` | Map and release the file-backed address range. |
| `msync` | Flush mapped changes during normal close. |
| `sbrk` | Changes or queries the ordinary process heap. It is unnecessary for this separate file mapping and is not called. |

References: [mmap/munmap](https://man7.org/linux/man-pages/man2/mmap.2.html),
[msync](https://man7.org/linux/man-pages/man2/msync.2.html), and
[sbrk](https://man7.org/linux/man-pages/man2/brk.2.html).

Use one process at a time for a backing file; there is no locking or thread
synchronization. Only one SCM region can be open at once within a process,
because all regions request the same address. The file has fixed capacity and
does not grow automatically. Persistence is intended for normal close/reopen;
there is no transaction log or guarantee of consistent recovery after a crash
during an update. Keep these limits in mind when extending the project.

The allocator returns `NULL` when full. The supplied AVL insertion code does not
fully recover from allocation failure, so making the application handle a full
file safely would also require changes in `avl.c`.

Validation during implementation covered the strict Makefile build, separate
processes reopening allocator and AVL data, block splitting and merging,
the interactive shell, exhaustion, invalid inputs, mapping collisions, corrupt headers, and 20,000
random allocation/free operations under UndefinedBehaviorSanitizer on macOS arm64.
