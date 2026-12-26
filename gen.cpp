// gen.cpp - creates a random fact table as an ASCII file.
//
// Usage: ./gen D N outfile seed C1 [C2 ... CD]
//   D        number of dimensions (1 to 26, because they are named A to Z)
//   N        number of tuples (rows)
//   outfile  the file to create
//   seed     any integer; the same seed gives the same file again
//   C1..CD   cardinality of each dimension (1 to 10000)
//            give only one number to use it for every dimension
//
// Each line is: D dimension values, then 1 measure, separated by spaces.
// Dimension i has values from 1 to Ci. The measure is from 1 to 100.

#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

int main(int argc, char **argv) {
    // 1. Read and check the arguments.
    if (argc < 6) {
        fprintf(stderr, "Usage: %s D N outfile seed C1 [C2 ... CD]\n", argv[0]);
        return 1;
    }
    int D = atoi(argv[1]);
    long long N = atoll(argv[2]);
    const char *outName = argv[3];
    unsigned int seed = (unsigned int)atoll(argv[4]);
    int numCards = argc - 5;   // how many cardinalities were given

    if (D < 1 || D > 26 || N < 1) {
        fprintf(stderr, "Error: D must be 1 to 26 and N at least 1\n");
        return 1;
    }
    if (numCards != 1 && numCards != D) {
        fprintf(stderr, "Error: give 1 cardinality or exactly %d\n", D);
        return 1;
    }

    // 2. Store the cardinality of each dimension.
    std::vector<int> card(D);
    for (int d = 0; d < D; d++) {
        card[d] = atoi(numCards == 1 ? argv[5] : argv[5 + d]);
        if (card[d] < 1 || card[d] > 10000) {
            fprintf(stderr, "Error: each cardinality must be 1 to 10000\n");
            return 1;
        }
    }

    // 3. Write the rows.
    FILE *out = fopen(outName, "w");
    if (out == NULL) {
        perror(outName);
        return 1;
    }
    std::mt19937 rng(seed);    // random number generator, started from the seed
    for (long long row = 0; row < N; row++) {
        for (int d = 0; d < D; d++) {
            int value = (int)(rng() % card[d]) + 1;
            fprintf(out, "%d ", value);
        }
        int measure = (int)(rng() % 100) + 1;
        fprintf(out, "%d\n", measure);
    }

    // 4. A full disk can show up only here, so check for write errors.
    int writeError = ferror(out);
    if (fclose(out) != 0 || writeError) {
        fprintf(stderr, "Error: could not write all of %s\n", outName);
        return 1;
    }
    return 0;
}
