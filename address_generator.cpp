#include <stdio.h>
#include <cmath>

int main(void) {
    FILE *f = fopen("addresses.txt", "w");
    for (int i = 0; i < 1000; i++) {
        unsigned int addr = rand() % 65536;
        fprintf(f, "%d\n", addr);
    }
    fclose(f);
    return 0;
}