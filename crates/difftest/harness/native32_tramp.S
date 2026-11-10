/* Enters guest code with exactly the case's CPU state and captures the
 * state it leaves. i386, non-PIC (absolute addressing).
 *
 * uc2dt_enter: saves host callee-saved registers, ESP and the host FPU/SSE
 * state; fxrstor the case's image; popfd the case's EFLAGS (already
 * sanitized by the caller); loads FS with uc2dt_in_fs if it is non-zero;
 * loads the 8 GPRs, ESP last; jumps to the code.
 * The code ends with a jmp rel32 to uc2dt_exit, which stores the GPRs,
 * switches back to the host stack (so pushfd does not touch guest memory),
 * stores EFLAGS and the FXSAVE image, restores host state (FS included) and
 * returns from uc2dt_enter. */
        .text
        .globl  uc2dt_enter
        .type   uc2dt_enter, @function
uc2dt_enter:
        movl    %ebx, host_ebx
        movl    %esi, host_esi
        movl    %edi, host_edi
        movl    %ebp, host_ebp
        movl    %esp, host_esp
        fxsave  host_fx
        fxrstor uc2dt_in_fx
        movw    %fs, host_fs
        cmpw    $0, uc2dt_in_fs
        je      1f
        movw    uc2dt_in_fs, %fs
1:
        pushl   uc2dt_in_eflags
        popfl
        movl    uc2dt_in_regs+0, %eax
        movl    uc2dt_in_regs+4, %ecx
        movl    uc2dt_in_regs+8, %edx
        movl    uc2dt_in_regs+12, %ebx
        movl    uc2dt_in_regs+20, %ebp
        movl    uc2dt_in_regs+24, %esi
        movl    uc2dt_in_regs+28, %edi
        movl    uc2dt_in_regs+16, %esp
        jmp     *uc2dt_code_ptr
        .size   uc2dt_enter, .-uc2dt_enter

        .globl  uc2dt_exit
        .type   uc2dt_exit, @function
uc2dt_exit:
        movl    %eax, uc2dt_out_regs+0
        movl    %ecx, uc2dt_out_regs+4
        movl    %edx, uc2dt_out_regs+8
        movl    %ebx, uc2dt_out_regs+12
        movl    %esp, uc2dt_out_regs+16
        movl    %ebp, uc2dt_out_regs+20
        movl    %esi, uc2dt_out_regs+24
        movl    %edi, uc2dt_out_regs+28
        movl    host_esp, %esp
        movw    host_fs, %fs
        pushfl
        popl    uc2dt_out_eflags
        fxsave  uc2dt_out_fx
        cld
        fxrstor host_fx
        movl    host_ebx, %ebx
        movl    host_esi, %esi
        movl    host_edi, %edi
        movl    host_ebp, %ebp
        ret
        .size   uc2dt_exit, .-uc2dt_exit

        .bss
        .balign 16
host_fx:        .skip 512
host_ebx:       .skip 4
host_esi:       .skip 4
host_edi:       .skip 4
host_ebp:       .skip 4
host_esp:       .skip 4
host_fs:        .skip 2

        .section .note.GNU-stack,"",@progbits
