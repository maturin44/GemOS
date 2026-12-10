.section .text.start
.global _start

_start:
    lui  sp, 0x10          # sp = 0x00010000 (top of 64 KiB BRAM)
    addi sp, sp, -16       # 16-byte aligned: 0x0000FFF0
    call main
1:
    ebreak
    j    1b
