with open("fh1_stubs.s", "w") as f:
    f.write(".text\n.globl stub_missing_ordinal\nstub_missing_ordinal:\n    li 3, 0\n    blr\n")
    for prefix, count in (("krnl_stub_", 1200), ("xam_stub_", 1500)):
        for i in range(count):
            f.write(f".globl {prefix}{i}\n{prefix}{i}:\n    li 3, 0\n    blr\n")
    f.write(".data\n.align 2\n")
    for tbl, prefix, count in (("g_krnl_stub_table", "krnl_stub_", 1200), ("g_xam_stub_table", "xam_stub_", 1500)):
        f.write(f".globl {tbl}\n{tbl}:\n")
        for i in range(count):
            f.write(f"    .long {prefix}{i}\n")
