    AREA |.text|, CODE, READONLY
    EXPORT elish_smc_raw
elish_smc_raw PROC
    stp x19, x30, [sp, #-16]!
    mov x19, x0
    ldp x0, x1, [x19, #0]
    ldp x2, x3, [x19, #16]
    ldp x4, x5, [x19, #32]
    ldp x6, x7, [x19, #48]
    smc #0
    stp x0, x1, [x19, #0]
    stp x6, x7, [x19, #48]
    ldp x19, x30, [sp], #16
    ret
elish_smc_raw ENDP
    END
