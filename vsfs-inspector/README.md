# statimg

`statimg` is a C11 command-line inspector for a 64 KiB Very Simple File System
(VSFS) image. It validates the image layout, lists paths from the root directory,
and compares the filesystem's metadata with the inode and block references
it finds. It opens each image read-only.

## Build and run

Use a little-endian x86-64 Linux environment (Ubuntu or WSL works) with GCC and
GNU Make installed. Run these commands from the folder that contains Makefile.

```sh
make
./statimg test_imgs/clean.img
```

Excerpt from the clean image:

```text
SUPERBLOCK blocks=64 inodes=64 data_start=7 data_blocks=57
ENTRY path=/a.txt inode=1 type=FILE size=120 links=2 blocks=[8]
ENTRY path=/docs/a_link.txt inode=1 type=FILE size=120 links=2 blocks=[8]
STATUS clean
```

The two paths refer to inode 1. Its link count is 2, and the inode claims
block 8 once. The duplicate-block fixture illustrates what happens when two
different inodes claim the same block:

```sh
./statimg test_imgs/dup_block.img
```

```text
ERROR duplicate_block block=10 first_inode=1 second_inode=3
STATUS corrupt errors=1
```

The exit codes are **0** for a clean image, **1** for reported inconsistencies,
and **2** for usage or I/O failures.

## Verification

```sh
make test
./statimg test_imgs/bad_magic.img
./statimg test_imgs/cycle.img
```

The last two commands check additional fixtures and should each return 1.
In `make test`, Make marks exit 1 as ignored for corrupt fixtures so it can
continue. Check the diagnostic and final status for each image. To run a
memory check with Valgrind installed, use `make test-valgrind`. Run
`make clean` to remove the executable.

## What I implemented

In `statimg.c`, I completed the recursive directory traversal, counted
references to each inode, inspected direct and indirect block pointers, and
checked for inconsistencies in the bitmaps, block ownership, and link counts.

## What the instructor provided

The CSC 139 starter supplied the main program structure, the `fs_ctx_t`
context, and the `read_block()` and `get_bit()` helpers in `statimg.c`.
The instructor also provided `vsfs.h`, the `Makefile`, and all eight test
images in `test_imgs/`.
