#define _GNU_SOURCE
#include "win16.h"
#include <asm/ldt.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

void enter16(void);
void leave16(void);

static void set_ldt(int i, uint8_t *base, uint32_t size, bool code) {
  struct user_desc d = {
      .entry_number = i,
      .base_addr = (uint32_t)base,
      .limit = size ? size - 1 : 0,
      .contents = code ? MODIFY_LDT_CONTENTS_CODE : MODIFY_LDT_CONTENTS_DATA,
      .seg_not_present = !base,
      .read_exec_only = !base,
      .useable = !!base,
  };
  if (syscall(SYS_modify_ldt, 0x11, &d, sizeof(d)))
    fatal("this kernel does not run 16-bit code: %s", strerror(errno));
}

uint8_t *cpu_map(int i, uint32_t size, bool code) {
  uint8_t *p = mmap(NULL, size ? size : 1, PROT_READ | PROT_WRITE | PROT_EXEC,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED)
    return NULL;
  set_ldt(i, p, size, code);
  return p;
}

void cpu_unmap(int i, uint8_t *p, uint32_t size) {
  set_ldt(i, NULL, 0, false);
  munmap(p, size ? size : 1);
}

void cpu_alias(int i, uint8_t *p, uint32_t size, bool code) {
  set_ldt(i, p, size, code);
}

void cpu_thunks(uint16_t sel, uint8_t *p) {
  uint16_t cs;
  (void)sel;
  __asm__("movw %%cs, %0" : "=r"(cs));
  for (int i = 0; i < MAXTHUNK; i++, p += 16) {
    p[0] = 0x68;
    put16(p + 1, i);
    p[3] = 0x66;
    p[4] = 0xea;
    put32(p + 5, (uint32_t)leave16);
    put16(p + 9, cs);
  }
}

int cpu_run(void) {
  enter16();
  int i = get16(linear(regs.ss) + regs.sp);
  regs.sp = (regs.sp + 2) & 0xffff;
  return i;
}

static void fault(int sig, siginfo_t *info, void *context) {
  greg_t *g = ((ucontext_t *)context)->uc_mcontext.gregs;
  uint16_t cs = g[REG_CS];
  (void)info;
  if ((cs & 4) && segment_size(cs)) {
    uint8_t *p = linear(cs) + (g[REG_EIP] & 0xffff);
    if (sig == SIGSEGV && (p[0] == 0xfa || p[0] == 0xfb)) {
      g[REG_EIP]++;
      return;
    }
    if (sig == SIGSEGV && p[0] == 0xcd) {
      Dos r = {g[REG_EAX], g[REG_EBX], g[REG_ECX], g[REG_EDX], g[REG_ESI],
               g[REG_EDI], g[REG_DS],  g[REG_ES],  false};
      if (interrupt(p[1], &r)) {
        g[REG_EAX] = r.ax, g[REG_EBX] = r.bx, g[REG_ECX] = r.cx,
        g[REG_EDX] = r.dx, g[REG_ES] = r.es;
        g[REG_EFL] = (g[REG_EFL] & ~1) | r.carry;
        g[REG_EIP] += 2;
        return;
      }
    }
    if (sig == SIGSEGV && ((p[0] & 0xfc) == 0xe4 || (p[0] & 0xfc) == 0xec)) {
      if (!(p[0] & 2))
        g[REG_EAX] |= p[0] & 1 ? 0xffff : 0xff;
      g[REG_EIP] += p[0] & 8 ? 1 : 2;
      return;
    }
    fprintf(stderr,
            "tinywin16: %s stopped at segment %d, offset %04x (signal %d, code "
            "%02x %02x %02x)\n",
            program, cs >> 3, (unsigned)g[REG_EIP] & 0xffff, sig, p[0], p[1],
            p[2]);
    _exit(1);
  }
  signal(sig, SIG_DFL);
}

void cpu_init(void) {
  stack_t alt = {.ss_sp = malloc(65536), .ss_size = 65536};
  struct sigaction sa = {.sa_sigaction = fault,
                         .sa_flags = SA_SIGINFO | SA_ONSTACK};
  sigaltstack(&alt, NULL);
  sigaction(SIGSEGV, &sa, NULL);
  sigaction(SIGBUS, &sa, NULL);
  sigaction(SIGILL, &sa, NULL);
  sigaction(SIGFPE, &sa, NULL);
}
