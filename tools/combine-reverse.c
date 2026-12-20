/* Combine parallel ROM dumps. First input supplies the most significant bits. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FILES 256

static unsigned int reverse_byte(unsigned int x)
{
    x = ((x & 0x55u) << 1) | ((x >> 1) & 0x55u);
    x = ((x & 0x33u) << 2) | ((x >> 2) & 0x33u);
    return ((x & 0x0fu) << 4) | ((x >> 4) & 0x0fu);
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s -1|-2|-4|-8 [-r] [-s shift] file... > output.bin\n"
        "  -1  8 files, one bit per input byte\n"
        "  -2  4 files, two bits per input byte\n"
        "  -4  2 files, four bits per input byte\n"
        "  -8  2 or more files, byte interleaving\n"
        "  -r  reverse the bit order in every input byte\n"
        "  -s  select bits starting at this bit (default 0)\n"
        "      first file supplies the most significant bits (or first byte)\n",
        prog);
}

int main(int argc, char **argv)
{
    FILE *in[MAX_FILES];
    unsigned int bits, shift = 0, mask;
    int n, first = 2, i, c[MAX_FILES], eof, reverse = 0;
    unsigned long long offset = 0;

    if (argc < 3 || strlen(argv[1]) != 2 || argv[1][0] != '-' ||
        !strchr("1248", argv[1][1])) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }
    bits = (unsigned int)(argv[1][1] - '0');
    if (argc > first && strcmp(argv[first], "-r") == 0) {
        reverse = 1;
        ++first;
    }
    if (argc > first && strcmp(argv[first], "-s") == 0) {
        char *end;
        long s;
        if (argc <= first + 1) {
            usage(argv[0]);
            return EXIT_FAILURE;
        }
        s = strtol(argv[first + 1], &end, 10);
        if (end == argv[first + 1] || *end || s < 0 || s > 8 - (long)bits) {
            fprintf(stderr, "Invalid bit shift\n");
            return EXIT_FAILURE;
        }
        shift = (unsigned int)s;
        first += 2;
    }
    if (argc > first && strcmp(argv[first], "--") == 0)
        ++first;
    n = argc - first;
    if (n > MAX_FILES || (bits == 8 ? n < 2 : n != (int)(8 / bits))) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }
    mask = (1u << bits) - 1u;

    for (i = 0; i < n; ++i) {
        in[i] = fopen(argv[first + i], "rb");
        if (!in[i]) {
            perror(argv[first + i]);
            return EXIT_FAILURE;
        }
    }

    for (;;) {
        eof = 0;
        for (i = 0; i < n; ++i) {
            c[i] = fgetc(in[i]);
            if (c[i] == EOF) {
                if (ferror(in[i])) {
                    perror(argv[first + i]);
                    return EXIT_FAILURE;
                }
                ++eof;
            }
        }
        if (eof == n)
            break;
        if (eof) {
            fprintf(stderr, "Input lengths differ at offset 0x%llx\n", offset);
            return EXIT_FAILURE;
        }
        if (reverse)
            for (i = 0; i < n; ++i)
                c[i] = (int)reverse_byte((unsigned int)c[i]);
        if (bits == 8) {
            for (i = 0; i < n; ++i)
                if (putchar(c[i]) == EOF)
                    goto output_error;
        } else {
            unsigned int out = 0;
            for (i = 0; i < n; ++i)
                out = (out << bits) | (((unsigned int)c[i] >> shift) & mask);
            if (putchar((int)out) == EOF)
                goto output_error;
        }
        ++offset;
    }
    for (i = 0; i < n; ++i)
        fclose(in[i]);
    if (fflush(stdout) == EOF)
        goto output_error;
    return EXIT_SUCCESS;

output_error:
    perror("stdout");
    return EXIT_FAILURE;
}
