# SPDX-License-Identifier: GPL-3.0-or-later

    .macro NV64_THUNK name, target
    .text
    .globl \name
    .p2align 2
\name:
    mflr 0
    stwu 1, -176(1)
    stw 0, 168(1)
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    std \r, (16 + (\r - 14) * 8)(1)
    .endr
    bl \target
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    ld \r, (16 + (\r - 14) * 8)(1)
    .endr
    lwz 0, 168(1)
    mtlr 0
    addi 1, 1, 176
    blr
    .endm

    NV64_THUNK DllMain, DllMainC
    NV64_THUNK Fh1NotifyThread, Fh1NotifyThreadC
    NV64_THUNK Fh1SysFlushThread, Fh1SysFlushThreadC
    NV64_THUNK Fh1CrashFlush, Fh1CrashFlushC
    NV64_THUNK Fh1StartExecHook, Fh1StartExecHookC
    NV64_THUNK Fh1LaunchTitleHook, Fh1LaunchTitleHookC
    .text
    .globl Fh1ThreadHook
    .p2align 2
Fh1ThreadHook:
    mflr 0
    stwu 1, -240(1)
    stw 0, 224(1)
    std 3, 16(1)
    std 4, 24(1)
    std 5, 32(1)
    std 6, 40(1)
    std 7, 48(1)
    std 8, 56(1)
    std 9, 64(1)
    std 10, 72(1)
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    std \r, (80 + (\r - 14) * 8)(1)
    .endr
    mr 3, 8
    mr 4, 9
    bl Fh1ThreadPreC
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    ld \r, (80 + (\r - 14) * 8)(1)
    .endr
    ld 3, 16(1)
    ld 4, 24(1)
    ld 5, 32(1)
    ld 6, 40(1)
    ld 7, 48(1)
    ld 8, 56(1)
    ld 9, 64(1)
    ld 10, 72(1)
    lwz 0, 224(1)
    mtlr 0
    addi 1, 1, 240
    lis 11, (d_thread + 24)@ha
    lwz 11, (d_thread + 24)@l(11)
    mtctr 11
    bctr
    NV64_THUNK Fh1Thread255Hook, Fh1Thread255HookC
    NV64_THUNK Fh1EntryProbe, Fh1EntryProbeC
    NV64_THUNK Fh1GetProcHook, Fh1GetProcHookC
    NV64_THUNK Fh1XexpGetProcHook, Fh1XexpGetProcHookC
    NV64_THUNK Fh1HvResolveHook, Fh1HvResolveHookC
    NV64_THUNK Fh1Hv18Hook, Fh1Hv18HookC

    .text
    .globl call_hv_resolve_17
    .p2align 2
call_hv_resolve_17:
    li 0, 0x17
    sc
    blr
    NV64_THUNK Fh1SysUpdateHook, Fh1SysUpdateHookC
    NV64_THUNK Fh1UpdateDialogHook, Fh1UpdateDialogHookC
    NV64_THUNK Fh1LoadImgHook, Fh1LoadImgHookC
    NV64_THUNK Fh1LoadExecHook, Fh1LoadExecHookC
    NV64_THUNK Fh1GetProcHook4D, Fh1GetProcHook4DC
    NV64_THUNK Fh1BugCheck, Fh1BugCheckC
    NV64_THUNK Fh1KeBugCheckExHook, Fh1KeBugCheckExHookC
    .text
    .globl Fh1TermTitleHook
    .p2align 2
Fh1TermTitleHook:
    mflr 0
    stwu 1, -240(1)
    stw 0, 224(1)
    std 3, 16(1)
    std 4, 24(1)
    std 5, 32(1)
    std 6, 40(1)
    std 7, 48(1)
    std 8, 56(1)
    std 9, 64(1)
    std 10, 72(1)
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    std \r, (80 + (\r - 14) * 8)(1)
    .endr
    mr 4, 0
    addi 5, 1, 240
    bl Fh1TermTitlePreC
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    ld \r, (80 + (\r - 14) * 8)(1)
    .endr
    ld 3, 16(1)
    ld 4, 24(1)
    ld 5, 32(1)
    ld 6, 40(1)
    ld 7, 48(1)
    ld 8, 56(1)
    ld 9, 64(1)
    ld 10, 72(1)
    lwz 0, 224(1)
    mtlr 0
    addi 1, 1, 240
    lis 11, (d_termtitle + 24)@ha
    lwz 11, (d_termtitle + 24)@l(11)
    mtctr 11
    bctr

    .text
    .globl Fh1RaiseExcHook
    .p2align 2
