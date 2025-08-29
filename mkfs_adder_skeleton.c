// Build: gcc -O2 -std=c17 -Wall -Wextra mkfs_adder.c -o mkfs_adder

#ifdef _WIN32
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <io.h>

// Explicit declaration for _fseeki64
extern int _fseeki64(FILE *stream, long long offset, int origin);
extern char* _strdup(const char *s);

// fseeko wrapper
static int fseeko(FILE *stream, long long offset, int whence) {
    return _fseeki64(stream, offset, whence);
}

// ftello wrapper implemented using fseeko
static long long ftello(FILE *stream) {
    // ask for current position
    return _fseeki64(stream, 0, SEEK_CUR);
}

// strdup mapping
#define strdup _strdup
#endif

#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>
#include <errno.h>
#include <time.h>
#include <libgen.h>
#include <sys/stat.h>
#include <assert.h>

#define BS 4096u
#define INODE_SIZE 128u
#define ROOT_INO 1u
#define DIRECT_MAX 12

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t block_size;
    uint64_t total_blocks;
    uint64_t inode_count;

    uint64_t inode_bitmap_start;
    uint64_t inode_bitmap_blocks;
    uint64_t data_bitmap_start;
    uint64_t data_bitmap_blocks;
    uint64_t inode_table_start;
    uint64_t inode_table_blocks;
    uint64_t data_region_start;
    uint64_t data_region_blocks;

    uint64_t root_inode;
    uint64_t mtime_epoch;
    uint64_t flags;

    uint64_t checksum;  // CRC32 (low 32 bits) over struct with checksum=0
} superblock_t;
#pragma pack(pop)

#pragma pack(push, 1)
typedef struct {
    uint16_t mode;
    uint16_t links;
    uint32_t uid;
    uint32_t gid;
    uint64_t size_bytes;
    uint64_t atime;
    uint64_t mtime;
    uint64_t ctime;
    uint32_t direct[DIRECT_MAX];
    uint32_t reserved_0;
    uint32_t reserved_1;
    uint32_t reserved_2;
    uint32_t proj_id;
    uint32_t uid16_gid16;
    uint64_t xattr_ptr;
    uint64_t inode_crc;   // CRC32 (low 32 bits) with this zeroed
} inode_t;
_Static_assert(sizeof(inode_t)==INODE_SIZE, "inode size mismatch");
#pragma pack(pop)

#pragma pack(push, 1)
typedef struct {
    uint32_t inode_no;   // 0 if free
    uint8_t  type;       // 1=file, 2=dir
    char     name[58];
    uint8_t  checksum;   // XOR of bytes 0..62
} dirent64_t;
_Static_assert(sizeof(dirent64_t)==64, "dirent size mismatch");
#pragma pack(pop)

// CRC32
static uint32_t CRC32_TAB[256];
static void crc32_init(void){
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++)
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        CRC32_TAB[i] = c;
    }
}
static uint32_t crc32_update(uint32_t crc, const void *data, size_t len){
    const uint8_t *p = (const uint8_t*)data;
    crc = ~crc;
    for (size_t i=0;i<len;i++) crc = CRC32_TAB[(crc ^ p[i]) & 0xff] ^ (crc >> 8);
    return ~crc;
}
static void superblock_crc_finalize(superblock_t *sb){
    uint64_t saved = sb->checksum;
    sb->checksum = 0;
    uint32_t c = crc32_update(0, sb, sizeof(*sb));
    sb->checksum = (uint64_t)c;
    (void)saved;
}
static void inode_crc_finalize(inode_t *in){
    uint64_t saved = in->inode_crc;
    in->inode_crc = 0;
    uint32_t c = crc32_update(0, in, sizeof(*in));
    in->inode_crc = (uint64_t)c;
    (void)saved;
}
static void dirent_checksum_finalize(dirent64_t* de){
    const uint8_t* p = (const uint8_t*)de;
    uint8_t x = 0;
    for (int i = 0; i < 63; i++) x ^= p[i];
    de->checksum = x;
}

