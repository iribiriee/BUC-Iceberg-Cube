// printview.cpp - prints a binary view made by buc as text.
//
// Usage: ./printview viewfile          for example: ./printview out_lecture/AB
//
// Each line is: the view's dimension values, then count, then sum.
// The number of dimensions comes from the file's name: AB has 2, none has 0.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s viewfile\n", argv[0]);
        return 1;
    }

    // Keep only what comes after the last '/'.
    std::string name = argv[1];
    size_t slash = name.rfind('/');
    if (slash != std::string::npos) {     // npos means "not found"
        name = name.substr(slash + 1);
    }
    int dims = (name == "none") ? 0 : (int)name.size();
    if (dims > 26) {
        fprintf(stderr, "Error: %s is not a view's name\n", name.c_str());
        return 1;
    }

    FILE *in = fopen(argv[1], "rb");
    if (in == NULL) {
        perror(argv[1]);
        return 1;
    }

    char record[2 * 26 + 12];
    size_t recordSize = 2 * dims + 12;    // values, 4-byte count, 8-byte sum
    size_t got;
    while ((got = fread(record, 1, recordSize, in)) == recordSize) {
        for (int i = 0; i < dims; i++) {
            uint16_t value;
            memcpy(&value, record + 2 * i, 2);
            printf("%d ", value);
        }
        uint32_t count;
        int64_t sum;
        memcpy(&count, record + 2 * dims, 4);
        memcpy(&sum, record + 2 * dims + 4, 8);
        printf("%u %lld\n", count, (long long)sum);
    }
    if (got != 0 || ferror(in)) {
        fprintf(stderr, "Error: %s ends in the middle of a record\n", argv[1]);
        return 1;
    }
    fclose(in);
    return 0;
}
