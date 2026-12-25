/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal 32-bit (i386) static ELF probe that prints its initial stack pointer
 * (%esp) as "0x%08x\n" via int $0x80 so ci/aslr-ro-after-init can measure 32-bit
 * compat stack ASLR without needing 32-bit libc headers or multilib.
 */
	.text
	.globl _start
_start:
	movl	%esp, %eax
	subl	$16, %esp
	movb	$'0', 0(%esp)
	movb	$'x', 1(%esp)
	movl	$8, %ecx
	leal	9(%esp), %edi
1:
	movl	%eax, %edx
	andl	$0xf, %edx
	cmpb	$10, %dl
	jb	2f
	addb	$('a' - 10), %dl
	jmp	3f
2:
	addb	$'0', %dl
3:
	movb	%dl, (%edi)
	decl	%edi
	shrl	$4, %eax
	decl	%ecx
	jnz	1b

	movb	$'\n', 10(%esp)

	movl	$4, %eax		/* __NR_write */
	movl	$1, %ebx		/* stdout */
	movl	%esp, %ecx
	movl	$11, %edx
	int	$0x80

	movl	$1, %eax		/* __NR_exit */
	xorl	%ebx, %ebx
	int	$0x80
