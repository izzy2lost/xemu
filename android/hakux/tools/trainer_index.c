/*
 * trainer_index — the index of the built-in trainers (android/app/src/main/
 * assets/hakux/trainers/index.tsv), made once on a desktop from the .etm and
 * .xbtf files, so the app lists a game's trainers without decoding x86 code.
 *
 * The parsing (nc_xcheat_load) and the build check (fit_cheat_builds) are
 * xbased's (https://github.com/crazyriddler/xbased, native/core/xcheat.c and
 * native/app/mod_fit.c, GPLv3 or later), copied as they are.
 *
 * Build (Zydis from FEX's External/zydis, built with cmake):
 *   cc -O2 -I<zydis>/include -I<zydis>/dependencies/zycore/include \
 *      trainer_index.c <build>/libZydis.a <build>/zycore/libZycore.a -o trainer_index
 * Run:  ./trainer_index <trainers dir> > index.tsv
 *
 * One line a file: path (relative), its title, its three title IDs (hex,
 * comma), the build times it checks (hex, comma; empty: it checks none),
 * then its options' labels, a tab between each.
 */
#include <Zydis/Zydis.h>
#include <dirent.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

#define NC_XCHEAT_MAX_OPTS 100

typedef struct NcXCheat {
    uint8_t *raw;               /* the file's bytes (an .xbtf's unscrambled) */
    uint8_t *data;              /* the cheat itself (an .xbtf's past its key and text) */
    uint32_t size;
    bool xbtf;
    uint32_t opts_off;          /* its options' states, a byte each (0 off, 1 on) */
    int nopts;
    char name[88];              /* its own title (its first text) */
    char labels[NC_XCHEAT_MAX_OPTS][88];
    uint32_t title_ids[3];
} NcXCheat;

void nc_xcheat_free(NcXCheat *x);

static bool ends_with(const char *s, const char *ext)
{
    const size_t n = strlen(s), e = strlen(ext);
    if (n < e) {
        return false;
    }
    for (size_t i = 0; i < e; i++) {
        char c = s[n - e + i];
        c = c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
        if (c != ext[i]) {
            return false;
        }
    }
    return true;
}

/* an .xbtf's bytes in the clear (the loader's own: its first dword XORed
 * with three of its bytes' sum times 0xFFFFFF, the rest with that dword's
 * low byte and a running subtrahend) */
static void unscramble(uint8_t *b, uint32_t n)
{
    const uint8_t s = (uint8_t)(b[0x27] + b[0x2F] + b[0x37]);
    wr32(b, rd32(b) ^ (uint32_t)s * 0xFFFFFFu);
    const uint8_t key = b[0];
    uint32_t sub = 0;
    for (uint32_t i = 4, left = n - 4; left; i++, left--) {
        b[i] ^= key;
        b[i] = (uint8_t)(b[i] - (uint8_t)sub);
        sub += 3 + left;
    }
}

/* a NUL-terminated string at off inside the cheat, at most n bytes */
static bool text_at(const NcXCheat *x, uint32_t off, char *out, size_t n)
{
    if (off >= x->size) {
        return false;
    }
    size_t i = 0;
    for (; i + 1 < n && off + i < x->size && x->data[off + i]; i++) {
        out[i] = (char)x->data[off + i];
    }
    out[i] = 0;
    return true;
}

