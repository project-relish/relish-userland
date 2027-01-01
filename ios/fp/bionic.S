/*
 * Android passes a variable number of arguments as Arm's standard says (registers first), Apple passes them on the stack. These catch such a call in
 * Android's way and hand the C function a list in Arm's form (struct av in bionic.c). Project Relish, MIT.
 */
#ifdef __APPLE__
#define N(x) _##x
#else
#define N(x) x
	.section .note.GNU-stack,"",%progbits
#endif
	.text
.macro VARFN name, impl, named
	.globl \name
	.p2align 2
\name:
	sub	sp, sp, #256
	stp	x29, x30, [sp]
	mov	x29, sp
	stp	q0, q1, [sp, #64]
	stp	q2, q3, [sp, #96]
	stp	q4, q5, [sp, #128]
	stp	q6, q7, [sp, #160]
	stp	x0, x1, [sp, #192]
	stp	x2, x3, [sp, #208]
	stp	x4, x5, [sp, #224]
	stp	x6, x7, [sp, #240]
	add	x9, sp, #256
	stp	x9, x9, [sp, #16]		// the stack's arguments; the end of the saved x registers
	add	x9, sp, #192
	str	x9, [sp, #32]			// the end of the saved q registers
	mov	w9, #(-(64 - 8 * \named))
	mov	w10, #-128
	stp	w9, w10, [sp, #40]
	add	x\named, sp, #16
	bl	\impl
	ldp	x29, x30, [sp]
	add	sp, sp, #256
	ret
.endm
VARFN N(v_log_print), N(b_log_vprint), 3
VARFN N(v_printf), N(b_vprintf), 1
VARFN N(v_snprintf), N(b_vsnprintf), 3
VARFN N(v_sscanf), N(b_vsscanf), 2

/* android::String8 android::String8::getPathDir() const: the result's place comes in x8 */
	.globl	N(v_path_dir)
	.p2align 2
N(v_path_dir):
	mov	x1, x8
	b	N(b_path_dir)
