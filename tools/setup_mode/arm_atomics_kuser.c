/*
 * ARM Linux kuser_helpers atomic stubs for ARMv5TE (setup-mode tools).
 *
 * Same approach as src/ak_rtsp/arm_atomics.{S,c}: ARMv5TE has no LDREX/STREX,
 * so zig 0.16.0's compiler_rt lowers __atomic_* to __sync_* calls it doesn't
 * provide for this CPU. Once hostapd pulls in compiler_rt's atomics object,
 * that object references the whole family (CAS, TAS and fetch-and-op for 1, 2
 * and 4 bytes), so all of them are defined here. Everything goes through one
 * read-modify-write loop on __kuser_cmpxchg at 0xffff0fc0, which the kernel
 * maps on every ARM Linux system.
 *
 * See: Documentation/arm/kernel_user_helpers.rst
 */

#include <stdint.h>

/* int __kuser_cmpxchg(int oldval, int newval, volatile int *ptr)
 * Returns 0 on success (*ptr was oldval and was set to newval). */
typedef int (__kuser_cmpxchg_t)(int, int, volatile int *);
#define kuser_cmpxchg ((__kuser_cmpxchg_t *)0xffff0fc0u)

enum op { OP_CAS, OP_TAS, OP_ADD, OP_SUB, OP_AND, OP_OR, OP_XOR, OP_NAND, OP_UMAX, OP_UMIN };

/* Atomically apply op to the 1/2/4-byte value at ptr (little endian; sub-word
 * values are updated inside their aligned 4-byte word). For OP_CAS, a is the
 * expected value and b the new one; otherwise a is the operand. Returns the
 * previous value. */
static uint32_t rmw(volatile void *ptr, unsigned bytes, enum op op, uint32_t a, uint32_t b) {
    uintptr_t     addr  = (uintptr_t)ptr;
    unsigned      shift = (unsigned)(addr & 3u) * 8u;
    uint32_t      lim   = bytes == 4 ? 0xffffffffu : (1u << (bytes * 8u)) - 1u;
    uint32_t      mask  = lim << shift;
    volatile int *wptr  = (volatile int *)(addr & ~(uintptr_t)3u);
    uint32_t oldword, cur, nv;
    a &= lim;
    do {
        oldword = (uint32_t)*wptr;
        cur = (oldword >> shift) & lim;
        switch (op) {
        case OP_CAS:  if (cur != a) return cur; nv = b; break;
        case OP_TAS:  nv = a; break;
        case OP_ADD:  nv = cur + a; break;
        case OP_SUB:  nv = cur - a; break;
        case OP_AND:  nv = cur & a; break;
        case OP_OR:   nv = cur | a; break;
        case OP_XOR:  nv = cur ^ a; break;
        case OP_NAND: nv = ~(cur & a); break;
        case OP_UMAX: nv = cur > a ? cur : a; break;
        case OP_UMIN: nv = cur < a ? cur : a; break;
        default:      return cur;
        }
        nv = (oldword & ~mask) | ((nv & lim) << shift);
    } while (kuser_cmpxchg((int)oldword, (int)nv, wptr) != 0);
    return cur;
}

/* Clang refuses to define __sync_* builtins in C, so each helper gets an
 * ak_ name and is exported under the __sync_ name by an assembler alias. */
#define ALIAS(name, impl) __asm__(".global " #name "\n" #name " = " #impl "\n");

#define DEF_SIZE(N, T)                                                                      \
    __attribute__((used)) static T ak_cas##N(volatile T *p, T e, T d) { return (T)rmw(p, N, OP_CAS, e, d); } \
    __attribute__((used)) static T ak_tas##N(volatile T *p, T v) { return (T)rmw(p, N, OP_TAS, v, 0); }     \
    ALIAS(__sync_val_compare_and_swap_##N, ak_cas##N)                                       \
    ALIAS(__sync_lock_test_and_set_##N, ak_tas##N)                                          \
    DEF_OP(N, T, add, OP_ADD) DEF_OP(N, T, sub, OP_SUB) DEF_OP(N, T, and, OP_AND)            \
    DEF_OP(N, T, or, OP_OR) DEF_OP(N, T, xor, OP_XOR) DEF_OP(N, T, nand, OP_NAND)            \
    DEF_OP(N, T, umax, OP_UMAX) DEF_OP(N, T, umin, OP_UMIN)

#define DEF_OP(N, T, name, OP)                                                              \
    __attribute__((used)) static T ak_##name##N(volatile T *p, T v) { return (T)rmw(p, N, OP, v, 0); } \
    ALIAS(__sync_fetch_and_##name##_##N, ak_##name##N)

DEF_SIZE(1, uint8_t)
DEF_SIZE(2, uint16_t)
DEF_SIZE(4, uint32_t)
