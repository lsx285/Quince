#pragma once
#include "cpu.h"

#define CODE_BASE 0x5E0000000000ull
#define CODE_SIZE 0x7FF00000ull
#define SHARED_SIZE 0x40000000ull
#define TABLE_END 0x1000000000ull

enum { UNIT = 512, UNIT_ROOM = 1 << 17, EXITS = 1024 };
#define BIT32(n) (1u << (n))
enum { T_MISS, T_STEP, T_SVC, T_POLL, T_LINK, T_RET, T_ENTER, T_RETRY, THUNKS };
enum { FRAME = 48 };

typedef struct {
    u8 *from, *stub;
    u64 target;
} Jump;

typedef struct {
    u64 pc, lo, hi;
    u32 n, nlinks;
    u8 *end;
    Jump *links;
    u32 marks[UNIT];
    u8 *entries[UNIT];
} Block;

typedef struct {
    u64 id[2], start, size, stamp;
    u32 build, stubs;
    bool clean;
    u32 boot, at, units, marks, links;
} Head;

extern u8 *thunks[THUNKS];

u8 *jit_thunks(u8 *at, u8 *(*const fn[THUNKS])(Cpu *));
void jit_translate(Block *b, u8 *at);
void jit_context(Cpu *c, const CONTEXT *x, u32 flags);
void jit_constants(Cpu *c);

u8 *jit_find(u64 pc);
[[noreturn]] void jit_run(Cpu *c);
bool jit_fault(EXCEPTION_POINTERS *e, Cpu *c);
void jit_flush(u64 from, u64 to);
void jit_patch(u8 *from, const u8 *to);
bool jit_tagged(u64 pc);
void jit_changed(u64 from, u64 to);
void store_open(Head *want, u64 size, HANDLE *section, HANDLE *guard);
void stores_save(void);
extern bool jit_moved;
void cpu_event(Cpu *c);
void cpu_try(Cpu *c);
