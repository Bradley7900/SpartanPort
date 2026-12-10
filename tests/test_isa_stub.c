/* isa_rewrite (src/isa_rewrite.c): the generated stubs run real patched code in an RWX region. */
#define _GNU_SOURCE   /* MAP_ANONYMOUS and REG_RIP under -std=c11 */
#include <assert.h>
#include <immintrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#endif
#include "isa_rewrite.h"

typedef uint64_t (ABI *Snippet)(uint64_t in, uint64_t *out);
enum { PAGE = 4096, S1 = 0x000, S2 = 0x040, S3 = 0x080, S4 = 0x0c0, S5 = 0x100 };

/* S1: mov qword [rsp-8], 0xdeadbeef ; mov ecx, edi ; blsr ecx, ecx ; mov rdx, [rsp-8] ; mov [rsi+8], rdx ;
 *     pushfq ; pop qword [rsi] ; mov eax, ecx ; ret     -> site blsr at +0x0b (5 bytes, JMP)
 *     (the red-zone slot is read before pushfq overwrites it; mov never touches flags) */
static const uint8_t S1_CODE[] = {0x48, 0xc7, 0x44, 0x24, 0xf8, 0xef, 0xbe, 0xad, 0xde, 0x89, 0xf9,
                                  0xc4, 0xe2, 0x70, 0xf3, 0xc9, 0x48, 0x8b, 0x54, 0x24, 0xf8, 0x48,
                                  0x89, 0x56, 0x08, 0x9c, 0x8f, 0x06, 0x89, 0xc8, 0xc3};
/* S2: mov ecx, esi ; movbe [rdi], ecx ; mov eax, ecx ; ret  -> site movbe at +2 (4 bytes) + relocated mov eax, ecx */
static const uint8_t S2_CODE[] = {0x89, 0xf1, 0x0f, 0x38, 0xf1, 0x0f, 0x89, 0xc8, 0xc3};
/* S3: mov ecx, edi ; blsr ecx, ecx ; blsr ecx, ecx ; mov eax, ecx ; ret  -> two adjacent JMP sites at +2, +7 */
static const uint8_t S3_CODE[] = {0x89, 0xf9, 0xc4, 0xe2, 0x70, 0xf3, 0xc9, 0xc4, 0xe2, 0x70, 0xf3, 0xc9, 0x89, 0xc8, 0xc3};
/* S4: lzcnt eax, edi ; ret  -> 4-byte site, mode INT3 (only patched here) */
static const uint8_t S4_CODE[] = {0xf3, 0x0f, 0xbd, 0xc7, 0xc3};
/* S5: lzcnt eax, edi ; 15 x nop ; ret  -> JMP_RELOCATE site with the longest relocated instruction */
static const uint8_t S5_CODE[] = {0xf3, 0x0f, 0xbd, 0xc7, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
                                  0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0xc3};
/* andn eax, ecx, edx */
static const uint8_t ANDN_CODE[] = {0xc4, 0xe2, 0x70, 0xf2, 0xc2};
enum { ANDN_AT = 0x0e0 };

static unsigned char *region, *image, *stubs;
static unsigned char pristine[PAGE];

static IsaSite site_at(uint64_t offset, uint8_t length, uint8_t kind, uint8_t mode, uint8_t dst, uint8_t src1) {
    IsaSite s;
    memset(&s, 0, sizeof s);
    s.offset = offset;
    s.length = length;
    s.kind = kind;
    s.width = 32;
    s.mode = mode;
    s.dst = dst;
    s.src1 = src1;
    s.src2 = ISA_NO_REG;
    s.mem_slot = ISA_MEM_NONE;
    s.base = ISA_NO_REG;
    s.index = ISA_NO_REG;
    memcpy(s.original, pristine + offset, length);
    return s;
}

static IsaTable *table_of(const IsaSite *sites, uint32_t count) {
    IsaTable *t = calloc(1, sizeof *t);
    t->sites = calloc(count, sizeof *sites);
    t->hits = calloc(count, sizeof *t->hits);
    memcpy(t->sites, sites, count * sizeof *sites);
    t->count = count;
    t->image_size = PAGE;
    return t;
}

