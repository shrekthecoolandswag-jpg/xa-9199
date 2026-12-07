#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <xecore/xboxkrnl.h>

extern void XamLoaderLaunchTitle(const char *path, uint32_t flags);

static void mount_usb(const char *dev)
{
    ANSI_STRING link = { 8, 9, "\\??\\Usb:" };
    ANSI_STRING target = { (uint16_t)strlen(dev), (uint16_t)(strlen(dev) + 1), (char *)dev };
    ObDeleteSymbolicLink(&link);
    ObCreateSymbolicLink(&link, &target);
}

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

    const char *devs[3] = { "\\Device\\Mass0", "\\Device\\Mass1", "\\Device\\Harddisk0\\Partition1" };
    for (int d = 0; d < 3; d++) {
        mount_usb(devs[d]);
        FILE *f = fopen("Usb:\\fh1_hits.txt", "w");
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
