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

.globl xam_stub_2181
xam_stub_2181:
    lis 11, -32761
    ori 11, 11, 1167
    cmpwi 3, 0
    beq 1f
    li 10, 0
    stw 10, 0(3)
    stw 10, 4(3)
    stw 10, 8(3)
    stw 11, 12(3)
    stw 10, 16(3)
    stw 10, 20(3)
1:
    mr 3, 11
    blr

.data
.align 2
.globl g_krnl_stub_table
g_krnl_stub_table:
""")
    for _ in range(1200):
        f.write("    .long stub_missing_ordinal\n")
    f.write(".globl g_xam_stub_table\ng_xam_stub_table:\n")
    for i in range(2500):
        if i == 2180: # ordinal 2181 (Base=1 -> index 2180)
            f.write("    .long xam_stub_2181\n")
        elif i >= 2100:
            f.write("    .long stub_xam_notconn\n")
        else:
            f.write("    .long stub_missing_ordinal\n")