Fh1RaiseExcHook:
    mflr 0
    stwu 1, -240(1)
    stw 0, 224(1)
    std 3, 16(1)
    std 4, 24(1)
    std 5, 32(1)
    std 6, 40(1)
    std 7, 48(1)
    std 8, 56(1)
    std 9, 64(1)
    std 10, 72(1)
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    std \r, (80 + (\r - 14) * 8)(1)
    .endr
    mr 4, 0
    bl Fh1RaiseExcPreC
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    ld \r, (80 + (\r - 14) * 8)(1)
    .endr
    ld 3, 16(1)
    ld 4, 24(1)
    ld 5, 32(1)
    ld 6, 40(1)
    ld 7, 48(1)
    ld 8, 56(1)
    ld 9, 64(1)
    ld 10, 72(1)
    lwz 0, 224(1)
    mtlr 0
    addi 1, 1, 240
    lis 11, (d_raiseexc + 24)@ha
    lwz 11, (d_raiseexc + 24)@l(11)
    mtctr 11
    bctr

    .text
    .globl Fh1NotifyUiHook
    .p2align 2
Fh1NotifyUiHook:
    mflr 0
    stwu 1, -240(1)
    stw 0, 224(1)
    std 3, 16(1)
    std 4, 24(1)
    std 5, 32(1)
    std 6, 40(1)
    std 7, 48(1)
    std 8, 56(1)
    std 9, 64(1)
    std 10, 72(1)
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    std \r, (80 + (\r - 14) * 8)(1)
    .endr
    mr 7, 0
    bl Fh1NotifyUiPreC
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    ld \r, (80 + (\r - 14) * 8)(1)
    .endr
    ld 3, 16(1)
    ld 4, 24(1)
    ld 5, 32(1)
    ld 6, 40(1)
    ld 7, 48(1)
    ld 8, 56(1)
    ld 9, 64(1)
    ld 10, 72(1)
    lwz 0, 224(1)
    mtlr 0
    addi 1, 1, 240
    lis 11, (d_notify + 24)@ha
    lwz 11, (d_notify + 24)@l(11)
    mtctr 11
    bctr

    .text
    .globl Fh1Hv18Impl
    .p2align 2
Fh1Hv18Impl:
    lis 11, 0x5845
    ori 11, 11, 0x5832
    mr 10, 3
    rlwinm 9, 10, 4, 28, 31
    cmplwi 6, 9, 8
    beq 6, 1f
    cmplwi 6, 9, 10
    bne 6, 3f
1:
    lwz 12, 0(10)
    cmpw 12, 11
    bne 3f
    li 9, 64
    mtctr 9
    lis 11, 0x203C
    ori 11, 11, 0xD600
2:
    lwz 12, 0(10)
    cmpw 12, 11
    bne 4f
    lis 12, 0x2023
    ori 12, 12, 0xEF00
    stw 12, 0(10)
4:
    addi 10, 10, 4
    bdnz 2b
    sync
3:
    li 0, 0x18
    sc
    blr

    .text
    .globl Fh1Hv17Impl
    .p2align 2
Fh1Hv17Impl:
    mflr 0
    stwu 1, -176(1)
    stw 0, 168(1)
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    std \r, (16 + (\r - 14) * 8)(1)
    .endr
    addi 6, 31, 4
    bl Fh1Hv17HookC
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    ld \r, (16 + (\r - 14) * 8)(1)
    .endr
    lwz 0, 168(1)
    mtlr 0
    addi 1, 1, 176
    blr

    .text
    .globl xa_trampolines
    .p2align 4
xa_trampolines:
    .space 12 * 30 * 4

# xa_kcall9(args, fn): calls kernel function fn with the nine u32 arguments at args.
# The 360 ABI reads a ninth argument from its 8-byte parameter slot, low word at
# 0x54(r1); clang puts stack arguments elsewhere (96(r1)), so the kernel would read
# whatever lies at 0x54. args[0..7] go in r3-r10, args[8] into that slot. Taking only
# register arguments keeps clang's own stack-argument layout out of it. The frame covers
# the parameter slots the callee may spill to; LR is kept above them.
    .text
    .globl xa_kcall9
    .p2align 2
xa_kcall9:
    mflr 0
    stwu 1, -112(1)
    stw 0, 104(1)
    mtctr 4
    li 0, 0
    stw 0, 0x50(1)
    lwz 0, 32(3)
    stw 0, 0x54(1)
    lwz 4, 4(3)
    lwz 5, 8(3)
    lwz 6, 12(3)
    lwz 7, 16(3)
    lwz 8, 20(3)
    lwz 9, 24(3)
    lwz 10, 28(3)
    lwz 3, 0(3)
    bctrl
    lwz 0, 104(1)
    mtlr 0
    addi 1, 1, 112
    blr



    .text
    .globl Fh1MissCommon
    .p2align 2
