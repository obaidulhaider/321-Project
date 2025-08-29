// Build: gcc -O2 -std=c17 -Wall -Wextra mkfs_builder_skeleton.c -o mkfs_builder.exe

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


#define _LARGEFILE_SOURCE
#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>
#include <errno.h>
#include <time.h>
#include <assert.h>
#include <ctype.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/types.h>
#include <sys/stat.h>







#define BS 4096u               // block size
#define INODE_SIZE 128u
#define ROOT_INO 1u
#define DIRECT_MAX 12

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;                 // 0x4D565346 ("MVSF")
    uint32_t version;               // 1
    uint32_t block_size;            // 4096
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

    uint64_t root_inode;            // 1
    uint64_t mtime_epoch;           // build time
    uint64_t flags;                 // 0

    uint64_t checksum;              // CRC32 in low 32 bits over struct with checksum=0
} superblock_t;
#pragma pack(pop)

#pragma pack(push, 1)
typedef struct {
    uint16_t mode;          // 040000 oct for dir, 0100000 for file
    uint16_t links;         // link count
    uint32_t uid;           // 0
    uint32_t gid;           // 0
    uint64_t size_bytes;
    uint64_t atime;
    uint64_t mtime;
    uint64_t ctime;
    uint32_t direct[DIRECT_MAX]; // absolute data block numbers
    uint32_t reserved_0;
    uint32_t reserved_1;
    uint32_t reserved_2;
    uint32_t proj_id;       // set to 1 by default
    uint32_t uid16_gid16;   // 0
    uint64_t xattr_ptr;     // 0
    uint64_t inode_crc;     // CRC32 in low 32 bits with this field zeroed
} inode_t;
_Static_assert(sizeof(inode_t)==INODE_SIZE, "inode size mismatch");
#pragma pack(pop)

#pragma pack(push, 1)
typedef struct {
    uint32_t inode_no;      // 0 if free
    uint8_t  type;          // 1=file, 2=dir
    char     name[58];      // not null-terminated if exactly 58
    uint8_t  checksum;      // XOR of bytes 0..62
} dirent64_t;
_Static_assert(sizeof(dirent64_t)==64, "dirent size mismatch");
#pragma pack(pop)

// ================= CRC32 =================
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
    for (int i = 0; i < 63; i++) x ^= p[i];   // covers ino(4) + type(1) + name(58)
    de->checksum = x;
}

// =============== Helpers ===============
static void die(const char* msg){
    fprintf(stderr, "Error: %s\n", msg);
    exit(1);
}
static void dief(const char* fmt, const char* a){
    fprintf(stderr, "Error: "); fprintf(stderr, fmt, a); fputc('\n', stderr);
    exit(1);
}
static int set_bit(uint8_t *bm, size_t idx){ size_t B=idx>>3, b=idx&7; bm[B]|=(1u<<b); return 0; }
static int clr_bit(uint8_t *bm, size_t idx){ size_t B=idx>>3, b=idx&7; bm[B]&=~(1u<<b); return 0; }
static int get_bit(const uint8_t *bm, size_t idx){ size_t B=idx>>3, b=idx&7; return (bm[B]>>b)&1; }

static long parse_long(const char* s){
    char* end=NULL; errno=0; long v=strtol(s,&end,10);
    if(errno||!end||*end) dief("invalid number: %s", s);
    return v;
}
static void write_zero_block(FILE* f, size_t blocks){
    static uint8_t z[BS];
    for (size_t i = 0; i < blocks; i++) {
        if (fwrite(z, 1, BS, f) != BS) die("write_zero_block failed");
    }
}

static void pwrite_block(FILE* f, uint64_t blkno, const void* buf, size_t len){
    if (len>BS) die("pwrite_block len>BS");
    if (fseek(f, (long)(blkno*BS), SEEK_SET)!=0) die("seek failed");
    if (fwrite(buf,1,len,f)!=len) die("write failed");
    if (len<BS){ // pad
        uint8_t z[BS]; memset(z,0,BS-len);
        if (fwrite(z,1,BS-len,f)!=(BS-len)) die("write pad failed");
    }
}
static void pwrite_exact(FILE* f, uint64_t blkno, const void* buf){ pwrite_block(f, blkno, buf, BS); }

static void memset_u8(void* p, uint8_t v, size_t n){ memset(p,v,n); }

static void ensure_name(const char* name){
    size_t n=strlen(name);
    if (n==0) die("empty file name not allowed");
    if (n>58) die("file name too long for dirent (max 58 bytes)");
}

