KRNL_ORDS = [781, 784, 785, 786, 788, 789, 792, 799, 803, 804, 818, 820, 821, 845, 848, 849, 851, 853, 855]
XAM_ORDS  = [971, 972, 973, 977, 1131, 1136, 1143, 1146, 1154, 1155, 1156, 1157, 1175, 1189,
             1670, 2017, 2121, 2122, 2147, 2149, 2153, 2154, 2157, 2160, 2163, 2176, 2177, 2179, 2181, 2197]

with open("fh1_stubs.s", "w") as f:
    f.write(""".data
.align 4
.globl g_fh1_krnl_hits
g_fh1_krnl_hits:
    .space 32
.globl g_fh1_xam_hits
g_fh1_xam_hits:
    .space 32

.text
.globl stub_missing_ordinal
stub_missing_ordinal:
    li 3, 0
    blr

.globl stub_xam_notconn
stub_xam_notconn:
    lis 3, -32761
    ori 3, 3, 1167
    blr
""")
    for idx, o in enumerate(KRNL_ORDS):
        f.write(f".globl kstub_{o}\nkstub_{o}:\n    lis 11, g_fh1_krnl_hits@ha\n    li 10, 1\n    stb 10, g_fh1_krnl_hits@l+{idx}(11)\n    li 3, 0\n    blr\n")
    for idx, o in enumerate(XAM_ORDS):
        f.write(f".globl xstub_{o}\nxstub_{o}:\n    lis 11, g_fh1_xam_hits@ha\n    li 10, 1\n    stb 10, g_fh1_xam_hits@l+{idx}(11)\n    lis 3, -32761\n    ori 3, 3, 1167\n    blr\n")

    kmap = {o: f"kstub_{o}" for o in KRNL_ORDS}
    xmap = {o: f"xstub_{o}" for o in XAM_ORDS}
    f.write(".data\n.align 2\n.globl g_krnl_stub_table\ng_krnl_stub_table:\n")
    for i in range(1200):
        f.write(f"    .long {kmap.get(i, 'stub_missing_ordinal')}\n")
    f.write(".globl g_xam_stub_table\ng_xam_stub_table:\n")
    for i in range(2500):
        f.write(f"    .long {xmap.get(i, 'stub_xam_notconn')}\n")
