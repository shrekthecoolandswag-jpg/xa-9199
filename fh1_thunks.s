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
    NV64_THUNK Fh1ThreadHook, Fh1ThreadHookC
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
    mflr 12
    stwu 1, -32(1)
    stw 12, 28(1)
    stw 29, 16(1)
    stw 30, 20(1)
    stw 31, 24(1)
    mr 31, 3
    mr 30, 4
    mr 29, 5
    li 0, 0x17
    sc
    cmpwi 3, 0
    bge 9f
    rlwinm 11, 29, 0, 16, 31
    bl 0f
    .long g_hv17_cnt
    .long g_hv17_ords
0:
    mflr 12
    lwz 9, 4(12)
    lwz 12, 0(12)
    lwz 10, 0(12)
    cmplwi 10, 64
    bge 1f
    slwi 8, 10, 2
    stwx 11, 9, 8
    addi 10, 10, 1
    stw 10, 0(12)
1:
    cmplwi 11, 799
    li 5, 399
    beq 4f
    cmplwi 11, 803
    li 5, 400
    beq 4f
    cmplwi 11, 804
    li 5, 401
    beq 4f
    b 5f
4:
    rlwimi 5, 29, 0, 0, 15
    mr 3, 31
    mr 4, 30
    li 0, 0x17
    sc
    b 9f
5:
    li 12, 0x0050
    cmplwi 11, 845
    beq 8f
    li 12, 0x0058
    cmplwi 11, 2181
    beq 8f
    li 12, 0x0034
8:
    oris 12, 12, 0x8007
    oris 30, 30, 0x8000
    stw 12, 0(30)
    li 3, 0
9:
    lwz 12, 28(1)
    mtlr 12
    lwz 29, 16(1)
    lwz 30, 20(1)
    lwz 31, 24(1)
    addi 1, 1, 32
    blr

    .text
    .globl xa_trampolines
    .p2align 4
xa_trampolines:
    .space 8 * 30 * 4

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


