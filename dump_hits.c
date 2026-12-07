#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <xecore/xboxkrnl.h>

extern void XamLoaderLaunchTitle(const char *path, uint32_t flags);

int main(void)
{
    const uint8_t *found = NULL;
    for (uint32_t addr = 0x91500000; addr < 0x91700000; addr += 4) {
        const uint8_t *p = (const uint8_t *)addr;
        if (p[0]=='F' && p[1]=='H' && p[2]=='1' && p[3]=='H' &&
            p[4]=='I' && p[5]=='T' && p[6]=='S' && p[7]=='!') {
            found = p;
            break;
        }
    }

    const char *links[3] = { "\\??\\Fh0:", "\\??\\Fh1:", "\\??\\Fh2:" };
    const char *devs[3]  = { "\\Device\\Mass0", "\\Device\\Mass1", "\\Device\\Harddisk0\\Partition1" };
    const char *fpaths[3]= { "Fh0:\\fh1_hits.txt", "Fh1:\\fh1_hits.txt", "Fh2:\\fh1_hits.txt" };

    for (int d = 0; d < 3; d++) {
        ANSI_STRING link = { (uint16_t)strlen(links[d]), (uint16_t)(strlen(links[d]) + 1), (char *)links[d] };
        ANSI_STRING targ = { (uint16_t)strlen(devs[d]),  (uint16_t)(strlen(devs[d]) + 1),  (char *)devs[d] };
        ObCreateSymbolicLink(&link, &targ);

        FILE *f = fopen(fpaths[d], "w");
        if (!f) continue;

        if (!found) {
            fprintf(f, "FH1HITS! block not found in 0x91500000..0x91700000\r\n");
            fclose(f);
            break;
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
        break;
    }

    XamLoaderLaunchTitle("", 0);
    return 0;
}
