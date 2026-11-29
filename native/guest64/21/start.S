// aemu64: entry, raw syscalls and the jump into the guest
	.text
	.globl _start
	.type _start,%function
_start:
	mov x29, #0
	mov x30, #0
	mov x0, sp
	bl aemu_main
	brk #1

// long sc(long nr, long a, long b, long c, long d, long e, long f)
	.globl sc
	.type sc,%function
sc:
	mov x8, x0
	mov x0, x1
	mov x1, x2
	mov x2, x3
	mov x3, x4
	mov x4, x5
	mov x5, x6
	svc #0
	ret

// void enter_guest(void *entry, void *sp)
	.globl enter_guest
	.type enter_guest,%function
enter_guest:
	mov x16, x0
	mov sp, x1
	mov x0, #0
	mov x1, #0
	mov x2, #0
	mov x3, #0
	mov x29, #0
	mov x30, #0
	br x16

// void on_stack(int sig, void *info, void *uc, long idx, void *top, void (*fn)(int, void *, void *, long))
// Calls fn(sig, info, uc, idx) with sp = top (16-aligned) and comes back to the caller's stack. x0-x3 pass through.
	.globl on_stack
	.type on_stack,%function
on_stack:
	stp x29, x30, [sp, #-16]!
	mov x29, sp
	mov sp, x4
	blr x5
	mov sp, x29
	ldp x29, x30, [sp], #16
	ret
