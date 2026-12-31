#define _GNU_SOURCE
#include "i386.h"
#include "win16.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { TABLE = 0x1000, FIRST = 0x100000, SIZE = 64 << 20, PAGE = 4096 };
enum { AX, CX, DX, BX, SP, BP, SI, DI };
enum { ES, CS, SS, DS };

static CPUI386 *cpu;
static uint8_t *mem, used[(SIZE - FIRST) / PAGE];
static uint16_t thunks;

static uint32_t pages(uint32_t size) {
  return (SDL_max(size, 1) + PAGE - 1) / PAGE;
}

void cpu_alias(int i, uint8_t *p, uint32_t size, bool code) {
  uint32_t base = p ? p - mem : 0, limit = size ? size - 1 : 0;
  put32(mem + TABLE + i * 8, base << 16 | (limit & 0xffff));
  put32(mem + TABLE + i * 8 + 4, p ? (base & 0xff000000) | (limit & 0xf0000) |
                                         (base >> 16 & 0xff) |
                                         (code ? 0x9a00 : 0x9200)
                                   : 0);
}

uint8_t *cpu_map(int i, uint32_t size, bool code) {
  uint32_t n = pages(size), run = 0, k;
  for (k = 0; k < sizeof(used) && run < n; k++)
    run = used[k] ? 0 : run + 1;
  if (run < n)
    return NULL;
  k -= n;
  memset(used + k, 1, n);
  uint32_t base = FIRST + k * PAGE;
  memset(mem + base, 0, n * PAGE);
  cpu_alias(i, mem + base, size, code);
  return mem + base;
}

void cpu_unmap(int i, uint8_t *p, uint32_t size) {
  memset(mem + TABLE + i * 8, 0, 8);
  memset(used + (p - mem - FIRST) / PAGE, 0, pages(size));
}

void cpu_thunks(uint16_t sel, uint8_t *p) {
  thunks = sel;
  for (int i = 0; i < MAXTHUNK; i++)
    put16(p + i * 16, 0x20cd);
}

static void resume(bool carry) {
  CPUI386_State s = {.flags = 2 | carry,
                     .cr0 = 1,
                     .gdt_base = TABLE,
                     .gdt_limit = MAXSEG * 8 - 1,
                     .ip = regs.ip};
  uint16_t seg[] = {
      [ES] = regs.es, [CS] = regs.cs, [SS] = regs.ss, [DS] = regs.ds};
  s.gpr[AX] = regs.ax, s.gpr[BX] = regs.bx, s.gpr[CX] = regs.cx,
  s.gpr[DX] = regs.dx;
  s.gpr[SI] = regs.si, s.gpr[DI] = regs.di, s.gpr[BP] = regs.bp,
  s.gpr[SP] = regs.sp;
  cpui386_set_state(cpu, &s);
  for (int i = 0; i < 4; i++)
    if (!cpui386_load_seg(cpu, i, seg[i]))
      fatal("%s uses an unknown segment: %04x", program, seg[i]);
}

static void interrupted(void) {
  CPUI386_State s;
  Regs saved = regs;
  cpui386_get_state(cpu, &s);
  regs.sp = s.gpr[SP] & 0xffff, regs.ss = s.seg[SS];
  regs.ds = s.seg[DS], regs.es = 0;
  sound_pump();
  regs = saved;
  cpui386_set_state(cpu, &s);
  for (int i = 0; i < 4; i++)
    if (!cpui386_load_seg(cpu, i, s.seg[i]))
      fatal("%s uses an unknown segment: %04x", program, s.seg[i]);
}

int cpu_run(void) {
  CPUI386_State s;
  resume(false);
  for (;;) {
    if (cpui386_exec(cpu, 100000)) {
      if (sound_due())
        interrupted();
      continue;
    }
    cpui386_get_state(cpu, &s);
    regs.ax = s.gpr[AX], regs.bx = s.gpr[BX], regs.cx = s.gpr[CX],
    regs.dx = s.gpr[DX];
    regs.si = s.gpr[SI], regs.di = s.gpr[DI], regs.bp = s.gpr[BP],
    regs.sp = s.gpr[SP] & 0xffff;
    regs.es = s.seg[ES], regs.cs = s.seg[CS], regs.ss = s.seg[SS],
    regs.ds = s.seg[DS];
    regs.ip = s.ip & 0xffff;
    uint8_t *p = linear(regs.cs) + regs.ip;
    if (regs.cs == thunks && p[1] != 0x21)
      return regs.ip / 16;
    Dos r = {regs.ax, regs.bx, regs.cx, regs.dx, regs.si,
             regs.di, regs.ds, regs.es, false};
    if (p[0] != 0xcd || !interrupt(p[1], &r))
      fatal("%s stopped at segment %d, offset %04x (exception %d, code %02x "
            "%02x %02x)",
            program, regs.cs >> 3, regs.ip, cpui386_get_excno(cpu), p[0], p[1],
            p[2]);
    regs.ax = r.ax, regs.bx = r.bx, regs.cx = r.cx, regs.dx = r.dx,
    regs.es = r.es;
    regs.ip += 2;
    resume(r.carry);
  }
}

static uint8_t in8(void *o, int port) { return (void)o, (void)port, 0xff; }
static uint16_t in16(void *o, int port) { return (void)o, (void)port, 0xffff; }
static uint32_t in32(void *o, int port) { return (void)o, (void)port, ~0u; }
static void out8(void *o, int port, uint8_t v) { (void)o, (void)port, (void)v; }
static void out16(void *o, int port, uint16_t v) {
  (void)o, (void)port, (void)v;
}
static void out32(void *o, int port, uint32_t v) {
  (void)o, (void)port, (void)v;
}
void cpu_init(void) {
  CPU_CB *cb = NULL;
  mem = mmap(NULL, SIZE + 65536, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (mem == MAP_FAILED)
    fatal("out of memory");
  cpu = cpui386_new(4, (char *)mem, SIZE, &cb);
  *cb = (CPU_CB){.io_read8 = in8,
                 .io_read16 = in16,
                 .io_read32 = in32,
                 .io_write8 = out8,
                 .io_write16 = out16,
                 .io_write32 = out32};
  cpui386_enable_fpu(cpu);
}