bool nc_xcheat_load(const char *path, NcXCheat *x)
{
    memset(x, 0, sizeof(*x));
    FILE *f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    fseek(f, 0, SEEK_END);
    const long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len < 0x40 || len > 1 << 20) {
        fclose(f);
        return false;
    }
    x->raw = malloc((size_t)len + 1);
    if (!x->raw || fread(x->raw, 1, (size_t)len, f) != (size_t)len) {
        fclose(f);
        nc_xcheat_free(x);
        return false;
    }
    fclose(f);
    x->raw[len] = 0;
    x->xbtf = ends_with(path, ".xbtf");
    x->data = x->raw;
    x->size = (uint32_t)len;
    if (x->xbtf) {
        unscramble(x->raw, (uint32_t)len);
        const size_t key = strnlen((const char *)x->raw + 4, (size_t)len - 4);
        if (key < 7 || x->raw[4 + 6] != '-' || 4 + key + 1 >= (size_t)len) {
            nc_xcheat_free(x);
            return false;
        }
        const uint8_t *t = x->raw + 4 + key + 1;
        const size_t text = strnlen((const char *)t, (size_t)len - (size_t)(t - x->raw));
        x->data = (uint8_t *)t + text + 1;
        if (x->data + 0x1E > x->raw + len) {
            nc_xcheat_free(x);
            return false;
        }
        x->size = (uint32_t)(x->raw + len - x->data);
    }
    const uint32_t texts = rd32(x->data + 0x0E), ids = rd32(x->data + 0x12);
    x->opts_off = rd32(x->data + 0x0A);
    if (texts > x->size || x->opts_off >= texts || ids > x->size - 12) {   /* (not ids + 12: it wraps) */
        nc_xcheat_free(x);
        return false;
    }
    for (int i = 0; i < 3; i++) {
        x->title_ids[i] = rd32(x->data + ids + 4 * i);
    }
    /* the texts: its title, its credits, then the options' labels */
    const uint32_t most = texts - x->opts_off + 2;
    for (uint32_t i = 0; i < most && texts + 4 * i + 4 <= x->size; i++) {
        const uint32_t off = rd32(x->data + texts + 4 * i);
        if (!off) {
            break;
        }
        char s[88];
        if (!text_at(x, off, s, sizeof(s))) {
            nc_xcheat_free(x);
            return false;
        }
        if (i == 0) {
            snprintf(x->name, sizeof(x->name), "%s", s);
        } else if (i >= 2 && x->nopts < NC_XCHEAT_MAX_OPTS) {
            snprintf(x->labels[x->nopts++], sizeof(x->labels[0]), "%s", s);
        }
    }
    return true;
}

void nc_xcheat_free(NcXCheat *x)
{
    free(x->raw);
    memset(x, 0, sizeof(*x));
}


#define TIME_VA 0x00010114u     /* the XBE header's build time, where it loads */
#define SAVED_VA 0x00010148u    /* where the XOR-obscured ones keep the result */

typedef struct {
    ZydisDecodedInstruction in;
    ZydisDecodedOperand op[ZYDIS_MAX_OPERAND_COUNT];
} Insn;

static bool decode_at(const ZydisDecoder *dec, const uint8_t *b, uint32_t n, uint32_t at, Insn *i)
{
    return at < n && ZYAN_SUCCESS(ZydisDecoderDecodeFull(dec, b + at, n - at, &i->in, i->op));
}

static bool is_abs(const ZydisDecodedOperand *o, uint32_t va)
{
    return o->type == ZYDIS_OPERAND_TYPE_MEMORY && o->mem.base == ZYDIS_REGISTER_NONE &&
           o->mem.index == ZYDIS_REGISTER_NONE && (uint32_t)o->mem.disp.value == va;
}

static bool names_va(const Insn *i, uint32_t va)
{
    for (int k = 0; k < i->in.operand_count_visible; k++) {
        const ZydisDecodedOperand *o = &i->op[k];
        if (is_abs(o, va) || (o->type == ZYDIS_OPERAND_TYPE_IMMEDIATE && (uint32_t)o->imm.value.u == va)) {
            return true;
        }
    }
    return false;
}

/* a cmp of a 32-bit operand with an immediate: the immediate */
static bool cmp_imm(const Insn *i, uint32_t *imm)
{
    if (i->in.mnemonic != ZYDIS_MNEMONIC_CMP || i->in.operand_count_visible < 2 ||
        i->op[1].type != ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        return false;
    }
    *imm = (uint32_t)i->op[1].imm.value.u;
    return true;
}

static bool is_gpr32(ZydisRegister r)
{
    return r == ZYDIS_REGISTER_EAX || r == ZYDIS_REGISTER_EBX || r == ZYDIS_REGISTER_ECX || r == ZYDIS_REGISTER_EDX ||
           r == ZYDIS_REGISTER_ESI || r == ZYDIS_REGISTER_EDI || r == ZYDIS_REGISTER_EBP;
}