// ============ Main mkfs builder ============
int main(int argc, char** argv){
    crc32_init();

    const char* image=NULL;
    long size_kib=0;
    long inodes=0;

    for (int i=1;i<argc;i++){
        if (!strcmp(argv[i],"--image") && i+1<argc) image=argv[++i];
        else if (!strcmp(argv[i],"--size-kib") && i+1<argc) size_kib=parse_long(argv[++i]);
        else if (!strcmp(argv[i],"--inodes") && i+1<argc) inodes=parse_long(argv[++i]);
        else { fprintf(stderr,"Unknown/Incomplete arg: %s\n", argv[i]); return 2; }
    }
    if (!image) die("missing --image");
    if (size_kib<180 || size_kib>4096 || (size_kib%4)!=0) die("size-kib must be [180..4096] and multiple of 4");
    if (inodes<128 || inodes>512) die("inodes must be [128..512]");

    FILE* f=fopen(image,"wb+");
    if(!f){ perror("open image"); return 1; }

    // total size and block count
    uint64_t img_bytes=(uint64_t)size_kib*1024ULL;
    uint64_t total_blocks=img_bytes/BS;

    // Layout
    uint64_t inode_bitmap_start=1, inode_bitmap_blocks=1;
    uint64_t data_bitmap_start =2, data_bitmap_blocks =1;

    uint64_t inode_table_bytes = (uint64_t)inodes*INODE_SIZE;
    uint64_t inode_table_blocks= (inode_table_bytes + BS - 1)/BS;
    if (inode_table_blocks==0) inode_table_blocks=1;

    uint64_t inode_table_start=3;
    uint64_t data_region_start = inode_table_start + inode_table_blocks;

    if (data_region_start >= total_blocks) die("image too small for metadata");
    uint64_t data_region_blocks = total_blocks - data_region_start;

    // Create image: write zeros
    {
        uint8_t zero[BS]; memset(zero,0,BS);
        for (uint64_t b=0;b<total_blocks;b++){
            if (fwrite(zero,1,BS,f)!=BS) die("initial zero write failed");
        }
    }

    // Superblock
    superblock_t sb;
    memset(&sb,0,sizeof(sb));
    sb.magic=0x4D565346u;          // "MVSF"
    sb.version=1;
    sb.block_size=BS;
    sb.total_blocks=total_blocks;
    sb.inode_count=inodes;

    sb.inode_bitmap_start=inode_bitmap_start;
    sb.inode_bitmap_blocks=inode_bitmap_blocks;
    sb.data_bitmap_start=data_bitmap_start;
    sb.data_bitmap_blocks=data_bitmap_blocks;
    sb.inode_table_start=inode_table_start;
    sb.inode_table_blocks=inode_table_blocks;
    sb.data_region_start=data_region_start;
    sb.data_region_blocks=data_region_blocks;

    sb.root_inode=ROOT_INO;
    sb.mtime_epoch=(uint64_t)time(NULL);
    sb.flags=0;
    sb.checksum=0;
    superblock_crc_finalize(&sb);

    // Write SB at block 0 (struct + zero pad)
    if (fseek(f, 0, SEEK_SET)!=0) die("seek sb");
    if (fwrite(&sb,1,sizeof(sb),f)!=sizeof(sb)) die("write sb");
    if (sizeof(sb)<BS){
        uint8_t pad[BS]; memset(pad,0,BS - sizeof(sb));
        if (fwrite(pad,1,BS - sizeof(sb),f)!=(BS - sizeof(sb))) die("pad sb");
    }

    // Inode bitmap (block 1)
    uint8_t *inode_bm = calloc(BS,1);
    if(!inode_bm) die("oom inode_bm");
    set_bit(inode_bm, 0); // set root inode (#1 -> index 0) allocated
    pwrite_exact(f, inode_bitmap_start, inode_bm);

    // Data bitmap (block 2)
    uint8_t *data_bm = calloc(BS,1);
    if(!data_bm) die("oom data_bm");
    set_bit(data_bm, 0); // allocate first data block for root directory
    pwrite_exact(f, data_bitmap_start, data_bm);

    // Inode table (from block 3)
    {
        uint8_t zero[BS]; memset(zero,0,BS);
        for (uint64_t i=0;i<inode_table_blocks;i++){
            pwrite_exact(f, inode_table_start+i, zero);
        }

        inode_t root;
        memset(&root,0,sizeof(root));
        root.mode = 0040000;   // dir
        root.links=2;          // "." and ".."
        root.uid=0; root.gid=0;
        root.size_bytes = 2*sizeof(dirent64_t); // '.' and '..'
        root.atime=root.mtime=root.ctime=(uint64_t)time(NULL);

        memset(root.direct,0,sizeof(root.direct));
        root.direct[0] = (uint32_t) data_region_start;

        root.reserved_0=0; root.reserved_1=0; root.reserved_2=0;
        root.proj_id=1; root.uid16_gid16=0; root.xattr_ptr=0;
        inode_crc_finalize(&root);

        uint64_t root_inode_off = (inode_table_start*BS) + 0*INODE_SIZE;
        if (fseek(f, (long)root_inode_off, SEEK_SET)!=0) die("seek root inode");
        if (fwrite(&root,1,sizeof(root),f)!=sizeof(root)) die("write root inode");
    }

    // Root directory data block: write "." and ".."
    {
        uint8_t blk[BS]; memset(blk,0,BS);
        dirent64_t dot, dotdot; memset(&dot,0,sizeof(dot)); memset(&dotdot,0,sizeof(dotdot));
        dot.inode_no = ROOT_INO; dot.type=2; strncpy(dot.name, ".", sizeof(dot.name));
        dirent_checksum_finalize(&dot);
        dotdot.inode_no = ROOT_INO; dotdot.type=2; strncpy(dotdot.name, "..", sizeof(dotdot.name));
        dirent_checksum_finalize(&dotdot);
        memcpy(blk + 0*sizeof(dirent64_t), &dot, sizeof(dot));
        memcpy(blk + 1*sizeof(dirent64_t), &dotdot, sizeof(dotdot));

        pwrite_exact(f, data_region_start, blk);
    }

    if (fclose(f)!=0) die("close image");
    free(inode_bm); free(data_bm);

    fprintf(stdout, "Created MiniVSFS image '%s' (%ld KiB, %ld inodes)\n", image, size_kib, inodes);
    return 0;
}
