#include <stdio.h>
#include <stdint.h>

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t block_size;
    uint64_t total_blocks;
    // ... add other fields as needed ...
} superblock_t;

int main() {
    FILE *f = fopen("myfs.img", "rb");
    if (!f) { perror("open"); return 1; }
    superblock_t sb;
    fread(&sb, sizeof(sb), 1, f);
    printf("Magic: 0x%X\nVersion: %u\nBlock size: %u\nTotal blocks: %llu\n",
           sb.magic, sb.version, sb.block_size, sb.total_blocks);
    fclose(f);
    return 0;
}