with open("fh1_stubs.s", "w") as f:
    f.write(""".data
.align 4
.globl g_fh1_hit_block
g_fh1_hit_block:
    .ascii "FH1HITS!"
    .long 1200
    .long 1500
.globl g_krnl_hits
g_krnl_hits:
    .space 1200
.globl g_xam_hits
g_xam_hits:
    .space 1500

.text
.globl stub_missing_ordinal
stub_missing_ordinal:
    li 3, 0
    blr
""")
    for i in range(1200):
        f.write(f"""
.globl krnl_stub_{i}
krnl_stub_{i}:
    lis 11, g_krnl_hits@ha
    li 10, 1
    stb 10, g_krnl_hits@l+{i}(11)
    li 3, 0
    blr
""")
    for i in range(1500):
        f.write(f"""
.globl xam_stub_{i}
xam_stub_{i}:
    lis 11, g_xam_hits@ha
    li 10, 1
    stb 10, g_xam_hits@l+{i}(11)
    lis 3, -32761
    ori 3, 3, 1167
    blr
""")
    f.write(".data\n.align 2\n")
    for tbl, prefix, count in (("g_krnl_stub_table", "krnl_stub_", 1200), ("g_xam_stub_table", "xam_stub_", 1500)):
        f.write(f".globl {tbl}\n{tbl}:\n")
        for i in range(count):
            f.write(f"    .long {prefix}{i}\n")
