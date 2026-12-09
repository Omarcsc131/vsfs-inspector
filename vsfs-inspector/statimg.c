#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vsfs.h"

/*
 * Central state for one read-only inspection pass.
 * All bitmaps and inodes are loaded in main() before walk_dir() and
 * check_all_inodes_and_blocks() run.
 */
typedef struct {
    FILE *fp;
    vsfs_superblock_t sb;
    uint8_t inode_bm[VSFS_BLOCK_SIZE];
    uint8_t data_bm[VSFS_BLOCK_SIZE];
    vsfs_inode_t inodes[VSFS_NUM_INODES];
    uint32_t actual_refs[VSFS_NUM_INODES];   /* Actual dir-entry refs per inode */
    uint8_t visited_dir[VSFS_NUM_INODES];    /* Cycle guard for walk_dir() */
    uint32_t block_refs[VSFS_TOTAL_BLOCKS];  /* Number of owners per data block */
    int32_t block_owner[VSFS_TOTAL_BLOCKS];  /* First inode claiming each block */
    uint32_t errors;
    int io_error;                         /* A read/allocation failed */
} fs_ctx_t;

/* Return bit 'idx' (0 or 1) from a 1024-byte bitmap block. */
int get_bit(const uint8_t *bm, uint32_t idx) {
    return (bm[idx / 8U] >> (idx % 8U)) & 1U;
}

/* Read block 'blk' (1024 bytes) into 'buf'. Returns 0 on success, -1 on error. */
static int read_block(FILE *fp, uint32_t blk, void *buf) {
    if (fseek(fp, (long)blk * (long)VSFS_BLOCK_SIZE, SEEK_SET) != 0) {
        return -1;
    }
    if (fread(buf, VSFS_BLOCK_SIZE, 1, fp) != 1) {
        return -1;
    }
    return 0;
}

/* Human-readable inode type name for ENTRY and ERROR lines. */
const char *type_name(uint32_t type) {
    switch (type) {
    case VSFS_FILE: return "FILE";
    case VSFS_DIR:  return "DIR";
    default:        return "FREE";
    }
}

/* Accept only the fixed disk layout defined by the project. */
static int validate_superblock(const vsfs_superblock_t *sb) {
    if (sb->magic != VSFS_MAGIC ||
        sb->total_blocks != VSFS_TOTAL_BLOCKS ||
        sb->num_inodes != VSFS_NUM_INODES ||
        sb->inode_bitmap_block != VSFS_INODE_BITMAP_BLK ||
        sb->data_bitmap_block != VSFS_DATA_BITMAP_BLK ||
        sb->inode_table_start != VSFS_INODE_TABLE_START ||
        sb->inode_table_blocks != VSFS_INODE_TABLE_BLKS ||
        sb->data_start != VSFS_DATA_START ||
        sb->data_blocks != VSFS_DATA_BLOCKS) {
        return -1;
    }
    return 0;
}

/* Check bounds before reading a block or indexing a block-tracking array. */
static int valid_data_block(const fs_ctx_t *ctx, uint32_t blk) {
    return blk >= ctx->sb.data_start && blk < ctx->sb.total_blocks;
}

static int read_checked(fs_ctx_t *ctx, uint32_t blk, void *buf) {
    if (read_block(ctx->fp, blk, buf) != 0) {
        fprintf(stderr, "statimg: failed to read block %u\n", blk);
        ctx->io_error = 1;
        return -1;
    }
    return 0;
}

/* Register one ownership claim, including claims on indirect blocks. */
void check_block_ptr(fs_ctx_t *ctx, uint32_t inum, uint32_t blk) {
    if (!valid_data_block(ctx, blk)) {
        printf("ERROR invalid_block_ptr inode=%u block=%u\n", inum, blk);
        ctx->errors++;
        return;
    }
    if (!get_bit(ctx->data_bm, blk)) {
        printf("ERROR unmarked_block inode=%u block=%u\n", inum, blk);
        ctx->errors++;
    }
    if (ctx->block_refs[blk] > 0) {
        printf("ERROR duplicate_block block=%u first_inode=%d second_inode=%u\n",
               blk, (int)ctx->block_owner[blk], inum);
        ctx->errors++;
    } else {
        ctx->block_owner[blk] = (int32_t)inum;
    }
    ctx->block_refs[blk]++;
}

/* Print one number with a comma only when another number came before it. */
static void print_block_number(uint32_t blk, int *first) {
    printf("%s%u", *first ? "" : ",", blk);
    *first = 0;
}