// Helpers
static void die(const char* msg){
    fprintf(stderr, "Error: %s\n", msg);
    exit(1);
}
static int get_bit(const uint8_t *bm, size_t idx){ size_t B=idx>>3, b=idx&7; return (bm[B]>>b)&1; }
static void set_bit(uint8_t *bm, size_t idx){ size_t B=idx>>3, b=idx&7; bm[B]|=(1u<<b); }
static void clr_bit(uint8_t *bm, size_t idx){ size_t B=idx>>3, b=idx&7; bm[B]&=~(1u<<b); }

// Read whole block
static void pread_block(FILE* f, uint64_t blkno, void* buf){
    if (fseeko(f, (off_t)blkno*BS, SEEK_SET)!=0) die("seek failed");
    if (fread(buf,1,BS,f)!=BS) die("read block failed");
}
static void pwrite_block(FILE* f, uint64_t blkno, const void* buf){
    if (fseeko(f, (off_t)blkno*BS, SEEK_SET)!=0) die("seek failed");
    if (fwrite(buf,1,BS,f)!=BS) die("write block failed");
}

static char* base_name_dup(const char* path){
    char* tmp=strdup(path);
    if(!tmp) die("oom");
    char* b=basename(tmp);
    char* out=strdup(b);
    free(tmp);
    if(!out) die("oom");
    return out;
}