Fh1MissCommon:
    mflr 12
    stwu 1, -176(1)
    stw 12, 168(1)
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    std \r, (16 + (\r - 14) * 8)(1)
    .endr
    mr 6, 4
    mr 5, 3
    mr 4, 12
    mr 3, 11
    bl Fh1MissLogC
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    ld \r, (16 + (\r - 14) * 8)(1)
    .endr
    lwz 12, 168(1)
    mtlr 12
    addi 1, 1, 176
    lis 11, 0x8012
    ori 11, 11, 0xBB04
    mtctr 11
    bctr

    .macro MISS_STUB sym, hi, lo
    .text
    .globl \sym
    .p2align 2
\sym:
    lis 11, \hi
    ori 11, 11, \lo
    b Fh1MissCommon
    .endm
    MISS_STUB Fh1MissK_781, 0x0000, 781
    MISS_STUB Fh1MissK_784, 0x0000, 784
    MISS_STUB Fh1MissK_785, 0x0000, 785
    MISS_STUB Fh1MissK_786, 0x0000, 786
    MISS_STUB Fh1MissK_788, 0x0000, 788
    MISS_STUB Fh1MissK_789, 0x0000, 789
    MISS_STUB Fh1MissK_818, 0x0000, 818
    MISS_STUB Fh1MissK_820, 0x0000, 820
    MISS_STUB Fh1MissK_821, 0x0000, 821
    MISS_STUB Fh1MissK_848, 0x0000, 848
    MISS_STUB Fh1MissK_849, 0x0000, 849
    MISS_STUB Fh1MissK_851, 0x0000, 851
    MISS_STUB Fh1MissK_853, 0x0000, 853
    MISS_STUB Fh1MissK_855, 0x0000, 855
    MISS_STUB Fh1MissX_685, 0x0001, 685
    MISS_STUB Fh1MissX_854, 0x0001, 854
    MISS_STUB Fh1MissX_1131, 0x0001, 1131
    MISS_STUB Fh1MissX_1136, 0x0001, 1136
    MISS_STUB Fh1MissX_1143, 0x0001, 1143
    MISS_STUB Fh1MissX_1146, 0x0001, 1146
    MISS_STUB Fh1MissX_1154, 0x0001, 1154
    MISS_STUB Fh1MissX_1155, 0x0001, 1155
    MISS_STUB Fh1MissX_1156, 0x0001, 1156
    MISS_STUB Fh1MissX_1157, 0x0001, 1157
    MISS_STUB Fh1MissX_1175, 0x0001, 1175
    MISS_STUB Fh1MissX_1189, 0x0001, 1189
    MISS_STUB Fh1MissX_1670, 0x0001, 1670
    MISS_STUB Fh1MissX_2017, 0x0001, 2017
    MISS_STUB Fh1MissX_2121, 0x0001, 2121
    MISS_STUB Fh1MissX_2122, 0x0001, 2122
    MISS_STUB Fh1MissX_2147, 0x0001, 2147
    MISS_STUB Fh1MissX_2149, 0x0001, 2149
    MISS_STUB Fh1MissX_2153, 0x0001, 2153
    MISS_STUB Fh1MissX_2154, 0x0001, 2154
    MISS_STUB Fh1MissX_2157, 0x0001, 2157
    MISS_STUB Fh1MissX_2160, 0x0001, 2160
    MISS_STUB Fh1MissX_2163, 0x0001, 2163
    MISS_STUB Fh1MissX_2176, 0x0001, 2176
    MISS_STUB Fh1MissX_2177, 0x0001, 2177
    MISS_STUB Fh1MissX_2179, 0x0001, 2179
    MISS_STUB Fh1MissK_800, 0x0000, 800
    MISS_STUB Fh1MissK_801, 0x0000, 801
    MISS_STUB Fh1MissK_802, 0x0000, 802
    MISS_STUB Fh1MissK_844, 0x0000, 844
    MISS_STUB Fh1MissX_425, 0x0001, 425
    MISS_STUB Fh1MissX_732, 0x0001, 732
    MISS_STUB Fh1MissX_971, 0x0001, 971
    MISS_STUB Fh1MissX_972, 0x0001, 972
    MISS_STUB Fh1MissX_973, 0x0001, 973
    MISS_STUB Fh1MissX_977, 0x0001, 977
    MISS_STUB Fh1MissX_1166, 0x0001, 1166
    MISS_STUB Fh1MissX_1168, 0x0001, 1168
    MISS_STUB Fh1MissX_2197, 0x0001, 2197
    MISS_STUB Fh1MissX_2269, 0x0001, 2269

    .text
    .globl Fh1GenericMissHook
    .p2align 2
