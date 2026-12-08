// ARMv7 Thumb, offsets relative to the v25.8 toolbar dispatcher at 0x2106200.
.syntax unified
.thumb
.text

// A separate pool keeps the instruction stream compact.
.macro pointer reg, literal
    ldr.w \reg, .Lliteral_\literal
    add \reg, pc
.Lafter_\literal:
.endm

.macro pool name, target
.Lliteral_\name:
    .word \target - (0x2106200 + (.Lafter_\name - .Lbase) + 2)
.endm

.macro call name
    pointer ip, \name
    blx ip
.endm

.Lbase:
.org 0x0c
    bhi.n .Lshow_hint
.org 0x1e
.Ldefault:
.org 0x30
.Lshow_hint:
    cmp r5, #5
    bne.n .Ldefault
    // The dispatcher saved r4/r5/lr and left the stack 8-byte aligned.
    // Reuse the existing text item. Reserve room for QString and the
    // fifth argument to QCoreApplication::translate.
    sub sp, #8
    b.w .Lmake_text

.Ldisplay:
    ldr.w r0, [r4, #0x690]
    adds r0, #8
    vldr s0, .Lx
    vldr s1, .Ly
    call set_pos
    ldr.w r0, [r4, #0x690]
    adds r0, #8
    movs r1, #1
    call set_visible
    add sp, #8
    b.n .Ldefault
    .p2align 2
.Lx:
    .float 72.0
.Ly:
    .float 330.0
    pool set_pos, 0x9a680
    pool set_visible, 0x92130
.Ldisplay_end:

.org 0x668
.Lmake_text:
    // Ask the active translator for the factory SET prompt. The pinned
    // English catalogue translates it, while Chinese returns the source.
    mov.w r3, #-1
    str r3, [sp]
    pointer r1, context
    pointer r2, source
    movs r3, #0
    add r0, sp, #4
    call translate
    add r0, sp, #4
    pointer r1, original
    call is_chinese
    mov r5, r0
    add r0, sp, #4
    call destroy_translation
    adr.w r1, .Lchinese
    cbnz r5, .Lconstruct
    adr.w r1, .Lenglish
.Lconstruct:
    add r0, sp, #4
    mov.w r2, #-1
    call utf8
    ldr.w r0, [r4, #0x690]
    add r1, sp, #4
    call set_text
    add r0, sp, #4
    call destroy_hint
    b.w .Ldisplay
    .p2align 2
    pool context, 0x179138          // TrMenu
    pool source, 0x179c68           // 按「SET」进入
    pool original, 0x179c68
    pool translate, 0x991b8         // QCoreApplication::translate
    pool is_chinese, 0x97934        // QString::operator==(char const*)
    pool destroy_translation, 0x99d0c
    pool utf8, 0x94194              // QString::fromUtf8
    pool set_text, 0x94a18          // QGraphicsTextItem::setPlainText
    pool destroy_hint, 0x99d0c
.Lmake_text_end:

.org 0x88c
.Lchinese:
    .asciz "按SET进入HaruKaze"
.Lenglish:
    .asciz "Press SET to enter HaruKaze"

