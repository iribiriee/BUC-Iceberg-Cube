// gen.cpp - creates a random fact table as an ASCII file.
//
// Usage: ./gen [-z skew] D N outfile seed C1 [C2 ... CD]
//   skew     0 or more (default 0). With 0 all values are equally likely. The
//            larger it is, the more often the small values appear: value v has
//            probability proportional to 1 / v^skew (the Zipf distribution, as in
//            the paper's section 6.5). With 3, about 83% of the rows have value 1.
//   D        number of dimensions (1 to 26, because they are named A to Z)
//   N        number of tuples (rows)
//   outfile  the file to create
//   seed     any integer; the same seed gives the same file again
//   C1..CD   cardinality of each dimension (1 to 10000)
//            give only one number to use it for every dimension
//
// Each line is: D dimension values, then 1 measure, separated by spaces.
// Dimension i has values from 1 to Ci. The measure is from 1 to 100.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

int main(int argc, char **argv) {
    // 1. Read and check the arguments.
    const char *program = argv[0];
    double skew = 0;
    if (argc >= 3 && strcmp(argv[1], "-z") == 0) {
        skew = atof(argv[2]);
        argc -= 2;             // skip these two, so the rest start at argv[1]
        argv += 2;
    }
    if (!(skew >= 0 && skew <= 100)) {
        fprintf(stderr, "Error: the skew must be 0 to 100\n");
        return 1;
    }
    if (argc < 6) {
        fprintf(stderr, "Usage: %s [-z skew] D N outfile seed C1 [C2 ... CD]\n", program);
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

    // 3. With skew, upTo[d][v - 1] is the probability that the value is v or less.
    std::vector<std::vector<double>> upTo(D);
    for (int d = 0; d < D && skew > 0; d++) {
        double total = 0;
        for (int v = 1; v <= card[d]; v++) {
            total += 1 / pow(v, skew);
            upTo[d].push_back(total);
        }
        for (double &p : upTo[d]) {
            p /= total;        // now the last one is 1
        }
    }

    // 4. Write the rows.
    FILE *out = fopen(outName, "w");
    if (out == NULL) {
        perror(outName);
        return 1;
    }
    std::mt19937 rng(seed);    // random number generator, started from the seed
    for (long long row = 0; row < N; row++) {
        for (int d = 0; d < D; d++) {
            int value;
            if (skew > 0) {
                // A random number from 0 to 1 falls between two of the
                // probabilities. upper_bound finds where, with binary search.
                double x = rng() / 4294967296.0;       // 2^32
                value = (int)(std::upper_bound(upTo[d].begin(), upTo[d].end(), x) -
                              upTo[d].begin()) + 1;
            } else {
                value = (int)(rng() % card[d]) + 1;
            }
            fprintf(out, "%d ", value);
        }
        int measure = (int)(rng() % 100) + 1;
        fprintf(out, "%d\n", measure);
    }

    // 5. A full disk can show up only here, so check for write errors.
    int writeError = ferror(out);
    if (fclose(out) != 0 || writeError) {
        fprintf(stderr, "Error: could not write all of %s\n", outName);
        return 1;
    }
    return 0;
}