Fh1GenericMissHook:
    lis 11, 0x0009
    ori 11, 11, 0x9999
    b Fh1MissCommon

    .text
    .globl Fh1DirtyDiscHook
    .p2align 2
Fh1DirtyDiscHook:
    mflr 0
    stwu 1, -176(1)
    stw 0, 168(1)
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    std \r, (16 + (\r - 14) * 8)(1)
    .endr
    mr 6, 0
    bl Fh1DirtyDiscHookC
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    ld \r, (16 + (\r - 14) * 8)(1)
    .endr
    lwz 0, 168(1)
    mtlr 0
    addi 1, 1, 176
    blr


    .text
    .globl Fh1GenCommon
    .p2align 2
Fh1GenCommon:
    mflr 12
    stwu 1, -176(1)
    stw 12, 168(1)
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    std \r, (16 + (\r - 14) * 8)(1)
    .endr
    mr 6, 4
    mr 5, 3
    mr 4, 12
    mr 3, 11
    bl Fh1GenMissLogC
    .irp r, 14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    ld \r, (16 + (\r - 14) * 8)(1)
    .endr
    lwz 12, 168(1)
    mtlr 12
    addi 1, 1, 176
    lis 11, 0x8012
    ori 11, 11, 0xBB04
    mtctr 11
    bctr

    .text
    .globl Fh1GenTable
    .p2align 2
Fh1GenTable:
    li 11, 0
    b Fh1GenCommon
    li 11, 1
    b Fh1GenCommon
    li 11, 2
    b Fh1GenCommon
    li 11, 3
    b Fh1GenCommon
    li 11, 4
    b Fh1GenCommon
    li 11, 5
    b Fh1GenCommon
    li 11, 6
    b Fh1GenCommon
    li 11, 7
    b Fh1GenCommon
    li 11, 8
    b Fh1GenCommon
    li 11, 9
    b Fh1GenCommon
    li 11, 10
    b Fh1GenCommon
    li 11, 11
    b Fh1GenCommon
    li 11, 12
    b Fh1GenCommon
    li 11, 13
    b Fh1GenCommon
    li 11, 14
    b Fh1GenCommon
    li 11, 15
    b Fh1GenCommon
    li 11, 16
    b Fh1GenCommon
    li 11, 17
    b Fh1GenCommon
    li 11, 18
    b Fh1GenCommon
    li 11, 19
    b Fh1GenCommon
    li 11, 20
    b Fh1GenCommon
    li 11, 21
    b Fh1GenCommon
    li 11, 22
    b Fh1GenCommon
    li 11, 23
    b Fh1GenCommon
    li 11, 24
    b Fh1GenCommon
    li 11, 25
    b Fh1GenCommon
    li 11, 26
    b Fh1GenCommon
    li 11, 27
    b Fh1GenCommon
    li 11, 28
    b Fh1GenCommon
    li 11, 29
    b Fh1GenCommon
    li 11, 30
    b Fh1GenCommon
    li 11, 31
    b Fh1GenCommon
    li 11, 32
    b Fh1GenCommon
    li 11, 33
    b Fh1GenCommon
    li 11, 34
    b Fh1GenCommon
    li 11, 35
    b Fh1GenCommon
    li 11, 36
    b Fh1GenCommon
    li 11, 37
    b Fh1GenCommon
    li 11, 38
    b Fh1GenCommon
    li 11, 39
    b Fh1GenCommon
    li 11, 40
    b Fh1GenCommon
    li 11, 41
    b Fh1GenCommon
    li 11, 42
    b Fh1GenCommon
    li 11, 43
    b Fh1GenCommon
    li 11, 44
    b Fh1GenCommon
    li 11, 45
    b Fh1GenCommon
    li 11, 46
    b Fh1GenCommon
    li 11, 47
    b Fh1GenCommon
    li 11, 48
    b Fh1GenCommon
    li 11, 49
    b Fh1GenCommon
    li 11, 50
    b Fh1GenCommon
    li 11, 51
    b Fh1GenCommon
    li 11, 52
    b Fh1GenCommon
    li 11, 53
    b Fh1GenCommon
    li 11, 54
    b Fh1GenCommon
    li 11, 55
    b Fh1GenCommon
    li 11, 56
    b Fh1GenCommon
    li 11, 57
    b Fh1GenCommon
    li 11, 58
    b Fh1GenCommon
    li 11, 59
    b Fh1GenCommon
    li 11, 60
    b Fh1GenCommon
    li 11, 61
    b Fh1GenCommon
    li 11, 62
    b Fh1GenCommon
    li 11, 63
    b Fh1GenCommon