/* S1-S4 sites, ascending. */
static IsaTable *snippet_table(void) {
    IsaSite sites[5];
    sites[0] = site_at(S1 + 0x0b, 5, ISA_BLSR, ISA_MODE_JMP, 1, 1);
    sites[1] = site_at(S2 + 2, 4, ISA_MOVBE_STORE, ISA_MODE_JMP_RELOCATE, ISA_NO_REG, 1);
    sites[1].mem_slot = ISA_MEM_DST;
    sites[1].base = 7;
    sites[1].scale = 1;
    sites[1].relocated_length = 2;
    memcpy(sites[1].relocated, pristine + S2 + 6, 2);
    sites[2] = site_at(S3 + 2, 5, ISA_BLSR, ISA_MODE_JMP, 1, 1);
    sites[3] = site_at(S3 + 7, 5, ISA_BLSR, ISA_MODE_JMP, 1, 1);
    sites[4] = site_at(S4, 4, ISA_LZCNT, ISA_MODE_INT3, 0, 7);
    return table_of(sites, 5);
}

static void reset_region(void) {
    memcpy(image, pristine, PAGE);
    memset(stubs, 0, 2 * PAGE);
}

static int32_t rel32_at(const unsigned char *at) {
    int32_t v;
    memcpy(&v, at, 4);
    return v;
}

static uint64_t native_blsr_flags(uint32_t in) {
    uint64_t flags;
    __asm__("blsrl %[v], %[v]\n\tleaq -128(%%rsp), %%rsp\n\tpushfq\n\tpopq %[f]\n\tleaq 128(%%rsp), %%rsp"
            : [v] "+r"(in), [f] "=r"(flags) : : "cc");
    return flags;
}

static void test_jmp_site(void) {
    reset_region();
    IsaTable *t = snippet_table();
    IsaReport r = isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    assert(r.rewritten == 5 && r.jmp == 3 && r.relocated == 1 && r.int3 == 1 && r.skipped == 0);
    assert(t->image == image && t->stubs == stubs);
    unsigned char *site = image + S1 + 0x0b;
    assert(site[0] == 0xe9 && site + 5 + rel32_at(site + 1) == stubs);
    static const uint8_t prologue[] = {0x48, 0x8d, 0xa4, 0x24, 0x00, 0xff, 0xff, 0xff};
    assert(memcmp(stubs, prologue, sizeof prologue) == 0);
    Snippet s1 = (Snippet)(void *)(image + S1);
    static const uint32_t inputs[] = {0, 1, 0xf0, 0x80000000};
    for (size_t i = 0; i < sizeof inputs / sizeof inputs[0]; i++) {
        uint64_t out[2] = {0, 0};
        uint64_t result = s1(inputs[i], out);
        assert(result == _blsr_u32(inputs[i]));
        assert(((out[0] ^ native_blsr_flags(inputs[i])) & isa_defined_flags(ISA_BLSR)) == 0);
        assert(out[1] == 0xffffffffdeadbeefull);
    }
    assert(s1(0xf0, (uint64_t[2]){0, 0}) == 0xe0);
    assert(t->hits[0] == 5);
}

static void test_relocated_site(void) {
    reset_region();
    IsaTable *t = snippet_table();
    isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    unsigned char *site = image + S2 + 2;
    assert(site[0] == 0xe9 && site + 5 + rel32_at(site + 1) == stubs + 1 * ISA_STUB_BYTES && site[5] == 0x90);
    uint32_t buffer = 0;
    Snippet s2 = (Snippet)(void *)(image + S2);
    uint64_t result = s2((uint64_t)(uintptr_t)&buffer, (uint64_t *)(uintptr_t)0x11223344);
    assert(buffer == 0x44332211 && result == 0x11223344);
}