static bool plausible(uint32_t t)
{
    return t >= 0x3A000000u && t < 0x47000000u;     /* 2000 .. 2007 */
}

static void add_time(uint32_t t, uint32_t *times, int max, int *n)
{
    for (int i = 0; i < *n; i++) {
        if (times[i] == t) {
            return;
        }
    }
    if (*n < max) {
        times[(*n)++] = t;
    }
}

int fit_cheat_builds(const uint8_t *b, uint32_t size, uint32_t *times, int max, bool *checks)
{
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    int n = 0;
    bool found = false;
    /* plain: cmp dword [0x10114], K; or mov reg, [0x10114] (or its address)
     * and within three instructions a cmp of reg or [reg] with K */
    for (uint32_t k = 0; k + 4 <= size; k++) {
        if (rd32(b + k) != TIME_VA) {
            continue;
        }
        for (uint32_t back = 1; back < 8 && back <= k; back++) {
            Insn i0;
            if (!decode_at(&dec, b, size, k - back, &i0) || i0.in.length <= back || !names_va(&i0, TIME_VA)) {
                continue;
            }
            uint32_t imm;
            if (i0.in.mnemonic == ZYDIS_MNEMONIC_CMP && is_abs(&i0.op[0], TIME_VA) && i0.op[0].size == 32) {
                if (cmp_imm(&i0, &imm)) {
                    found = true;
                    if (plausible(imm)) {
                        add_time(imm, times, max, &n);
                    }
                }
                break;
            }
            if (i0.in.mnemonic != ZYDIS_MNEMONIC_MOV || i0.op[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
                !is_gpr32(i0.op[0].reg.value)) {
                continue;
            }
            const ZydisRegister reg = i0.op[0].reg.value;
            uint32_t at = k - back + i0.in.length;
            for (int j = 0; j < 3; j++) {
                Insn nx;
                if (!decode_at(&dec, b, size, at, &nx)) {
                    break;
                }
                at += nx.in.length;
                const ZydisDecodedOperand *o = &nx.op[0];
                const bool of_reg = (o->type == ZYDIS_OPERAND_TYPE_REGISTER && o->reg.value == reg) ||
                                    (o->type == ZYDIS_OPERAND_TYPE_MEMORY && o->size == 32 && o->mem.base == reg &&
                                     o->mem.index == ZYDIS_REGISTER_NONE && !o->mem.disp.value);
                if (nx.in.mnemonic == ZYDIS_MNEMONIC_CMP && of_reg) {
                    if (cmp_imm(&nx, &imm)) {
                        found = true;
                        if (plausible(imm)) {
                            add_time(imm, times, max, &n);
                        }
                    }
                    break;
                }
            }
            break;
        }
    }
    /* XOR-obscured: mov edi, 0x10114; lea esi, [ebp+A]; lea ecx, [ebp+B];
     * lea edx, [ebp+C]; sub ecx, esi; mov ebx, [0x10144]; shr ecx, 2; a loop
     * XORs the time with each dword of A..B XOR the dword at C; the last cmp
     * of [edi] or [0x10148] before the first conditional jump names what it
     * must come to (ebp: the file's start) */
    static const uint8_t head[5] = {0xBF, 0x14, 0x01, 0x01, 0x00};
    for (uint32_t k = 0; k + 43 <= size; k++) {
        if (memcmp(b + k, head, 5) || b[k + 5] != 0x8D || b[k + 6] != 0xB5 || b[k + 11] != 0x8D || b[k + 12] != 0x8D ||
            b[k + 17] != 0x8D || b[k + 18] != 0x95 || memcmp(b + k + 23, "\x2B\xCE\x8B\x1D\x44\x01\x01\x00\xC1\xE9\x02", 11)) {
            continue;
        }
        found = true;
        const uint32_t A = rd32(b + k + 7), B = rd32(b + k + 13), C = rd32(b + k + 19);
        if (B < A || B > size || C + 4 > size) {
            continue;
        }
        bool have_k = false;
        uint32_t K = 0, at = k + 34;
        const uint32_t stop = at + 96 < size ? at + 96 : size;
        Insn i;
        while (at < stop && ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, b + at, stop - at, &i.in, i.op))) {
            at += i.in.length;
            uint32_t imm;
            const ZydisDecodedOperand *o = &i.op[0];
            if (i.in.mnemonic == ZYDIS_MNEMONIC_CMP && o->type == ZYDIS_OPERAND_TYPE_MEMORY && o->size == 32 &&
                ((o->mem.base == ZYDIS_REGISTER_EDI && o->mem.index == ZYDIS_REGISTER_NONE && !o->mem.disp.value) ||
                 is_abs(o, SAVED_VA)) &&
                cmp_imm(&i, &imm)) {
                K = imm;
                have_k = true;
            }
            const ZydisMnemonic m = i.in.mnemonic;
            if (m == ZYDIS_MNEMONIC_RET || m == ZYDIS_MNEMONIC_JMP ||
                (i.in.meta.category == ZYDIS_CATEGORY_COND_BR && m != ZYDIS_MNEMONIC_LOOP &&
                 m != ZYDIS_MNEMONIC_LOOPE && m != ZYDIS_MNEMONIC_LOOPNE)) {
                break;
            }
        }
        if (!have_k) {
            continue;
        }
        uint32_t x = 0;
        for (uint32_t a = A; a + 4 <= B; a += 4) {
            x ^= rd32(b + a) ^ rd32(b + C);
        }
        if (plausible(K ^ x)) {
            add_time(K ^ x, times, max, &n);
        }
    }
    *checks = found;
    return n;
}

