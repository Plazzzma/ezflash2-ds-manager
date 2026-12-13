@ In-game hotkeys for games written to the EZ-Flash II (GBA code, ARMv4T).
@
@ This is data for the DS program: hook.c copies it into a game's ROM image
@ (in padding at the end, or appended), with a small Thumb stub per place
@ where the game reads the keypad ("ldr rN, =0x04000130 ; ldrh rX, [rN]").
@ The game jumps to the stub, the stub calls hook_core, then redoes the two
@ replaced instructions and returns. The EZ Client installs its hook the same
@ way; this code is written from scratch.
@
@ hook_core (called with bl from a stub; r0-r7 and lr already saved):
@   R+A+B+Select+Start  -> back to the EZ menu (if enabled in gbahook_flags)
@   L+R+Start           -> cheats on   (the default)
@   L+R+Select          -> cheats off
@   while cheats are on, runs the cheat list on every call.
@ It keeps the CPU flags, so the game's code around the hook is unaffected.
@
@ State word at 0x03007FF4 (reserved in the BIOS area; SoftReset clears it):
@   high half = 0xC4EA when valid, bit 0 = cheats off.
@
@ Cheat list at gbahook_cheats, ended by addr = 0. Each entry:
@   u32 addr
@   u32 ctrl: op << 24 | width << 16 | n   (width 0/1/2 = 1/2/4 bytes)
@   op 0:     write n bytes:  u8 bytes[n], padded to 4
@   op 1, 2:  OR / AND the value at addr with u32 operand
@   op 0x10+: if (value at addr <cond> u32 operand) is false, skip the next
@             n entries. cond: 0 ==, 1 !=, 2 < signed, 3 > signed,
@             4 < unsigned, 5 > unsigned, 6 (value & operand) != 0

    .arch   armv4t
    .section .rodata.gbahook, "a"
    .align  2

    .global gbahook_core, gbahook_info

gbahook_core:
    .thumb
    bx      pc                      @ to the ARM code below (this is 4-aligned)
    nop
    .arm
    mrs     r3, cpsr
    stmfd   sp!, {r3, lr}
    mov     r0, #0x04000000
    add     r0, r0, #0x130
    ldrh    r1, [r0]                @ KEYINPUT, 0 = pressed

    ldr     r2, gbahook_flags
    tst     r2, #1                  @ menu-return enabled?
    beq     1f
    mov     r2, #0x100
    orr     r2, r2, #0x0F           @ R A B Select Start
    tst     r1, r2
    beq     reboot
1:
    mov     r4, #0x03000000
    add     r4, r4, #0x7F00
    add     r4, r4, #0xF4           @ 0x03007FF4
    ldr     r5, [r4]
    mov     r6, r5, lsr #16
    mov     r7, #0xC400
    orr     r7, r7, #0xEA
    cmp     r6, r7
    movne   r5, r7, lsl #16         @ not set up yet: cheats on
    mov     r2, #0x300
    orr     r2, r2, #0x08           @ L R Start
    tst     r1, r2
    biceq   r5, r5, #1
    mov     r2, #0x300
    orr     r2, r2, #0x04           @ L R Select
    tst     r1, r2
    orreq   r5, r5, #1
    ldr     r6, [r4]
    cmp     r6, r5
    strne   r5, [r4]
    tst     r5, #1
    bne     done

    adr     r0, gbahook_cheats
next:
    ldr     r1, [r0], #4            @ address, 0 = end
    cmp     r1, #0
    beq     done
    ldr     r2, [r0], #4            @ ctrl
    movs    r3, r2, lsr #24         @ op
    bne     value_op
    mov     r2, r2, lsl #16         @ write n bytes (n >= 1)
    mov     r2, r2, lsr #16
3:  ldrb    r3, [r0], #1
    strb    r3, [r1], #1
    subs    r2, r2, #1
    bne     3b
    add     r0, r0, #3
    bic     r0, r0, #3
    b       next

value_op:
    ldr     r4, [r0], #4            @ operand
    tst     r2, #0x20000            @ r5 = value at addr, by width
    ldrne   r5, [r1]
    bne     4f
    tst     r2, #0x10000
    ldrneh  r5, [r1]
    ldreqb  r5, [r1]