static void test_adjacent_sites(void) {
    reset_region();
    IsaTable *t = snippet_table();
    isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    Snippet s3 = (Snippet)(void *)(image + S3);
    assert(s3(0xf0, NULL) == _blsr_u32(_blsr_u32(0xf0)));
    assert(s3(0xf0, NULL) == 0xc0);
}

#define XMM_LOAD(n) "movdqu " #n "*16(%%rbx), %%xmm" #n "\n\t"
#define XMM_STORE(n) "movdqu %%xmm" #n ", " #n "*16(%%rbx)\n\t"
#define XMM_ALL(op) op(0) op(1) op(2) op(3) op(4) op(5) op(6) op(7) op(8) op(9) op(10) op(11) op(12) op(13) op(14) op(15)

static void test_xmm_preserved(void) {
    reset_region();
    IsaTable *t = snippet_table();
    isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    unsigned char pattern[256], xmm[256];
    for (int i = 0; i < 256; i++) pattern[i] = (unsigned char)(i * 37 + 11);
    memcpy(xmm, pattern, sizeof xmm);
    uint64_t out[2] = {0, 0};
    uint64_t in = 0xf0, *out_ptr = out;
    void *fn = image + S1;
    /* The call steps over this function's red zone; rbx is preserved by the snippet. */
    __asm__ volatile(XMM_ALL(XMM_LOAD) "leaq -128(%%rsp), %%rsp\n\tcall *%%rax\n\tleaq 128(%%rsp), %%rsp\n\t"
                     XMM_ALL(XMM_STORE)
                     : "+a"(fn), "+D"(in), "+S"(out_ptr)
                     : "b"(xmm)
                     : "rcx", "rdx", "r8", "r9", "r10", "r11", "memory", "cc", "xmm0", "xmm1", "xmm2", "xmm3",
                       "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13",
                       "xmm14", "xmm15");
    assert((uint64_t)(uintptr_t)fn == 0xe0);
    assert(memcmp(xmm, pattern, sizeof xmm) == 0);
}

static void test_sets_filter(void) {
    reset_region();
    IsaTable *t = snippet_table();
    IsaReport r = isa_rewrite_apply(t, image, stubs, CPU_SET_LZCNT);
    assert(r.rewritten == 1 && r.int3 == 1);
    assert(image[S4] == 0xcc && memcmp(image + S4 + 1, pristine + S4 + 1, 3) == 0);
    assert(memcmp(image, pristine, S4) == 0 && memcmp(image + S4 + 1, pristine + S4 + 1, PAGE - S4 - 1) == 0);
}

static void test_skipped_when_bytes_differ(void) {
    reset_region();
    image[S1 + 0x0b + 4] = 0xc8;
    IsaTable *t = snippet_table();
    IsaReport r = isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    assert(r.skipped == 1 && r.rewritten == 4);
    static const uint8_t expected[] = {0xc4, 0xe2, 0x70, 0xf3, 0xc8};
    assert(memcmp(image + S1 + 0x0b, expected, 5) == 0);
}

static void test_table_mismatch(void) {
    static const uint8_t abc_sha256[32] = {0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
                                           0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
                                           0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad};
    IsaTable t;
    memset(&t, 0, sizeof t);
    t.image_size = 3;
    memcpy(t.sha256, abc_sha256, 32);
    assert(isa_table_matches(&t, (const unsigned char *)"abc", 3) == 0);
    assert(isa_table_matches(&t, (const unsigned char *)"abc", 2) != 0);
    assert(isa_table_matches(&t, (const unsigned char *)"abd", 3) != 0);
}

static void test_unsupported_blocks_apply(void) {
    reset_region();
    IsaSite sites[2];
    sites[0] = site_at(S1 + 0x0b, 5, ISA_BLSR, ISA_MODE_JMP, 1, 1);
    sites[1] = site_at(ANDN_AT, 5, ISA_ANDN, ISA_MODE_UNSUPPORTED, 0, 1);
    IsaTable *t = table_of(sites, 2);
    IsaReport r = isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    assert(r.unsupported_needed == 1 && r.rewritten == 0);
    assert(memcmp(image, pristine, PAGE) == 0);
    for (int i = 0; i < 2 * PAGE; i++) assert(stubs[i] == 0);
}

