; elish: ARM64 SMCCC64 wrapper for QCOM SCM calls (ElishSmc(ULONG64 *regs)).
; Loads x0..x6 from regs[0..6], executes smc #0, and stores x0..x6 back.
; Preserves regs pointer in callee-saved x19 across SMC (SMCCC preserves x18..x30).

    AREA |.text|, CODE, READONLY, ALIGN=4
    EXPORT ElishSmc

ElishSmc PROC
    stp     x19, x30, [sp, #-16]!
    mov     x19, x0
    ldp     x0, x1, [x19, #0]
    ldp     x2, x3, [x19, #16]
    ldp     x4, x5, [x19, #32]
    ldr     x6, [x19, #48]
    smc     #0
    stp     x0, x1, [x19, #0]
    stp     x2, x3, [x19, #16]
    stp     x4, x5, [x19, #32]
    str     x6, [x19, #48]
    ldp     x19, x30, [sp], #16
    ret
    ENDP

    END