4:  cmp     r3, #0x10
    bhs     cond
    cmp     r3, #1                  @ 1 = OR, 2 = AND
    orreq   r5, r5, r4
    andne   r5, r5, r4
    tst     r2, #0x20000
    strne   r5, [r1]
    bne     next
    tst     r2, #0x10000
    strneh  r5, [r1]
    streqb  r5, [r1]
    b       next

cond:                               @ shift so the width's sign bit is bit 31
    tst     r2, #0x20000
    movne   r6, #0
    bne     5f
    tst     r2, #0x10000
    movne   r6, #16
    moveq   r6, #24
5:  mov     r5, r5, lsl r6
    mov     r4, r4, lsl r6
    sub     r3, r3, #0x10
    cmp     r3, #6
    beq     c_and
    bhi     skip                    @ unknown condition: treat as false
    cmp     r5, r4
    add     pc, pc, r3, lsl #3      @ two instructions per condition
    nop
    beq     next                    @ 0 ==
    b       skip
    bne     next                    @ 1 !=
    b       skip
    blt     next                    @ 2 <  signed
    b       skip
    bgt     next                    @ 3 >  signed
    b       skip
    blo     next                    @ 4 <  unsigned
    b       skip
    bhi     next                    @ 5 >  unsigned
    b       skip
c_and:
    tst     r5, r4                  @ 6 any bit set
    bne     next
skip:                               @ false: skip the next n entries
    mov     r2, r2, lsl #16
    movs    r2, r2, lsr #16
    beq     next
6:  ldr     r1, [r0], #4
    cmp     r1, #0
    beq     done
    ldr     r3, [r0], #4
    movs    r1, r3, lsr #24
    addne   r0, r0, #4              @ value op: its operand
    bne     7f
    mov     r3, r3, lsl #16         @ write: its bytes
    mov     r3, r3, lsr #16
    add     r0, r0, r3
    add     r0, r0, #3
    bic     r0, r0, #3
7:  subs    r2, r2, #1
    bne     6b
    b       next

done:
    ldmfd   sp!, {r3, lr}
    msr     cpsr_f, r3
    bx      lr

reboot:
    mov     r0, #0x04000000
    mov     r1, #0
    add     r2, r0, #0x200
    strh    r1, [r2, #8]            @ IME = 0
    strh    r1, [r0, #0xBA]         @ stop DMA 0-3
    strh    r1, [r0, #0xC6]
    strh    r1, [r0, #0xD2]
    strh    r1, [r0, #0xDE]
    adr     r2, ram_start           @ the page switch must run from RAM
    adr     r3, ram_end
    mov     r4, #0x02000000
4:  ldr     r5, [r2], #4
    str     r5, [r4], #4
    cmp     r2, r3
    blo     4b
    mov     r4, #0x02000000
    bx      r4

    .align  2
ram_start:                          @ runs at 0x02000000
    mov     r0, #0xD200
    mov     r1, #0x1500
    mov     r2, #0x09000000
    add     r2, r2, #0xFE0000
    strh    r0, [r2]                @ unlock: 09FE0000 = D200
    mov     r2, #0x08000000
    strh    r1, [r2]                @         08000000 = 1500
    add     r2, r2, #0x20000
    strh    r0, [r2]                @         08020000 = D200
    add     r2, r2, #0x20000
    strh    r1, [r2]                @         08040000 = 1500
    mov     r3, #0
    mov     r2, #0x09000000
    add     r2, r2, #0x880000
    strh    r3, [r2]                @ ROM page 0: the EZ menu
    mov     r2, #0x09000000
    add     r2, r2, #0xFC0000
    strh    r1, [r2]                @ lock: 09FC0000 = 1500
    mov     r2, #0x03000000
    add     r2, r2, #0x7F00
    strb    r3, [r2, #0xFA]         @ SoftReset goes to ROM
    mov     r0, #0xFC
    svc     0x010000                @ RegisterRamReset (not WRAM)
    svc     0x000000                @ SoftReset -> 08000000
    .align  2
ram_end:

gbahook_flags:
    .word   0                       @ bit 0: R+A+B+Select+Start -> menu
gbahook_cheats:                     @ hook.c appends the cheat list here

    .align  2
gbahook_info:                       @ for hook.c: where the flags word is,
    .word   gbahook_flags - gbahook_core    @ and the code's length
    .word   gbahook_cheats - gbahook_core