static void test_largest_stub_fits(void) {
    reset_region();
    IsaSite site = site_at(S5, 4, ISA_LZCNT, ISA_MODE_JMP_RELOCATE, 0, 7);
    site.relocated_length = 15;
    memcpy(site.relocated, pristine + S5 + 4, 15);
    IsaTable *t = table_of(&site, 1);
    IsaReport r = isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    assert(r.rewritten == 1 && r.relocated == 1 && r.skipped == 0);
    assert(stubs[0] == 0x48 && stubs[ISA_STUB_BYTES - 1] == 0);
    for (int i = 5; i < 19; i++) assert(image[S5 + i] == 0x90);
    Snippet s5 = (Snippet)(void *)(image + S5);
    assert(s5(0x00f00000, NULL) == _lzcnt_u32(0x00f00000));
    assert(s5(0, NULL) == 32);
}

static void test_table_load_fixture(const char *path) {
    IsaTable *t = isa_table_load(path);
    assert(t != NULL);
    assert(t->count == 6 && t->unsupported == 0);
    assert(t->sites[0].kind == ISA_BLSR);
    assert(t->sites[1].mode == ISA_MODE_JMP_RELOCATE);
    assert(t->sites[5].mode == ISA_MODE_INT3);
    assert(isa_stub_area_size(t) == 6 * 256);
    assert(isa_site_set(&t->sites[0]) == CPU_SET_BMI1);
    assert(isa_site_set(&t->sites[1]) == CPU_SET_MOVBE);
}

/* The probe's int3 handler (Task 7) in miniature: registers in, isa_rewrite_trap, registers out. */
static IsaTable *trap_table;

