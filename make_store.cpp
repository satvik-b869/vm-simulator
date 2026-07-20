#include <stdio.h>
int main(void) {
    FILE *f = fopen("BACKING_STORE.bin", "wb");
    for (int i = 0; i < 256 * 256; i++) {
        signed char b = (signed char)(i % 251);
        fwrite(&b, 1, 1, f);
    }
    fclose(f);
    return 0;
}