/* Display pointers here; count ownership only in the final inode pass. */
void print_inode_blocks(fs_ctx_t *ctx, uint32_t inum) {
    const vsfs_inode_t *ino = &ctx->inodes[inum];
    int first = 1;
    printf("blocks=[");
    for (uint32_t d = 0; d < VSFS_DIRECT_PTRS; d++) {
        if (ino->direct[d] != 0) {
            print_block_number(ino->direct[d], &first);
        }
    }
    if (ino->indirect != 0) {
        print_block_number(ino->indirect, &first);
        if (valid_data_block(ctx, ino->indirect)) {
            uint32_t ptrs[VSFS_INDIRECT_PTRS];
            if (read_checked(ctx, ino->indirect, ptrs) == 0) {
                for (uint32_t p = 0; p < VSFS_INDIRECT_PTRS; p++) {
                    if (ptrs[p] != 0) {
                        print_block_number(ptrs[p], &first);
                    }
                }
            }
        }
    }
    printf("]");
    if (ino->indirect != 0) {
        printf(" indirect=%u", ino->indirect);
    }
}

static void walk_dir(fs_ctx_t *ctx, uint32_t dir_inum, const char *dir_path);

/* Inspect the names in a single directory data block. */
static void walk_dir_block(fs_ctx_t *ctx, uint32_t blk, const char *dir_path) {
    vsfs_dirent_t entries[VSFS_DIRENTS_PER_BLK];
    if (!valid_data_block(ctx, blk)) {
        return; /* The final pass reports invalid pointers exactly once. */
    }
    if (read_checked(ctx, blk, entries) != 0) {
        return;
    }

    for (uint32_t e = 0; e < VSFS_DIRENTS_PER_BLK; e++) {
        uint32_t target = entries[e].inode;
        if (target == VSFS_INVALID_INODE) {
            continue;
        }

        char name[VSFS_NAME_MAX + 1];
        memcpy(name, entries[e].name, VSFS_NAME_MAX);
        name[VSFS_NAME_MAX] = '\0';

        /* Allocate exactly enough room for parent, slash, name, and '\0'. */
        size_t path_len = strlen(dir_path) + strlen(name) + 2;
        char *full_path = malloc(path_len);
        if (full_path == NULL) {
            fprintf(stderr, "statimg: cannot allocate directory path\n");
            ctx->io_error = 1;
            return;
        }
        if (strcmp(dir_path, "/") == 0) {
            snprintf(full_path, path_len, "/%s", name);
        } else {
            snprintf(full_path, path_len, "%s/%s", dir_path, name);
        }

        if (target >= ctx->sb.num_inodes ||
            ctx->inodes[target].type == VSFS_FREE) {
            printf("ERROR dangling_dirent path=%s inode=%u\n", full_path, target);
            ctx->errors++;
            free(full_path);
            continue;
        }

        /* Even '.' and '..' are real references to their target inodes. */
        ctx->actual_refs[target]++;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            free(full_path);
            continue;
        }

        const vsfs_inode_t *ino = &ctx->inodes[target];
        printf("ENTRY path=%s inode=%u type=%s size=%u links=%u ",
               full_path, target, type_name(ino->type), ino->size, ino->link_count);
        print_inode_blocks(ctx, target);
        printf("\n");

        if (ino->type == VSFS_DIR) {
            if (ctx->visited_dir[target]) {
                printf("ERROR dir_cycle path=%s inode=%u\n", full_path, target);
                ctx->errors++;
            } else {
                walk_dir(ctx, target, full_path);
            }
        }
        free(full_path);
    }
}

/* Visit each directory once, while allowing multiple names for a file. */
static void walk_dir(fs_ctx_t *ctx, uint32_t dir_inum, const char *dir_path) {
    const vsfs_inode_t *ino = &ctx->inodes[dir_inum];
    ctx->visited_dir[dir_inum] = 1;
    for (uint32_t d = 0; d < VSFS_DIRECT_PTRS; d++) {
        if (ino->direct[d] != 0) {
            walk_dir_block(ctx, ino->direct[d], dir_path);
        }
    }

    /* An indirect block stores pointers, not directory entries itself. */
    if (ino->indirect != 0 && valid_data_block(ctx, ino->indirect)) {
        uint32_t ptrs[VSFS_INDIRECT_PTRS];
        if (read_checked(ctx, ino->indirect, ptrs) == 0) {
            for (uint32_t p = 0; p < VSFS_INDIRECT_PTRS; p++) {
                if (ptrs[p] != 0) {
                    walk_dir_block(ctx, ptrs[p], dir_path);
                }
            }
        }
    }
}