#ifdef _WIN32
static LONG WINAPI trap_handler(EXCEPTION_POINTERS *info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_BREAKPOINT) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT *c = info->ContextRecord;
    DWORD64 *gpr[16] = {&c->Rax, &c->Rcx, &c->Rdx, &c->Rbx, &c->Rsp, &c->Rbp, &c->Rsi, &c->Rdi,
                        &c->R8,  &c->R9,  &c->R10, &c->R11, &c->R12, &c->R13, &c->R14, &c->R15};
    IsaRegs regs;
    for (int i = 0; i < 16; i++) regs.gpr[i] = *gpr[i];
    regs.rflags = c->EFlags;
    uintptr_t rip;
    if (!isa_rewrite_trap(trap_table, (uintptr_t)info->ExceptionRecord->ExceptionAddress, &regs, &rip))
        return EXCEPTION_CONTINUE_SEARCH;
    for (int i = 0; i < 16; i++) *gpr[i] = regs.gpr[i];
    c->EFlags = (DWORD)regs.rflags;
    c->Rip = rip;
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void install_trap_handler(void) { assert(AddVectoredExceptionHandler(1, trap_handler) != NULL); }
#else
static void trap_handler(int sig, siginfo_t *info, void *context) {
    (void)sig;
    (void)info;
    ucontext_t *uc = context;
    greg_t *g = uc->uc_mcontext.gregs;
    static const int index[16] = {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
                                  REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
    IsaRegs regs;
    for (int i = 0; i < 16; i++) regs.gpr[i] = (uint64_t)g[index[i]];
    regs.rflags = (uint64_t)g[REG_EFL];
    uintptr_t rip;
    if (!isa_rewrite_trap(trap_table, (uintptr_t)g[REG_RIP] - 1, &regs, &rip)) abort();
    for (int i = 0; i < 16; i++) g[index[i]] = (greg_t)regs.gpr[i];
    g[REG_EFL] = (greg_t)regs.rflags;
    g[REG_RIP] = (greg_t)rip;
}

static void install_trap_handler(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = trap_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    assert(sigaction(SIGTRAP, &sa, NULL) == 0);
}
#endif

static void test_int3_site_via_handler(void) {
    reset_region();
    IsaTable *t = snippet_table();
    isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    assert(image[S4] == 0xcc);
    trap_table = t;
    install_trap_handler();
    Snippet s4 = (Snippet)(void *)(image + S4);
    assert(s4(0x1000, NULL) == 19 && _lzcnt_u32(0x1000) == 19);
    assert(t->hits[4] == 1);
}

static void test_trap_unknown_address(void) {
    reset_region();
    IsaTable *t = snippet_table();
    isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    IsaRegs regs, before;
    for (int i = 0; i < 16; i++) regs.gpr[i] = 0x1111111111111111ull * (uint64_t)(i + 1);
    regs.rflags = 0x202;
    before = regs;
    uintptr_t rip = 0x1234;
    assert(isa_rewrite_trap(t, (uintptr_t)image + 0x3ff, &regs, &rip) == 0);
    assert(memcmp(&regs, &before, sizeof regs) == 0 && rip == 0x1234);
    assert(isa_rewrite_trap(NULL, (uintptr_t)image + S4, &regs, &rip) == 0);
}

static void test_site_of_stub(void) {
    reset_region();
    IsaTable *t = snippet_table();
    isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    assert(isa_rewrite_site_of_stub(t, (uintptr_t)stubs + 256 + 10) == 1);
    assert(isa_rewrite_site_of_stub(t, (uintptr_t)stubs - 1) == -1);
    assert(isa_rewrite_site_of_stub(t, (uintptr_t)stubs + t->count * 256) == -1);
}

static void test_report_top_sites(void) {
    static const uint8_t kinds[4] = {ISA_BLSR, ISA_MOVBE_LOAD, ISA_LZCNT, ISA_BEXTR};
    IsaSite sites[4];
    memset(sites, 0, sizeof sites);
    for (int i = 0; i < 4; i++) {
        sites[i].offset = 0x10 * (uint64_t)(i + 1);
        sites[i].kind = kinds[i];
    }
    uint64_t hits[4] = {5, 0, 7, 1};
    IsaTable t;
    memset(&t, 0, sizeof t);
    t.sites = sites;
    t.hits = hits;
    t.count = 4;
    FILE *f = tmpfile();
    assert(f != NULL);
    isa_rewrite_report(&t, f);
    rewind(f);
    char text[256];
    size_t n = fread(text, 1, sizeof text - 1, f);
    text[n] = 0;
    fclose(f);
    assert(strcmp(text, "ISA: most executed sites:\n  0x30 lzcnt 7\n  0x10 blsr 5\n  0x40 bextr 1\n") == 0);
}

/* The instruction after a JMP_RELOCATE site changed (a patch or hook): the site falls back to int3,
 * so the changed instruction runs instead of the table's copy. */
static void test_relocated_next_changed(void) {
    reset_region();
    image[S2 + 6] = 0x31;   /* mov eax, ecx -> xor eax, eax */
    image[S2 + 7] = 0xc0;
    IsaTable *t = snippet_table();
    IsaReport r = isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    assert(r.rewritten == 5 && r.jmp == 3 && r.relocated == 0 && r.int3 == 2 && r.skipped == 0);
    assert(t->sites[1].mode == ISA_MODE_INT3);
    assert(image[S2 + 2] == 0xcc && memcmp(image + S2 + 3, pristine + S2 + 3, 3) == 0);
    assert(image[S2 + 6] == 0x31 && image[S2 + 7] == 0xc0);
    trap_table = t;
    install_trap_handler();
    uint32_t buffer = 0;
    Snippet s2 = (Snippet)(void *)(image + S2);
    uint64_t result = s2((uint64_t)(uintptr_t)&buffer, (uint64_t *)(uintptr_t)0x11223344);
    assert(buffer == 0x44332211 && result == 0);
    assert(t->hits[1] == 1);
}

/* A copy of the fixture, `size` bytes long, with byte `at` set to `value`, must not load. */
static void expect_rejected(const unsigned char *fixture, long size, long at, unsigned char value) {
    const char *dir = getenv("TMPDIR");
    if (!dir) dir = getenv("TEMP");
    if (!dir) dir = "/tmp";
    char path[512];
    snprintf(path, sizeof path, "%s/spartanport-isa-stub-test.bin", dir);
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    for (long i = 0; i < size; i++) fputc(i == at ? value : fixture[i], f);
    assert(fclose(f) == 0);
    assert(isa_table_load(path) == NULL);
    remove(path);
}

enum { RECORD0 = 64, RECORD1 = 128, R_LENGTH = 8, R_WIDTH = 10, R_MODE = 11, R_DST = 12, R_MEM_SLOT = 15,
       R_BASE = 16, R_SCALE = 18 };

/* Last: each rejection prints one "ISA: ..." line on stderr. */
static void test_table_load_rejects(const char *path) {
    unsigned char fixture[64 + 6 * 64 + 1];
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    long size = (long)fread(fixture, 1, sizeof fixture - 1, f);
    assert(size == (long)sizeof fixture - 1 && fgetc(f) == EOF);
    fclose(f);
    fixture[size] = 0;
    assert(fixture[RECORD0 + R_MODE] == ISA_MODE_JMP && fixture[RECORD0 + R_LENGTH] == 5);
    assert(fixture[RECORD1 + R_MEM_SLOT] == ISA_MEM_DST && fixture[RECORD1 + R_SCALE] == 1);
    expect_rejected(fixture, size, 0, 'X');                                /* magic */
    expect_rejected(fixture, size + 1, -1, 0);                             /* file size */
    expect_rejected(fixture, size - 1, -1, 0);
    expect_rejected(fixture, size, RECORD1, fixture[RECORD0]);             /* offsets not ascending */
    expect_rejected(fixture, size, RECORD0 + R_DST, 16);                   /* register 16 */
    expect_rejected(fixture, size, RECORD1 + R_BASE, 16);
    expect_rejected(fixture, size, RECORD0 + R_WIDTH, 8);                  /* width 8 */
    expect_rejected(fixture, size, RECORD1 + R_SCALE, 3);                  /* scale 3 */
    expect_rejected(fixture, size, RECORD0 + R_MODE, ISA_MODE_INT3);       /* 5-byte int3 */
}

/* ---- inline (fast) stubs against the real instruction ----
 * isa_test_run loads all 15 registers (not rsp) from in[], calls fn and stores them plus rflags to
 * out[0..15], out[16]. The native form of each instruction and its patched copy run on the same
 * inputs; every register and the defined flags must agree. */
void ABI isa_test_run(const uint64_t *in, uint64_t *out, void *fn);
__asm__(".text\n.globl isa_test_run\nisa_test_run:\n"
        "push %rbx\npush %rbp\npush %r12\npush %r13\npush %r14\npush %r15\n"
        "push %rsi\npush %rdx\n"
        "mov %rdi, %rax\n"
        "mov 8(%rax), %rcx\nmov 16(%rax), %rdx\nmov 24(%rax), %rbx\nmov 40(%rax), %rbp\n"
        "mov 48(%rax), %rsi\nmov 56(%rax), %rdi\nmov 64(%rax), %r8\nmov 72(%rax), %r9\n"
        "mov 80(%rax), %r10\nmov 88(%rax), %r11\nmov 96(%rax), %r12\nmov 104(%rax), %r13\n"
        "mov 112(%rax), %r14\nmov 120(%rax), %r15\nmov (%rax), %rax\n"
        "lea -256(%rsp), %rsp\ncall *256(%rsp)\nlea 256(%rsp), %rsp\n"
        "pushfq\npush %rax\n"
        "mov 24(%rsp), %rax\n"
        "mov %rcx, 8(%rax)\nmov %rdx, 16(%rax)\nmov %rbx, 24(%rax)\nmov %rbp, 40(%rax)\n"
        "mov %rsi, 48(%rax)\nmov %rdi, 56(%rax)\nmov %r8, 64(%rax)\nmov %r9, 72(%rax)\n"
        "mov %r10, 80(%rax)\nmov %r11, 88(%rax)\nmov %r12, 96(%rax)\nmov %r13, 104(%rax)\n"
        "mov %r14, 112(%rax)\nmov %r15, 120(%rax)\n"
        "pop %rcx\nmov %rcx, (%rax)\npop %rcx\nmov %rcx, 128(%rax)\n"
        "add $16, %rsp\n"
        "pop %r15\npop %r14\npop %r13\npop %r12\npop %rbp\npop %rbx\nret\n");

/* VEX.LZ.0F38 op with modrm.reg = reg_field, vvvv = v, rm = rm; 5 bytes. */
static size_t vex_bytes(uint8_t *b, int w64, uint8_t op, int reg_field, int v, int rm) {
    b[0] = 0xc4;
    b[1] = (uint8_t)((reg_field & 8 ? 0 : 0x80) | 0x40 | (rm & 8 ? 0 : 0x20) | 0x02);
    b[2] = (uint8_t)((w64 ? 0x80 : 0) | (~v & 15) << 3);
    b[3] = op;
    b[4] = (uint8_t)(0xc0 | (reg_field & 7) << 3 | (rm & 7));
    return 5;
}

/* The instruction bytes for a register-form site; 5 bytes each (lzcnt/tzcnt carry a REX). */
static size_t encode_site(uint8_t *b, uint8_t kind, int w64, int dst, int a, int c) {
    switch (kind) {
    case ISA_ANDN: return vex_bytes(b, w64, 0xf2, dst, a, c);
    case ISA_BEXTR: return vex_bytes(b, w64, 0xf7, dst, c, a);
    case ISA_BLSR: return vex_bytes(b, w64, 0xf3, 1, dst, a);
    case ISA_BLSMSK: return vex_bytes(b, w64, 0xf3, 2, dst, a);
    case ISA_BLSI: return vex_bytes(b, w64, 0xf3, 3, dst, a);
    default:
        b[0] = 0xf3;
        b[1] = (uint8_t)(0x40 | (w64 ? 8 : 0) | (dst & 8 ? 4 : 0) | (a & 8 ? 1 : 0));
        b[2] = 0x0f;
        b[3] = kind == ISA_LZCNT ? 0xbd : 0xbc;
        b[4] = (uint8_t)(0xc0 | (dst & 7) << 3 | (a & 7));
        return 5;
    }
}

static uint64_t rng_state = 0x9e3779b97f4a7c15ull;
static uint64_t rng(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}
static uint64_t interesting(void) {
    switch (rng() % 8) {
    case 0: return 0;
    case 1: return 1ull << (rng() % 64);
    case 2: return ~0ull;
    case 3: return rng() & 0xffffffffull;
    case 4: return (rng() % 72) | (rng() % 72) << 8 | rng() << 16;   /* bextr controls, start/len past the width */
    case 5: return 0x80000000ull;
    default: return rng();
    }
}

static int fast_cases, fast_checked;

static void check_fast_site(uint8_t kind, int w64, int dst, int a, int c) {
    enum { NATIVE = 0x300, PATCHED = 0x200 };
    reset_region();
    uint8_t code[8];
    size_t n = encode_site(code, kind, w64, dst, a, c);
    memcpy(image + NATIVE, code, n);
    image[NATIVE + n] = 0xc3;
    memcpy(image + PATCHED, code, n);
    image[PATCHED + n] = 0xc3;
    IsaSite s;
    memset(&s, 0, sizeof s);
    s.offset = PATCHED;
    s.length = (uint8_t)n;
    s.kind = kind;
    s.width = w64 ? 64 : 32;
    s.mode = ISA_MODE_JMP;
    s.dst = (uint8_t)dst;
    s.src1 = (uint8_t)a;
    s.src2 = kind == ISA_ANDN || kind == ISA_BEXTR ? (uint8_t)c : ISA_NO_REG;
    s.mem_slot = ISA_MEM_NONE;
    s.base = s.index = ISA_NO_REG;
    memcpy(s.original, code, n);
    assert(isa_site_fast(&s));
    IsaTable *t = table_of(&s, 1);
    IsaReport r = isa_rewrite_apply(t, image, stubs, 0xffffffffu);
    assert(r.rewritten == 1 && r.fast == 1);
    uint64_t defined = isa_defined_flags(kind);
    for (int round = 0; round < 64; round++) {
        uint64_t in[16], want[17], got[17];
        for (int i = 0; i < 16; i++) in[i] = interesting();
        isa_test_run(in, want, image + NATIVE);
        isa_test_run(in, got, image + PATCHED);
        for (int i = 0; i < 16; i++) {
            if (i == 4) continue;
            if (want[i] != got[i]) {
                fprintf(stderr, "fast %s w%d dst %d a %d c %d: r%d want %llx got %llx (a %llx c %llx)\n",
                        isa_kind_name(kind), w64 ? 64 : 32, dst, a, c, i, (unsigned long long)want[i],
                        (unsigned long long)got[i], (unsigned long long)in[a], (unsigned long long)in[c]);
                abort();
            }
        }
        if ((want[16] ^ got[16]) & defined) {
            fprintf(stderr, "fast %s w%d dst %d a %d c %d: flags want %llx got %llx (a %llx c %llx)\n",
                    isa_kind_name(kind), w64 ? 64 : 32, dst, a, c, (unsigned long long)want[16],
                    (unsigned long long)got[16], (unsigned long long)in[a], (unsigned long long)in[c]);
            abort();
        }
        fast_checked++;
    }
    assert(t->hits[0] == 64);
    fast_cases++;
}

static void test_fast_stubs(void) {
    static const uint8_t kinds[] = {ISA_BLSR, ISA_BLSI, ISA_BLSMSK, ISA_ANDN, ISA_BEXTR, ISA_LZCNT, ISA_TZCNT};
    static const int regs[] = {0, 1, 2, 3, 5, 6, 7, 8, 11, 12, 13, 15};
    enum { NREGS = sizeof regs / sizeof regs[0] };
    for (size_t k = 0; k < sizeof kinds; k++)
        for (int w64 = 0; w64 < 2; w64++)
            for (int d = 0; d < NREGS; d++)
                for (int a = 0; a < NREGS; a++)
                    for (int c = 0; c < NREGS; c += (kinds[k] == ISA_ANDN || kinds[k] == ISA_BEXTR) ? 1 : NREGS)
                        check_fast_site(kinds[k], w64, regs[d], regs[a], regs[c]);
    printf("inline stubs: %d sites, %d runs match the real instructions\n", fast_cases, fast_checked);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: isa-stub-test tests/data/isa_fixture.bin\n");
        return 2;
    }
#ifdef _WIN32
    region = VirtualAlloc(NULL, 3 * PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    assert(region != NULL);
#else
    region = mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(region != MAP_FAILED);
#endif
    image = region;
    stubs = region + PAGE;
    memset(pristine, 0xcc, sizeof pristine);
    memcpy(pristine + S1, S1_CODE, sizeof S1_CODE);
    memcpy(pristine + S2, S2_CODE, sizeof S2_CODE);
    memcpy(pristine + S3, S3_CODE, sizeof S3_CODE);
    memcpy(pristine + S4, S4_CODE, sizeof S4_CODE);
    memcpy(pristine + S5, S5_CODE, sizeof S5_CODE);
    memcpy(pristine + ANDN_AT, ANDN_CODE, sizeof ANDN_CODE);
    test_jmp_site();
    test_relocated_site();
    test_adjacent_sites();
    test_xmm_preserved();
    test_sets_filter();
    test_skipped_when_bytes_differ();
    test_table_mismatch();
    test_unsupported_blocks_apply();
    test_largest_stub_fits();
    test_table_load_fixture(argv[1]);
    test_int3_site_via_handler();
    test_trap_unknown_address();
    test_site_of_stub();
    test_report_top_sites();
    test_relocated_next_changed();
    test_fast_stubs();
    test_table_load_rejects(argv[1]);
    puts("isa-stub-test ok");
    return 0;
}
