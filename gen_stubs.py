with open("fh1_stubs.s", "w") as f:
    f.write(""".text
.globl stub_missing_ordinal
stub_missing_ordinal:
    li 3, 0
    blr

.globl stub_xam_notconn
stub_xam_notconn:
    lis 3, -32761
    ori 3, 3, 1167
    blr

.data
.align 2
.globl g_krnl_stub_table
g_krnl_stub_table:
""")
    for _ in range(1200):
        f.write("    .long stub_missing_ordinal\n")
    f.write(".globl g_xam_stub_table\ng_xam_stub_table:\n")
    for _ in range(2500):
        f.write("    .long stub_xam_notconn\n")