/* Compare what the disk claims with what the inspection actually found. */
static void check_all_inodes_and_blocks(fs_ctx_t *ctx) {
    for (uint32_t i = 0; i < ctx->sb.num_inodes; i++) {
        const vsfs_inode_t *ino = &ctx->inodes[i];
        int bitmap = get_bit(ctx->inode_bm, i);
        int in_use = ino->type != VSFS_FREE;
        if (bitmap != in_use) {
            printf("ERROR inode_bitmap_mismatch inode=%u bitmap=%d type=%s\n",
                   i, bitmap, type_name(ino->type));
            ctx->errors++;
        }
        if (!in_use) {
            continue;
        }

        for (uint32_t d = 0; d < VSFS_DIRECT_PTRS; d++) {
            if (ino->direct[d] != 0) {
                check_block_ptr(ctx, i, ino->direct[d]);
            }
        }
        if (ino->indirect != 0) {
            check_block_ptr(ctx, i, ino->indirect);
            if (valid_data_block(ctx, ino->indirect)) {
                uint32_t ptrs[VSFS_INDIRECT_PTRS];
                if (read_checked(ctx, ino->indirect, ptrs) == 0) {
                    for (uint32_t p = 0; p < VSFS_INDIRECT_PTRS; p++) {
                        if (ptrs[p] != 0) {
                            check_block_ptr(ctx, i, ptrs[p]);
                        }
                    }
                }
            }
        }

        if (ctx->actual_refs[i] == 0) {
            printf("ERROR orphan_inode inode=%u\n", i);
            ctx->errors++;
        } else if (ino->link_count != ctx->actual_refs[i]) {
            printf("ERROR link_count_mismatch inode=%u expected=%u actual=%u\n",
                   i, ino->link_count, ctx->actual_refs[i]);
            ctx->errors++;
        }
    }

    for (uint32_t b = ctx->sb.data_start; b < ctx->sb.total_blocks; b++) {
        if (get_bit(ctx->data_bm, b) && ctx->block_refs[b] == 0) {
            printf("ERROR leaked_block block=%u\n", b);
            ctx->errors++;
        }
    }
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <disk.img>\n", argv[0]);
        return 2;
    }

    fs_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    for (uint32_t b = 0; b < VSFS_TOTAL_BLOCKS; b++) {
        ctx.block_owner[b] = -1;
    }

    ctx.fp = fopen(argv[1], "rb");
    if (!ctx.fp) {
        fprintf(stderr, "statimg: cannot open '%s': %s\n",
                argv[1], strerror(errno));
        return 2;
    }

    /* Reject a missing tail even when none of its blocks are referenced. */
    if (fseek(ctx.fp, 0, SEEK_END) != 0) {
        fprintf(stderr, "statimg: cannot determine image size\n");
        fclose(ctx.fp);
        return 2;
    }
    long image_size = ftell(ctx.fp);
    if (image_size < (long)VSFS_TOTAL_BLOCKS * (long)VSFS_BLOCK_SIZE) {
        fprintf(stderr, "statimg: unreadable or truncated image '%s'\n", argv[1]);
        fclose(ctx.fp);
        return 2;
    }

    if (read_block(ctx.fp, 0, &ctx.sb) != 0) {
        fprintf(stderr, "statimg: failed to read superblock from '%s'\n", argv[1]);
        fclose(ctx.fp);
        return 2;
    }

    int sb_rc = validate_superblock(&ctx.sb);
    if (sb_rc != 0) {
        printf("ERROR bad_superblock magic=0x%08x\n", ctx.sb.magic);
        printf("STATUS corrupt errors=1\n");
        fclose(ctx.fp);
        return 1;
    }

    if (read_block(ctx.fp, ctx.sb.inode_bitmap_block, ctx.inode_bm) != 0 ||
        read_block(ctx.fp, ctx.sb.data_bitmap_block, ctx.data_bm) != 0) {
        fprintf(stderr, "statimg: failed to read bitmaps\n");
        fclose(ctx.fp);
        return 2;
    }

    for (uint32_t b = 0; b < ctx.sb.inode_table_blocks; b++) {
        if (read_block(ctx.fp, ctx.sb.inode_table_start + b,
                       &ctx.inodes[b * VSFS_INODES_PER_BLK]) != 0) {
            fprintf(stderr, "statimg: failed to read inode table\n");
            fclose(ctx.fp);
            return 2;
        }
    }

    printf("SUPERBLOCK blocks=%u inodes=%u data_start=%u data_blocks=%u\n",
           ctx.sb.total_blocks, ctx.sb.num_inodes,
           ctx.sb.data_start, ctx.sb.data_blocks);

    walk_dir(&ctx, VSFS_ROOT_INODE, "/");
    check_all_inodes_and_blocks(&ctx);

    if (ctx.io_error) {
        fclose(ctx.fp);
        return 2;
    }

    if (ctx.errors == 0) {
        printf("STATUS clean\n");
    } else {
        printf("STATUS corrupt errors=%u\n", ctx.errors);
    }

    fclose(ctx.fp);
    return ctx.errors == 0 ? 0 : 1;
}
