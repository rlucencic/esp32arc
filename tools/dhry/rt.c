/* A freestanding runtime for Dhrystone under RISC OS, linked at &40000 and
 * entered by BASIC's CALL: its own stack, SWIs for the clock and output,
 * the results in the words after _start (for the host's peek)
 */
#include <stdarg.h>
#include "sys/times.h"

__asm__(
    ".section .text.start, \"ax\"\n"
    ".global _start\n"
    ".global results\n"
    "_start:\n"
    "    b 1f\n"
    "results:\n"
    "    .word 0x44485259, 0, 0, 0, 0, 0, 0, 0\n"   /* "DHRY", centiseconds, runs, Dhrystones/s, Int_Glob, Bool_Glob, Ch_1_Glob, done */
    "1:  stmfd sp!, {r4-r12, lr}\n"
    "    ldr r0, =saved_sp\n"
    "    str sp, [r0]\n"
    "    ldr r0, =stack_top\n"
    "    ldr sp, [r0]\n"
    "    bl entry\n"
    "    ldr r0, =saved_sp\n"
    "    ldr sp, [r0]\n"
    "    ldmfd sp!, {r4-r12, pc}\n"
    ".ltorg\n"
    ".text\n");

extern int results[8];
/* BASIC's stack pointer, kept out of the BSS that entry() clears */
unsigned saved_sp __attribute__((section(".data")));
/* the stack after the BSS (link.ld), which entry() clears while running on it */
static unsigned char s_stack[16384] __attribute__((aligned(8), section(".stack")));
unsigned char *stack_top = s_stack + sizeof(s_stack);
extern char __bss_start[], __bss_end[];

static void swi_writec(int c)
{
    register int r0 __asm__("r0") = c;
    __asm__ volatile("svc #0x00" : "+r"(r0) : : "r1", "r2", "r3", "r12", "lr", "cc", "memory");
}

static int swi_time(void)
{
    register int r0 __asm__("r0");
    __asm__ volatile("svc #0x42" : "=r"(r0) : : "r1", "r2", "r3", "r12", "lr", "cc", "memory");
    return r0;
}

int times(struct tms *t)
{
    t->tms_utime = swi_time();
    t->tms_stime = t->tms_cutime = t->tms_cstime = 0;
    return t->tms_utime;
}

/* Division without the ARM2's missing instructions: shift and subtract */
static unsigned udiv(unsigned n, unsigned d, unsigned *rem)
{
    unsigned q = 0, bit = 1;
    if (d == 0) {
        *rem = n;
        return 0;
    }
    while (d <= n && !(d & 0x80000000u)) {
        d <<= 1;
        bit <<= 1;
    }
    while (bit) {
        if (n >= d) {
            n -= d;
            q |= bit;
        }
        d >>= 1;
        bit >>= 1;
    }
    *rem = n;
    return q;
}

int __aeabi_idiv(int a, int b)
{
    unsigned r;
    unsigned q = udiv(a < 0 ? -(unsigned)a : (unsigned)a, b < 0 ? -(unsigned)b : (unsigned)b, &r);
    return (a < 0) != (b < 0) ? -(int)q : (int)q;
}

unsigned __aeabi_uidiv(unsigned a, unsigned b)
{
    unsigned r;
    return udiv(a, b, &r);
}

void *memcpy(void *d, const void *s, unsigned n)
{
    char *dc = d;
    const char *sc = s;
    if (!(((unsigned)d | (unsigned)s | n) & 3)) {
        int *dw = d;
        const int *sw = s;
        for (; n; n -= 4) {
            *dw++ = *sw++;
        }
        return d;
    }
    while (n--) {
        *dc++ = *sc++;
    }
    return d;
}
void __aeabi_memcpy(void *d, const void *s, unsigned n) { memcpy(d, s, n); }
void __aeabi_memcpy4(void *d, const void *s, unsigned n) { memcpy(d, s, n); }
void __aeabi_memcpy8(void *d, const void *s, unsigned n) { memcpy(d, s, n); }

char *strcpy(char *d, const char *s)
{
    char *r = d;
    while ((*d++ = *s++)) {
    }
    return r;
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static char s_heap[256] __attribute__((aligned(8)));
static unsigned s_heap_used;

char *malloc(unsigned n)
{
    char *p = s_heap + s_heap_used;
    s_heap_used += (n + 7) & ~7u;
    return p;
}

static void put_uint(unsigned v)
{
    char buf[12];
    int n = 0;
    do {
        unsigned r;
        v = udiv(v, 10, &r);
        buf[n++] = (char)('0' + r);
    } while (v);
    while (n) {
        swi_writec(buf[--n]);
    }
}

int printf(const char *f, ...)
{
    va_list ap;
    va_start(ap, f);
    for (; *f; f++) {
        if (*f != '%') {
            if (*f == '\n') {
                swi_writec('\r');
            }
            swi_writec(*f);
            continue;
        }
        f++;
        while (*f >= '0' && *f <= '9') {
            f++;
        }
        if (*f == 'd') {
            int v = va_arg(ap, int);
            if (v < 0) {
                swi_writec('-');
                v = -v;
            }
            put_uint((unsigned)v);
        } else if (*f == 'c') {
            swi_writec(va_arg(ap, int));
        } else if (*f == 's') {
            for (const char *s = va_arg(ap, const char *); *s; s++) {
                swi_writec(*s);
            }
        }
    }
    va_end(ap);
    return 0;
}

extern int Int_Glob, Bool_Glob;
extern char Ch_1_Glob;

void report(long cs, int runs)
{
    unsigned r;
    results[1] = (int)cs;
    results[2] = runs;
    results[3] = cs > 0 ? (int)udiv((unsigned)runs * 100u, (unsigned)cs, &r) : 0;   /* runs a second */
    results[4] = Int_Glob;
    results[5] = Bool_Glob;
    results[6] = Ch_1_Glob;
    printf("Dhrystones per second: %d (%d runs in %d cs)\n", results[3], runs, (int)cs);
}

int main(void);

int entry(void)
{
    for (char *p = __bss_start; p < __bss_end; p++) {
        *p = 0;
    }
    results[7] = 0;
    main();
    results[7] = 1;
    return 0;
}
