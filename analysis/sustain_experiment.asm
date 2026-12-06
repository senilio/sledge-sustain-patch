; Emulator-only overlay for the 2.5.2 DSP. The candidate P/X placements
; below have not been qualified on the instrument.
; Per slot: 0 = stock, 1 = deferred before a same-pitch retrigger,
; 2 = already released selectively. The allocator clears either marker.

markers equ $2fc5

        org p:$0df7
        jmp >track_retrigger
        nop

        org p:$0f39
        jmp >release_filter

        org p:$0f75
        jsr >assign_slot

        org y:$153b
        dc $400000+pedal

        org p:$2f8f           ; immediately after the stock updater's last write
pedal:
        tst a
        jne >$0da2
        jsr >$0da2
        clr b x:$0013,r4
        move #$06d2,r5
        move #>$1776,x0
        move #markers,r2
sweep:
        clr a x:(r5)+,x1
        add x1,a x1,r1
        jeq $0f48
        move x:(r1+7),n2
        move x:(r2+n2),a
        cmp #1,a
        bne sweep
        ; Stock CC64 has already cleared the pedal for both parts.
        move x:(r1+62),a
        cmp x0,a
        ble clear_marker
        move #2,b1
        move b1,x:(r2+n2)
        clr b
        move r1,y:(r4)+
        move x0,x:(r1+56)
        move x0,x:(r1+62)
        move x0,x:(r1+68)
        move x0,x:(r1+74)
        move b1,x:(r1+19)
        bra sweep
clear_marker:
        move b1,x:(r2+n2)
        bra sweep

track_retrigger:
        jsr $0dd4
        cmp x0,a               ; the bitmap word changed only if its bit was set
        jeq >$205a
        move x:(r0+395),a
        brclr #0,a1,$205a
        move x:(r0+58),a
        brset #0,a1,$205a      ; leave mono/legato on the stock path
        move x:$0024,b
        lsr #16,b
        and #$0f,b
        move x:$0025,x1
        or x1,b
        move b1,x1
        move r0,y0
        move #$06d2,r3
        move #markers,r1
        move #1,b1
mark_loop:
        clr a x:(r3)+,x0
        add x0,a x0,r4
        jeq >$205a
        move x:(r4+8),a
        cmp y0,a
        bne mark_loop
        move x:(r4+9),a
        move x:(r4+10),x0
        or x0,a
        cmp x1,a
        bne mark_loop
        move x:(r4+62),a
        cmp #$1776,a
        ble mark_loop
        move x:(r4+7),n1
        move b1,x:(r1+n1)
        bra mark_loop

assign_slot:
        move x:(r2+7),n1
        move #markers,r1
        clr a r0,x:(r3)+
        move x0,x:(r3)+
        move a,x:(r1+n1)
        move x:$0001,a1
        rts

release_filter:
        cmp y1,a
        jne $0f45
        move x:(r1+7),b
        add #markers,b
        move b1,r2
        move x:(r2),b
        cmp #2,b
        jeq $0f45
        clr b
        move b,x:(r2)
        jmp $0f3b