bool fit_cheat_for_build(const uint8_t *data, uint32_t size, uint32_t time)
{
    uint32_t t[32];
    bool checks;
    const int n = fit_cheat_builds(data, size, t, 32, &checks);
    for (int i = 0; i < n; i++) {
        if (t[i] == time) {
            return true;
        }
    }
    return n == 0;
}


static void clean(char *s)
{
    for (; *s; s++) {
        if (*s == '\t' || *s == '\n' || *s == '\r') {
            *s = ' ';
        }
    }
}

static void one(const char *root, const char *rel)
{
    char full[2048];
    snprintf(full, sizeof(full), "%s/%s", root, rel);
    NcXCheat x;
    if (!nc_xcheat_load(full, &x)) {
        fprintf(stderr, "skip %s: not a trainer\n", rel);
        return;
    }
    uint32_t t[32];
    bool checks;
    const int n = fit_cheat_builds(x.data, x.size, t, 32, &checks);
    clean(x.name);
    printf("%s\t%s\t%08X,%08X,%08X\t", rel, x.name, x.title_ids[0], x.title_ids[1], x.title_ids[2]);
    for (int i = 0; i < n; i++) {
        printf("%s%08X", i ? "," : "", t[i]);
    }
    for (int i = 0; i < x.nopts; i++) {
        clean(x.labels[i]);
        printf("\t%s", x.labels[i]);
    }
    printf("\n");
    nc_xcheat_free(&x);
}

static int cmp(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <trainers dir>\n", argv[0]);
        return 2;
    }
    char **all = NULL;
    size_t n = 0;
    DIR *top = opendir(argv[1]);
    if (!top) {
        perror(argv[1]);
        return 1;
    }
    struct dirent *d;
    while ((d = readdir(top))) {
        if (d->d_name[0] == '.') {
            continue;
        }
        char sub[2048];
        snprintf(sub, sizeof(sub), "%s/%s", argv[1], d->d_name);
        DIR *in = opendir(sub);
        if (!in) {
            continue;
        }
        struct dirent *e;
        while ((e = readdir(in))) {
            if (e->d_name[0] == '.') {
                continue;
            }
            all = realloc(all, (n + 1) * sizeof(*all));
            all[n] = malloc(strlen(d->d_name) + strlen(e->d_name) + 2);
            sprintf(all[n++], "%s/%s", d->d_name, e->d_name);
        }
        closedir(in);
    }
    closedir(top);
    qsort(all, n, sizeof(*all), cmp);
    for (size_t i = 0; i < n; i++) {
        one(argv[1], all[i]);
    }
    return 0;
}
