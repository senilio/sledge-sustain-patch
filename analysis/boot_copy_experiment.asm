; Emulator-only handoff after the stock NAND reader has jumped to P:$0000.
        org p:$2f18
        move #$c700,r0
        move #$2f8f,r1
        clr b
        do #109,copied
        move y:(r0),x0
        move b1,y:(r0)+
        movem x0,p:(r1)+
copied:
        move #>$010d,x0
        movem x0,p:$0001
        jmp $010d
