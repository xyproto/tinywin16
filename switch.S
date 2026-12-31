	.data
	.globl flat_ds
flat_ds: .word 0
	.text
	.globl enter16
enter16:
	pushl %ebp
	pushl %ebx
	pushl %esi
	pushl %edi
	movw %ds, flat_ds
	movl %esp, flat_stack
	movw %ss, flat_stack+4
	movl regs+0, %eax
	movl regs+4, %ebx
	movl regs+8, %ecx
	movl regs+12, %edx
	movl regs+16, %esi
	movl regs+20, %edi
	movl regs+24, %ebp
	movw regs+48, %es
	lss regs+36, %esp
	movw regs+44, %ds
	ljmp *%cs:regs+28

	.globl leave16
leave16:
	pushl %eax
	pushw %ds
	movw %cs:flat_ds, %ax
	movw %ax, %ds
	popw regs+44
	popl regs+0
	movl %ebx, regs+4
	movl %ecx, regs+8
	movl %edx, regs+12
	movl %esi, regs+16
	movl %edi, regs+20
	movl %ebp, regs+24
	movw %es, regs+48
	movw %ss, regs+40
	movzwl %sp, %eax
	movl %eax, regs+36
	movw flat_ds, %ax
	movw %ax, %es
	lss flat_stack, %esp
	cld
	popl %edi
	popl %esi
	popl %ebx
	popl %ebp
	ret
	.data
	.align 4
	.globl flat_stack
flat_stack: .long 0, 0
	.section .note.GNU-stack,"",@progbits
