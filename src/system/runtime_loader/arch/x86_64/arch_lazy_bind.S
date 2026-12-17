/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <asm_defs.h>


/*	Lazy binding entry point, installed in GOT[2] of images whose PLT entries
	are bound on their first call (arch_relocate.cpp). PLT0 jumps here with

		0(%rsp)		GOT[1], the image_t
		8(%rsp)		the index of the entry's R_X86_64_JUMP_SLOT relocation
		16(%rsp)	the return address of the call through the PLT

	and the arguments of the called function still in their registers. Every
	register that may carry an argument, or that the callee may expect
	unchanged (%r10, the static chain; %rax, the vector register count of a
	variadic call), is saved, including the vector registers (fxsave/xsave/
	xsavec, as set up by init_lazy_binding_save_area()). The resolver's
	result replaces the relocation index on the stack, and the final ret
	jumps there with the original return address on top of the stack.
*/

.text

.hidden runtime_loader_lazy_bind_entry
FUNCTION(runtime_loader_lazy_bind_entry):
	.cfi_startproc
	.cfi_def_cfa_offset 24
	pushq	%rbp
	.cfi_def_cfa_offset 32
	.cfi_offset %rbp, -32
	movq	%rsp, %rbp
	.cfi_def_cfa_register %rbp

	pushq	%rax
	pushq	%rcx
	pushq	%rdx
	pushq	%rsi
	pushq	%rdi
	pushq	%r8
	pushq	%r9
	pushq	%r10
	pushq	%r11

	// the extended state, 64 byte aligned
	subq	gLazyBindSaveSize(%rip), %rsp
	andq	$-64, %rsp

	cmpl	$0, gLazyBindSaveMode(%rip)
	jne		1f
	fxsave64 (%rsp)
	jmp		3f
1:
	// The XSAVE header must be zero for xrstor of the standard format, and
	// xsave writes only the bits of the requested features.
	xorl	%eax, %eax
	movq	%rax, 512(%rsp)
	movq	%rax, 520(%rsp)
	movq	%rax, 528(%rsp)
	movq	%rax, 536(%rsp)
	movq	%rax, 544(%rsp)
	movq	%rax, 552(%rsp)
	movq	%rax, 560(%rsp)
	movq	%rax, 568(%rsp)
	movl	gLazyBindSaveMask(%rip), %eax
	movl	gLazyBindSaveMask+4(%rip), %edx
	cmpl	$2, gLazyBindSaveMode(%rip)
	je		2f
	xsave64	(%rsp)
	jmp		3f
2:
	xsavec64 (%rsp)
3:
	movq	8(%rbp), %rdi
	movq	16(%rbp), %rsi
	call	runtime_loader_lazy_bind
	movq	%rax, 16(%rbp)

	cmpl	$0, gLazyBindSaveMode(%rip)
	jne		4f
	fxrstor64 (%rsp)
	jmp		5f
4:
	movl	gLazyBindSaveMask(%rip), %eax
	movl	gLazyBindSaveMask+4(%rip), %edx
	xrstor64 (%rsp)
5:
	leaq	-72(%rbp), %rsp
	popq	%r11
	popq	%r10
	popq	%r9
	popq	%r8
	popq	%rdi
	popq	%rsi
	popq	%rdx
	popq	%rcx
	popq	%rax

	popq	%rbp
	.cfi_def_cfa %rsp, 24
	.cfi_restore %rbp
	// drop the image, then "return" to the bound function
	leaq	8(%rsp), %rsp
	.cfi_def_cfa_offset 16
	ret
	.cfi_endproc
FUNCTION_END(runtime_loader_lazy_bind_entry)
