#if defined(__ELF__) && defined(__x86_64__)
asm(R"(
    .text
    .globl svvm_call_integer_dpi
    .hidden svvm_call_integer_dpi
    .type svvm_call_integer_dpi,@function
svvm_call_integer_dpi:
    .cfi_startproc
    pushq %rbp
    .cfi_def_cfa_offset 16
    .cfi_offset %rbp, -16
    movq %rsp, %rbp
    .cfi_def_cfa_register %rbp
    movq %rdi, %r11
    movq %rsi, %r10
    subq $6, %rdx
    jbe 1f
    movq %rdx, %rcx
    shlq $3, %rdx
    subq %rdx, %rsp
    andq $-16, %rsp
    addq $48, %rsi
    movq %rsp, %rdi
    rep movsq
1:
    movq 0(%r10), %rdi
    movq 8(%r10), %rsi
    movq 16(%r10), %rdx
    movq 24(%r10), %rcx
    movq 32(%r10), %r8
    movq 40(%r10), %r9
    xorl %eax, %eax
    call *%r11
    leave
    .cfi_def_cfa %rsp, 8
    ret
    .cfi_endproc
    .size svvm_call_integer_dpi, .-svvm_call_integer_dpi
)");
#elif defined(__ELF__) && defined(__aarch64__)
asm(R"(
    .text
    .globl svvm_call_integer_dpi
    .hidden svvm_call_integer_dpi
    .type svvm_call_integer_dpi,%function
svvm_call_integer_dpi:
    .cfi_startproc
    stp x29, x30, [sp, #-16]!
    .cfi_def_cfa_offset 16
    .cfi_offset x29, -16
    .cfi_offset x30, -8
    mov x29, sp
    .cfi_def_cfa_register x29
    mov x16, x0
    mov x17, x1
    subs x2, x2, #8
    b.ls 2f
    add x3, x2, #1
    and x3, x3, #-2
    lsl x3, x3, #3
    sub sp, sp, x3
    add x4, x17, #64
    mov x5, sp
1:
    ldr x6, [x4], #8
    str x6, [x5], #8
    subs x2, x2, #1
    b.ne 1b
2:
    ldp x0, x1, [x17]
    ldp x2, x3, [x17, #16]
    ldp x4, x5, [x17, #32]
    ldp x6, x7, [x17, #48]
    blr x16
    mov sp, x29
    ldp x29, x30, [sp], #16
    .cfi_def_cfa sp, 0
    ret
    .cfi_endproc
    .size svvm_call_integer_dpi, .-svvm_call_integer_dpi
)");
#else
#error "SVVM DPI requires the x86-64 or AArch64 ELF calling convention"
#endif
