/*
 * symbols.c - address -> function name.
 *
 * Three steps, each tied to a lecture:
 *
 *  1. Which FILE is the address in?      read /proc/<pid>/maps     [L4, L6]
 *  2. Where is it INSIDE that file?      undo the load relocation  [L2]
 *  3. Which FUNCTION covers that place?  binary search the ELF
 *                                        symbol table (.symtab)    [L3]
 */
#define _GNU_SOURCE
#include "symbols.h"
#include "util.h"

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* Part A: reading one ELF file with mmap                              */
/* ------------------------------------------------------------------ */

static int cmp_sym(const void *a, const void *b)
{
    const Sym *x = a, *y = b;
    if (x->start < y->start) return -1;
    if (x->start > y->start) return 1;
    return 0;
}

/* Bounds check: is [off, off+len) inside the mapped file? A broken or
 * hostile ELF file must never make us read past the end of the mapping
 * (that would be a buffer over-read, [L4] "common memory bugs"). */
static int in_file(const Module *m, uint64_t off, uint64_t len)
{
    return off <= m->map_len && len <= m->map_len - off;
}

/* Read the PT_LOAD program headers: they say which part of the file
 * the loader copies to which (link-time) address. */
static void read_load_segments(Module *m, const Elf64_Ehdr *eh)
{
    if (!in_file(m, eh->e_phoff, (uint64_t)eh->e_phnum * sizeof(Elf64_Phdr)))
        return;
    const Elf64_Phdr *ph = (const Elf64_Phdr *)((char *)m->map + eh->e_phoff);

    m->load_off    = xcalloc(eh->e_phnum, sizeof(uint64_t));
    m->load_vaddr  = xcalloc(eh->e_phnum, sizeof(uint64_t));
    m->load_filesz = xcalloc(eh->e_phnum, sizeof(uint64_t));
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD)
            continue;
        m->load_off[m->nloads]    = ph[i].p_offset;
        m->load_vaddr[m->nloads]  = ph[i].p_vaddr;
        m->load_filesz[m->nloads] = ph[i].p_filesz;
        m->nloads++;
    }
}

/* Find the symbol table section and copy every FUNCTION symbol into
 * m->syms. Names are not copied: they point into the mmapped file. */
static void read_symbols(Module *m, const Elf64_Ehdr *eh)
{
    if (eh->e_shentsize != sizeof(Elf64_Shdr) ||
        !in_file(m, eh->e_shoff, (uint64_t)eh->e_shnum * sizeof(Elf64_Shdr)))
        return;
    const Elf64_Shdr *sh = (const Elf64_Shdr *)((char *)m->map + eh->e_shoff);

    /* Prefer the full table (.symtab). A "stripped" binary only keeps
     * .dynsym (the exported names that the dynamic linker needs). */
    const Elf64_Shdr *symsec = NULL;
    for (int i = 0; i < eh->e_shnum; i++)
        if (sh[i].sh_type == SHT_SYMTAB) symsec = &sh[i];
    if (symsec == NULL)
        for (int i = 0; i < eh->e_shnum; i++)
            if (sh[i].sh_type == SHT_DYNSYM) symsec = &sh[i];
    if (symsec == NULL || symsec->sh_link >= eh->e_shnum ||
        symsec->sh_entsize != sizeof(Elf64_Sym))
        return;

    const Elf64_Shdr *strsec = &sh[symsec->sh_link];   /* the string table */
    if (!in_file(m, symsec->sh_offset, symsec->sh_size) ||
        !in_file(m, strsec->sh_offset, strsec->sh_size))
        return;

    const Elf64_Sym *sym = (const Elf64_Sym *)((char *)m->map + symsec->sh_offset);
    const char *strtab = (const char *)m->map + strsec->sh_offset;
    size_t count = symsec->sh_size / sizeof(Elf64_Sym);

    m->syms = xcalloc(count, sizeof(Sym));
    for (size_t i = 0; i < count; i++) {
        int type = ELF64_ST_TYPE(sym[i].st_info);
        if (type != STT_FUNC && type != STT_GNU_IFUNC)
            continue;                         /* only functions */
        if (sym[i].st_shndx == SHN_UNDEF || sym[i].st_value == 0)
            continue;                         /* imported, not defined here */
        if (sym[i].st_name >= strsec->sh_size)
            continue;                         /* broken name offset */
        const char *name = strtab + sym[i].st_name;
        /* The name must end with NUL inside the string table. */
        if (memchr(name, '\0', strsec->sh_size - sym[i].st_name) == NULL)
            continue;

        Sym *s = &m->syms[m->nsyms++];
        s->start = sym[i].st_value;
        s->end   = sym[i].st_value + sym[i].st_size;
        s->name  = name;
    }

    /* Sort by address so we can binary search later: O(log n). */
    qsort(m->syms, m->nsyms, sizeof(Sym), cmp_sym);

    /* Some symbols have size 0 (hand-written assembly). Let them extend
     * to the next symbol, and drop duplicates (aliases at one address). */
    size_t out = 0;
    for (size_t i = 0; i < m->nsyms; i++) {
        if (out > 0 && m->syms[out - 1].start == m->syms[i].start)
            continue;
        m->syms[out++] = m->syms[i];
    }
    m->nsyms = out;
    for (size_t i = 0; i < m->nsyms; i++)
        if (m->syms[i].end == m->syms[i].start)
            m->syms[i].end = (i + 1 < m->nsyms) ? m->syms[i + 1].start
                                                : m->syms[i].start + 1;
}

