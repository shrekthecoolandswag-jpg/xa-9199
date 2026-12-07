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
    NV64_THUNK Fh1GetProcHook, Fh1GetProcHookC
    NV64_THUNK Fh1SysUpdateHook, Fh1SysUpdateHookC
    NV64_THUNK Fh1UpdateDialogHook, Fh1UpdateDialogHookC
    NV64_THUNK Fh1LoadImgHook, Fh1LoadImgHookC
    NV64_THUNK Fh1LoadExecHook, Fh1LoadExecHookC

    .text
    .globl xa_trampolines
    .p2align 4
xa_trampolines:
    .space 8 * 30 * 4
