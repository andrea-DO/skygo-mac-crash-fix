// Replaces imp_implementationWithBlock / imp_getBlock / imp_removeBlock in the Sky Go main process.
//
// Under Rosetta on some Macs, IMPs from libobjc-trampolines in Sky Go jump through a data slot that holds
// garbage (seen as 0x200000003 / 0x400000003), which crashes the first block-backed method call, e.g. the
// BSXPCServiceConnectionProxy<MBMenuBarItemXPCServer> calls made by MenuBarClientCore at launch.
// These replacements emit their own 16-byte x86_64 stubs into MAP_JIT memory (Sky Go is signed with
// allow-jit) so no libobjc trampoline page is used. Other processes get the original functions.

#include <Block.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define DYLD_INTERPOSE(_replacement, _replacee)                                              \
    __attribute__((used)) static struct { const void *replacement; const void *replacee; }   \
        _interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = {            \
            (const void *)(unsigned long)&_replacement, (const void *)(unsigned long)&_replacee};

enum { SLOT = 16, CHUNK_SLOTS = 4096, MAX_CHUNKS = 64 };
enum { BLOCK_USE_STRET = 1 << 29, BLOCK_HAS_SIGNATURE = 1 << 30 };

struct block_layout { void *isa; int flags; int reserved; void *invoke; void *descriptor; };

static os_unfair_lock g_lock = OS_UNFAIR_LOCK_INIT;
static int g_mode = -1;  // -1 unknown, 0 pass-through, 1 active
static unsigned char *g_code[MAX_CHUNKS];
static void **g_blocks[MAX_CHUNKS];
static int g_chunks, g_used;  // g_used: slots handed out in the newest chunk
static uint32_t *g_free;      // stack of freed slot indices (chunk * CHUNK_SLOTS + slot)
static int g_free_n, g_free_cap;

static int active(void)
{
    if (g_mode < 0) {
        const char *name = getprogname();
        g_mode = (name && strcmp(name, "Sky Go") == 0) || getenv("SKYGO_SHIM_FORCE") != NULL;
    }
    return g_mode;
}

static int add_chunk(void)
{
    if (g_chunks == MAX_CHUNKS) return 0;
    void *code = mmap(NULL, (size_t)SLOT * CHUNK_SLOTS, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (code == MAP_FAILED) return 0;
    void **blocks = calloc(CHUNK_SLOTS, sizeof *blocks);
    if (!blocks) { munmap(code, (size_t)SLOT * CHUNK_SLOTS); return 0; }
    g_code[g_chunks] = code;
    g_blocks[g_chunks] = blocks;
    g_chunks++;
    g_used = 0;
    return 1;
}

// Locate the slot for an IMP from this file; returns -1 if the IMP is not ours.
static long slot_of(IMP imp)
{
    for (int c = 0; c < g_chunks; c++) {
        uintptr_t off = (uintptr_t)imp - (uintptr_t)g_code[c];
        if (off < (uintptr_t)SLOT * CHUNK_SLOTS && off % SLOT == 0) return (long)c * CHUNK_SLOTS + (long)(off / SLOT);
    }
    return -1;
}

static void write_stub(unsigned char *p, void *block, int stret)
{
    // non-stret: mov %rdi,%rsi ; movabs $block,%rdi ; jmp *0x10(%rdi)
    // stret:     mov %rsi,%rdx ; movabs $block,%rsi ; jmp *0x10(%rsi)
    static const unsigned char head[2][5] = {{0x48, 0x89, 0xfe, 0x48, 0xbf}, {0x48, 0x89, 0xf2, 0x48, 0xbe}};
    static const unsigned char tail[2][3] = {{0xff, 0x67, 0x10}, {0xff, 0x66, 0x10}};
    memcpy(p, head[stret], 5);
    memcpy(p + 5, &block, 8);
    memcpy(p + 13, tail[stret], 3);
}

static IMP shim_imp_implementationWithBlock(id block)
{
    if (!active()) return imp_implementationWithBlock(block);
    void *copy = _Block_copy((const void *)block);
    const struct block_layout *b = copy;
    int stret = (b->flags & BLOCK_HAS_SIGNATURE) && (b->flags & BLOCK_USE_STRET);

    os_unfair_lock_lock(&g_lock);
    long idx = -1;
    if (g_free_n) idx = g_free[--g_free_n];
    else if ((g_chunks && g_used < CHUNK_SLOTS) || add_chunk()) idx = (long)(g_chunks - 1) * CHUNK_SLOTS + g_used++;
    IMP imp = NULL;
    if (idx >= 0) {
        unsigned char *p = g_code[idx / CHUNK_SLOTS] + (idx % CHUNK_SLOTS) * SLOT;
        g_blocks[idx / CHUNK_SLOTS][idx % CHUNK_SLOTS] = copy;
        write_stub(p, copy, stret);
        imp = (IMP)(void *)p;
    }
    os_unfair_lock_unlock(&g_lock);

    if (imp) return imp;
    _Block_release(copy);
    return imp_implementationWithBlock(block);
}

static id shim_imp_getBlock(IMP imp)
{
    if (!active()) return imp_getBlock(imp);
    os_unfair_lock_lock(&g_lock);
    long idx = slot_of(imp);
    void *b = idx >= 0 ? g_blocks[idx / CHUNK_SLOTS][idx % CHUNK_SLOTS] : NULL;
    os_unfair_lock_unlock(&g_lock);
    return idx >= 0 ? (id)b : imp_getBlock(imp);
}

static BOOL shim_imp_removeBlock(IMP imp)
{
    if (!active()) return imp_removeBlock(imp);
    os_unfair_lock_lock(&g_lock);
    long idx = slot_of(imp);
    void *b = NULL;
    if (idx >= 0) {
        b = g_blocks[idx / CHUNK_SLOTS][idx % CHUNK_SLOTS];
        g_blocks[idx / CHUNK_SLOTS][idx % CHUNK_SLOTS] = NULL;
        if (b && g_free_n == g_free_cap) {
            int cap = g_free_cap ? g_free_cap * 2 : 256;
            uint32_t *n = realloc(g_free, (size_t)cap * sizeof *n);
            if (n) { g_free = n; g_free_cap = cap; }
        }
        if (b && g_free_n < g_free_cap) g_free[g_free_n++] = (uint32_t)idx;
    }
    os_unfair_lock_unlock(&g_lock);
    if (idx < 0) return imp_removeBlock(imp);
    if (!b) return NO;
    _Block_release(b);
    return YES;
}

DYLD_INTERPOSE(shim_imp_implementationWithBlock, imp_implementationWithBlock)
DYLD_INTERPOSE(shim_imp_getBlock, imp_getBlock)
DYLD_INTERPOSE(shim_imp_removeBlock, imp_removeBlock)
