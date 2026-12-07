with open("fh1_stubs.s", "w") as f:
    f.write(".text\n.globl stub_missing_ordinal\nstub_missing_ordinal:\n    li 3, 0\n    blr\n")
    for i in range(1200):
        f.write(f".globl krnl_stub_{i}\nkrnl_stub_{i}:\n    li 3, 0\n    blr\n")
    for i in range(1500):
        # Return 0x8007048F (E_NUI_NOTCONNECTED / ERROR_DEVICE_NOT_CONNECTED) so NUI/Kinect skips init instead of hanging
        f.write(f".globl xam_stub_{i}\nxam_stub_{i}:\n    lis 3, -32761\n    ori 3, 3, 1167\n    blr\n")
    f.write(".data\n.align 2\n")
    for tbl, prefix, count in (("g_krnl_stub_table", "krnl_stub_", 1200), ("g_xam_stub_table", "xam_stub_", 1500)):
        f.write(f".globl {tbl}\n{tbl}:\n")
        for i in range(count):
            f.write(f"    .long {prefix}{i}\n")