int main(int argc, char** argv){
    crc32_init();
    const char* input=NULL;
    const char* output=NULL;
    const char* file_path=NULL;

    for (int i=1;i<argc;i++){
        if (!strcmp(argv[i],"--input") && i+1<argc)  input=argv[++i];
        else if (!strcmp(argv[i],"--output") && i+1<argc) output=argv[++i];
        else if (!strcmp(argv[i],"--file") && i+1<argc)   file_path=argv[++i];
        else { fprintf(stderr,"Unknown/Incomplete arg: %s\n", argv[i]); return 2; }
    }
    if(!input) die("missing --input");
    if(!output) die("missing --output");
    if(!file_path) die("missing --file");

    // Open input image and read SB
    FILE* fin=fopen(input,"rb");
    if(!fin){ perror("open input"); return 1; }

    superblock_t sb;
    if (fread(&sb,1,sizeof(sb),fin)!=sizeof(sb)) die("read superblock");
    if (sb.magic!=0x4D565346u) die("bad magic");
    if (sb.version!=1) die("bad version");
    if (sb.block_size!=BS) die("bad block_size");

    // Load bitmaps
    uint8_t inode_bm[BS], data_bm[BS];
    pread_block(fin, sb.inode_bitmap_start, inode_bm);
    pread_block(fin, sb.data_bitmap_start,  data_bm);

    // Read inode table region into memory for convenience (small)
    size_t it_bytes = (size_t)sb.inode_table_blocks * BS;
    uint8_t* inode_table = (uint8_t*)malloc(it_bytes);
    if(!inode_table) die("oom");
    for (uint64_t i=0;i<sb.inode_table_blocks;i++){
        pread_block(fin, sb.inode_table_start + i, inode_table + i*BS);
    }

    // Read root directory block
    uint8_t root_blk[BS];
    pread_block(fin, sb.data_region_start, root_blk); // first data block is root dir

    // Read source file
    struct stat st;
    if (stat(file_path,&st)!=0){ perror("stat file"); return 1; }
    if (!S_ISREG(st.st_mode)) die("source is not a regular file");
    uint64_t fsize=(uint64_t)st.st_size;
    uint64_t need_blocks = (fsize + BS - 1)/BS;
    if (need_blocks==0) need_blocks=1;
    if (need_blocks > DIRECT_MAX) die("file too large for 12 direct blocks");

    FILE* fsrc=fopen(file_path,"rb");
    if(!fsrc){ perror("open file"); return 1; }

    // Allocate an inode (first-fit): scan bits, 0 means free
    uint64_t new_ino = 0;
    for (uint64_t i=0;i<(uint64_t)sb.inode_count; i++){
        if (!get_bit(inode_bm, i)){ new_ino = i+1; break; } // bits indexed from 0 -> ino 1
    }
    if (new_ino==0) die("no free inode available");

    // Allocate data blocks (first-fit) inside data region bitmap
    uint32_t blocks[DIRECT_MAX]; memset(blocks,0,sizeof(blocks));
    uint64_t found=0;
    uint64_t max_data_bits = (uint64_t)sb.data_region_blocks; // each bit -> one data block
    for (uint64_t i=0;i<max_data_bits && found<need_blocks; i++){
        if (!get_bit(data_bm, i)){
            // absolute block number = data_region_start + i
            blocks[found++] = (uint32_t)(sb.data_region_start + i);
        }
    }
    if (found<need_blocks) die("not enough free data blocks");

    // Mark allocations in bitmaps
    set_bit(inode_bm, new_ino-1);
    for (uint64_t k=0;k<need_blocks;k++){
        uint64_t rel = (uint64_t)blocks[k] - sb.data_region_start;
        set_bit(data_bm, rel);
    }

    // Write file data into blocks
    for (uint64_t k=0;k<need_blocks;k++){
        uint8_t buf[BS]; memset(buf,0,BS);
        size_t rd = fread(buf,1,BS,fsrc);
        // rd may be < BS only on last read
        // if fread stopped early due to EOF, it’s okay—we pad zeros
        // if error:
        if (ferror(fsrc)) die("read source file error");
        // write to image later when copying to output; for now store to a temp array?
        // Simpler: we'll write directly into the output image; copy input image first.
    }
    // We'll close and reopen file to write after we copy the base image to output.
    fseeko(fsrc,0,SEEK_SET);

    // Build inode for new file
    inode_t node; memset(&node,0,sizeof(node));
    node.mode = 0100000; // regular file (octal)
    node.links=1;
    node.uid=0; node.gid=0;
    node.size_bytes=fsize;
    node.atime=node.mtime=node.ctime=(uint64_t)time(NULL);
    for (uint64_t k=0;k<need_blocks;k++) node.direct[k]=blocks[k];
    node.proj_id=1; node.uid16_gid16=0; node.xattr_ptr=0;
    inode_crc_finalize(&node);

    // Insert a dirent into root directory block (first free slot)
    dirent64_t de; memset(&de,0,sizeof(de));
    {
        // find free slot
        int slot=-1;
        for (int i=0;i<(int)(BS/sizeof(dirent64_t)); i++){
            dirent64_t* cur = (dirent64_t*)(root_blk + i*sizeof(dirent64_t));
            if (cur->inode_no==0){ slot=i; break; }
        }
        if (slot==-1) die("root directory is full (one block only)");
        // fill dirent
        char* bn = base_name_dup(file_path);
        size_t n=strlen(bn);
        if (n==0 || n>58){ free(bn); die("file name too long for dirent (max 58)"); }
        de.inode_no = (uint32_t)new_ino;
        de.type=1;
        memset(de.name,0,sizeof(de.name));
        memcpy(de.name,bn,n);
        free(bn);
        dirent_checksum_finalize(&de);
        memcpy(root_blk + slot*sizeof(dirent64_t), &de, sizeof(de));

        // Update root inode size and links per spec rule
        inode_t root;
        uint64_t root_off = (sb.inode_table_start*BS) + 0*INODE_SIZE;
        if (fseeko(fin, (off_t)root_off, SEEK_SET)!=0) die("seek root inode");
        if (fread(&root,1,sizeof(root),fin)!=sizeof(root)) die("read root inode");
        root.size_bytes += sizeof(dirent64_t);
        root.links += 1;
        root.mtime = (uint64_t)time(NULL);
        inode_crc_finalize(&root);

        // Write back root inode later to output image (after copy)
        // We'll keep this root updated struct around
        // Store into a buffer to write later:
        // We’ll just keep `root` variable.
        // (We still have inode_table array if needed; but not necessary)
        // Replace in inode_table memory too (optional):
        memcpy(inode_table + 0*INODE_SIZE, &root, sizeof(root));
    }

    // Prepare output: copy input image to output, then apply modifications
    FILE* fout=fopen(output,"wb+");
    if(!fout){ perror("open output"); return 1; }
    // Copy entire input image bytes to output
    if (fseeko(fin,0,SEEK_END)!=0) die("seek end");
    off_t total = ftello(fin);
    if (total<0) die("ftello");
    if (fseeko(fin,0,SEEK_SET)!=0) die("rewind");
    {
        const size_t CH=1<<20;
        uint8_t* buf=(uint8_t*)malloc(CH);
        if(!buf) die("oom");
        off_t left=total;
        while(left>0){
            size_t n=(left>CH)?CH:(size_t)left;
            if (fread(buf,1,n,fin)!=n) die("copy read");
            if (fwrite(buf,1,n,fout)!=n) die("copy write");
            left-=n;
        }
        free(buf);
    }

    // Write updated data blocks with file contents
    for (uint64_t k=0;k<need_blocks;k++){
        uint8_t buf[BS]; memset(buf,0,BS);
        size_t rd = fread(buf,1,BS,fsrc);
        if (ferror(fsrc)) die("read src while writing");
        pwrite_block(fout, blocks[k], buf);
    }
    fclose(fsrc);

    // Write updated bitmaps
    pwrite_block(fout, sb.inode_bitmap_start, inode_bm);
    pwrite_block(fout, sb.data_bitmap_start,  data_bm);

    // Write new inode into inode table slot (index new_ino-1)
    uint64_t inode_off = (sb.inode_table_start*BS) + (uint64_t)(new_ino-1)*INODE_SIZE;
    if (fseeko(fout, (off_t)inode_off, SEEK_SET)!=0) die("seek new inode");
    if (fwrite(&node,1,sizeof(node),fout)!=sizeof(node)) die("write new inode");

    // Rewrite the whole inode table region if desired (we already wrote the new inode;
    // root inode was updated in the in-memory buffer too). To be precise, also rewrite root inode:
    {
        uint64_t root_off = (sb.inode_table_start*BS) + 0*INODE_SIZE;
        if (fseeko(fout, (off_t)root_off, SEEK_SET)!=0) die("seek write root");
        if (fwrite(inode_table + 0*INODE_SIZE,1,INODE_SIZE,fout)!=INODE_SIZE) die("write root inode");
    }

    // Write updated root directory block
    pwrite_block(fout, sb.data_region_start, root_blk);

    // Update SB mtime and checksum
    {
        superblock_t sb2 = sb;
        sb2.mtime_epoch = (uint64_t)time(NULL);
        sb2.checksum = 0;
        superblock_crc_finalize(&sb2);
        if (fseeko(fout,0,SEEK_SET)!=0) die("seek sb");
        if (fwrite(&sb2,1,sizeof(sb2),fout)!=sizeof(sb2)) die("write sb");
        if (sizeof(sb2)<BS){
            uint8_t pad[BS]; memset(pad,0,BS - sizeof(sb2));
            if (fwrite(pad,1,BS - sizeof(sb2),fout)!=(BS - sizeof(sb2))) die("pad sb");
        }
    }

    free(inode_table);
    fclose(fin);
    if (fclose(fout)!=0) die("close output");

    fprintf(stdout, "Added '%s' as inode %" PRIu64 " using %" PRIu64 " block(s)\n",
            file_path, new_ino, need_blocks);
    return 0;
}