static Module *load_module(const char *path)
{
    Module *m = xcalloc(1, sizeof(Module));
    m->path = xstrdup(path);
    const char *slash = strrchr(path, '/');
    m->short_name = xstrdup(slash ? slash + 1 : path);

    /* open -> check -> use -> close  [L6] */
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return m;               /* e.g. "(deleted)" file: no symbols */

    struct stat sb;
    if (fstat(fd, &sb) < 0 || sb.st_size < (off_t)sizeof(Elf64_Ehdr)) {
        close(fd);
        return m;
    }

    /* [L4] File-backed mmap: "map a file and read it like an array".
     * PROT_READ + MAP_PRIVATE: read-only, our own private view. */
    void *p = mmap(NULL, (size_t)sb.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    /* The mapping stays valid after close(): it holds its own reference. */
    close(fd);
    if (p == MAP_FAILED)        /* check MAP_FAILED, not NULL [L4] */
        return m;
    m->map = p;
    m->map_len = (size_t)sb.st_size;

    const Elf64_Ehdr *eh = p;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 ||
        eh->e_ident[EI_CLASS] != ELFCLASS64)
        return m;               /* not a 64-bit ELF file */

    read_load_segments(m, eh);
    read_symbols(m, eh);
    return m;
}

static void free_module(Module *m)
{
    if (m->map)
        munmap(m->map, m->map_len);
    free(m->syms);
    free(m->load_off);
    free(m->load_vaddr);
    free(m->load_filesz);
    free(m->path);
    free(m->short_name);
    free(m);
}

/* Look in the cache first: libc is mapped several times (one line per
 * segment) but we parse it only once. */
static Module *get_module(SymbolTable *st, const char *path)
{
    for (size_t i = 0; i < st->nmods; i++)
        if (strcmp(st->mods[i]->path, path) == 0)
            return st->mods[i];
    Module *m = load_module(path);
    st->mods = xrealloc(st->mods, (st->nmods + 1) * sizeof(Module *));
    st->mods[st->nmods++] = m;
    return m;
}

/* ------------------------------------------------------------------ */
/* Part B: /proc/<pid>/maps                                            */
/* ------------------------------------------------------------------ */

void symtab_init(SymbolTable *st, pid_t pid)
{
    memset(st, 0, sizeof *st);
    st->pid = pid;
}

static void free_maps(SymbolTable *st)
{
    for (size_t i = 0; i < st->nmaps; i++)
        free(st->maps[i].label);
    free(st->maps);
    st->maps = NULL;
    st->nmaps = 0;
}

/*
 * A line of /proc/<pid>/maps looks like:
 *
 *   55d3a1c01000-55d3a1c02000 r-xp 00001000 08:01 1234  /home/u/hot
 *   start        end          perm offset   dev   inode path
 *
 * "x" in perm = executable = code. Only code addresses can be a PC or a
 * return address, so we keep only those lines.
 */
