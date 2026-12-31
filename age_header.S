// age_header.S - ARM64 Linux kernel header shim
// Purpose: make ABL/TrustZone treat this as a valid Linux kernel image
//
// Standard ARM64 Image header layout (64 bytes):
//   code0/code1: executable instructions
//   text_offset: kernel text offset relative to load address (typically 0x80000)
//   image_size:  effective image size
//   magic:       "ARM\x64" = 0x644D5241

.section .text.boot, "ax"
.global arm64_header_trampoline
.type arm64_header_trampoline, %function
.align 6

arm64_header_trampoline:
    // === ARM64 Linux Image Header (64 bytes) ===
    // code0: b . + 0x40  (branch to trampoline after the 64-byte header)
    .word 0x14000010

    // code1: nop
    .word 0xD503201F

    // text_offset = 0
    .quad 0x00000000

    // image_size = 0 (boot.img header determines it; ABL does not read this field)
    .quad 0x00000000

    // flags = 0
    .quad 0x00000000

    // res2 - res4 = 0
    .quad 0x00000000
    .quad 0x00000000
    .quad 0x00000000

    // magic = "ARM\x64"
    .word 0x644D5241

    // res5 = 0
    .word 0x00000000

    // Ensure the header is exactly 64 bytes
    .balign 64

    // === Trampoline code ===
    // ABL passes the DTB address in x0 on entry; save it first
    adrp x11, dtb_addr_from_abl
    add  x11, x11, #:lo12:dtb_addr_from_abl
    str  x0, [x11]

    // Jump to age_main
    adr  x0, age_main
    br   x0

.size arm64_header_trampoline, . - arm64_header_trampoline

.section .data.boot, "aw"
// DTB address passed by ABL (x0 register)
.global dtb_addr_from_abl
.balign 8
dtb_addr_from_abl:
    .quad 0
