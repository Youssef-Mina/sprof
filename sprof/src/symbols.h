/*
 * symbols.h - turn a raw address (e.g. 0x55d3a1c0119a) into a function
 * name (e.g. "multiply").
 *
 * Lecture links:
 *   [L4] virtual memory: every process has its own address space, which we
 *        read from /proc/<pid>/maps.
 *   [L4] mmap: we map each ELF file and read it "like an array".
 *   [L2] loader relocation: a program built to start at one address may be
 *        loaded at another, so addresses must be translated.
 *   [L3] symbol table: the compiler/linker keep a table of function names.
 */
#ifndef SPROF_SYMBOLS_H
#define SPROF_SYMBOLS_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* One function from an ELF symbol table. */
typedef struct {
    uint64_t start;      /* link-time address (st_value)          */
    uint64_t end;        /* start + size                          */
    const char *name;    /* points INSIDE the mmapped ELF file    */
} Sym;

/* One ELF file (the program itself or a shared library). */
typedef struct {
    char *path;
    char *short_name;    /* "libc.so.6" from "/usr/lib/.../libc.so.6" */
    void *map;           /* the whole file, mapped with mmap         */
    size_t map_len;
    Sym *syms;           /* sorted by start address                  */
    size_t nsyms;
    /* PT_LOAD program headers: needed to turn a file offset into a
     * link-time address (the "relocation" step). */
    uint64_t *load_off, *load_vaddr, *load_filesz;
    size_t nloads;
} Module;

/* One executable line of /proc/<pid>/maps. */
typedef struct {
    uint64_t start, end, offset;
    Module *mod;         /* NULL for [vdso], anonymous JIT memory, ... */
    char *label;         /* "[vdso]" or "[anon]" when mod == NULL      */
} Mapping;

typedef struct {
    pid_t pid;
    Mapping *maps;
    size_t nmaps;
    Module **mods;       /* cache: each file is parsed only once */
    size_t nmods;
    uint64_t last_refresh_ns;
} SymbolTable;

void symtab_init(SymbolTable *st, pid_t pid);
/* Re-read /proc/<pid>/maps (call after exec, or when an address is unknown). */
int symtab_refresh(SymbolTable *st);
/* Run-time start address of the function containing addr, or 0. */
uint64_t symtab_func_start(SymbolTable *st, uint64_t addr);
/* Write the name of the function containing addr into out. */
void symtab_resolve(SymbolTable *st, uint64_t addr, char *out, size_t outlen);
void symtab_free(SymbolTable *st);

#endif