int symtab_refresh(SymbolTable *st)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/maps", (int)st->pid);

    /* Here we use stdio (FILE *, getline): it buffers for us and gives
     * us whole lines, which is exactly what we need for a text file [L7]. */
    FILE *f = fopen(path, "re");
    if (f == NULL)
        return -1;

    free_maps(st);
    st->last_refresh_ns = now_ns();

    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) > 0) {
        uint64_t start, end, offset;
        char perm[5];
        int pos = 0;
        if (sscanf(line, "%" SCNx64 "-%" SCNx64 " %4s %" SCNx64 " %*s %*s %n",
                   &start, &end, perm, &offset, &pos) < 4)
            continue;
        if (perm[2] != 'x')
            continue;                               /* not code */

        char *name = line + pos;
        name[strcspn(name, "\n")] = '\0';

        Mapping mp = { .start = start, .end = end, .offset = offset };
        if (name[0] == '/')
            mp.mod = get_module(st, name);          /* a real file */
        else
            mp.label = xstrdup(name[0] ? name : "[anon]");  /* [vdso] ... */

        st->maps = xrealloc(st->maps, (st->nmaps + 1) * sizeof(Mapping));
        st->maps[st->nmaps++] = mp;
    }
    free(line);
    fclose(f);
    return 0;
}

/* Binary search: the maps file is already sorted by address. */
static Mapping *find_mapping(SymbolTable *st, uint64_t addr)
{
    size_t lo = 0, hi = st->nmaps;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (addr < st->maps[mid].start)
            hi = mid;
        else if (addr >= st->maps[mid].end)
            lo = mid + 1;
        else
            return &st->maps[mid];
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Part C: address -> name                                             */
/* ------------------------------------------------------------------ */

/*
 * [L2] Loader "relocation": the program was LINKED assuming function f
 * lives at address 0x1189, but the loader put the file at a random base
 * (ASLR), so at run time f lives at 0x55d3a1c01189. We undo that:
 *
 *   file_offset = runtime_addr - mapping.start + mapping.offset
 *   link_addr   = file_offset  - segment.p_offset + segment.p_vaddr
 *
 * The same formula works for the program (PIE or not) and for libraries.
 */
static int to_link_addr(const Module *m, const Mapping *mp, uint64_t addr,
                        uint64_t *out)
{
    uint64_t file_off = addr - mp->start + mp->offset;
    for (size_t i = 0; i < m->nloads; i++) {
        if (file_off >= m->load_off[i] &&
            file_off < m->load_off[i] + m->load_filesz[i]) {
            *out = file_off - m->load_off[i] + m->load_vaddr[i];
            return 0;
        }
    }
    return -1;
}

static const Sym *find_sym(const Module *m, uint64_t a)
{
    size_t lo = 0, hi = m->nsyms;
    while (lo < hi) {                      /* binary search, O(log n) */
        size_t mid = lo + (hi - lo) / 2;
        if (a < m->syms[mid].start)
            hi = mid;
        else if (a >= m->syms[mid].end)
            lo = mid + 1;
        else
            return &m->syms[mid];
    }
    return NULL;
}

uint64_t symtab_func_start(SymbolTable *st, uint64_t addr)
{
    Mapping *mp = find_mapping(st, addr);
    uint64_t link_addr;
    if (mp == NULL || mp->mod == NULL ||
        to_link_addr(mp->mod, mp, addr, &link_addr) < 0)
        return 0;
    const Sym *s = find_sym(mp->mod, link_addr);
    if (s == NULL)
        return 0;
    /* Same relocation as above, run backwards: shift the link-time start
     * by the distance between run-time and link-time addresses. */
    return addr - (link_addr - s->start);
}

void symtab_resolve(SymbolTable *st, uint64_t addr, char *out, size_t outlen)
{
    Mapping *mp = find_mapping(st, addr);

    /* Unknown address? The program may have loaded a library since we
     * last looked: right after exec only the program and the dynamic
     * loader (ld.so) are mapped; libc arrives a moment later (and dlopen
     * can add more at any time). So re-read the maps, but at most every
     * 2 ms, so a garbage address cannot make us re-read them constantly. */
    if (mp == NULL && now_ns() - st->last_refresh_ns > 2000000ull) {
        symtab_refresh(st);
        mp = find_mapping(st, addr);
    }
    if (mp == NULL) {
        snprintf(out, outlen, "[unknown]");
        return;
    }
    if (mp->mod == NULL) {
        snprintf(out, outlen, "%s", mp->label);
        return;
    }

    uint64_t link_addr;
    const Sym *s = NULL;
    if (to_link_addr(mp->mod, mp, addr, &link_addr) == 0)
        s = find_sym(mp->mod, link_addr);

    if (s != NULL)
        snprintf(out, outlen, "%s", s->name);
    else
        snprintf(out, outlen, "[%s]", mp->mod->short_name);
}

void symtab_free(SymbolTable *st)
{
    free_maps(st);
    for (size_t i = 0; i < st->nmods; i++)
        free_module(st->mods[i]);
    free(st->mods);
    st->mods = NULL;
    st->nmods = 0;
}
