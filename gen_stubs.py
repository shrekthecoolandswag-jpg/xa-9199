with open("fh1_stubs.s", "w") as f:
    f.write(".text\n.globl stub_missing_ordinal\nstub_missing_ordinal:\n    li 3, 0\n    blr\n")
    for prefix, count in (("krnl_stub_", 1200), ("xam_stub_", 1500)):
        for i in range(count):
            f.write(f".globl {prefix}{i}\n{prefix}{i}:\n    li 3, 0\n    blr\n")
