// Velocity Boot's pictures and words (tools/boot/bake.py), in the program
    .section .rodata
    .balign 16
    .globl vb_art
vb_art:
    .incbin "art.bin"
    .byte 0
    .section .note.GNU-stack, "", @progbits
