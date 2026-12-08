/* Experimental hkp app — writes a launch marker and exits 0. */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

int main(void)
{
    const char *path = "/media/flash/userdata/harukaze/PROOF-hkp-ran";
    FILE *f = fopen(path, "w");
    if (!f) return 2;
    fprintf(f, "HaruKaze experimental hkp launched at %ld\n", (long)time(NULL));
    fclose(f);
    printf("HKP-PROBE-OK\n");
    return 0;
}
