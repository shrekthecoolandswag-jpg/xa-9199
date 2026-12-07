#include <stdio.h>
#include <stdint.h>
#include <string.h>

int main(void)
{
    /* Scan system DLL region 0x91500000..0x91700000 for "FH1HITS!" */
    const uint8_t *found = NULL;
    for (uint32_t addr = 0x91500000; addr < 0x91700000; addr += 4) {
        const uint8_t *p = (const uint8_t *)addr;
        if (p[0]=='F' && p[1]=='H' && p[2]=='1' && p[3]=='H' &&
            p[4]=='I' && p[5]=='T' && p[6]=='S' && p[7]=='!') {
            found = p;
            break;
        }
    }

    const char *paths[3] = { "Usb:\\fh1_hits.txt", "Usb0:\\fh1_hits.txt", "Hdd1:\\fh1_hits.txt" };
    FILE *f = NULL;
    for (int i = 0; i < 3 && !f; i++) f = fopen(paths[i], "w");
    if (!f) return 1;

    if (!found) {
        fprintf(f, "FH1HITS! block not found in 0x91500000..0x91700000\r\n");
        fclose(f);
        return 0;
    }

    const uint8_t *krnl_hits = found + 16;
    const uint8_t *xam_hits  = found + 16 + 1200;
    fprintf(f, "=== FH1 POST-9199 ORDINAL HITS ===\r\n");
    int kcnt = 0, xcnt = 0;
    for (int i = 0; i < 1200; i++) {
        if (krnl_hits[i]) { fprintf(f, "xboxkrnl.exe ord %d (0x%X)\r\n", i, i); kcnt++; }
    }
    for (int i = 0; i < 1500; i++) {
        if (xam_hits[i])  { fprintf(f, "xam.xex      ord %d (0x%X)\r\n", i, i); xcnt++; }
    }
    fprintf(f, "Total: krnl=%d xam=%d\r\n", kcnt, xcnt);
    fclose(f);
    return 0;
}
