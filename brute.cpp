// brute.cpp - computes the iceberg cube in the simplest way, to check BUC.
//
// Usage: ./brute factfile minsup outdir
//
// For each of the 2^D views it reads all the rows again and groups them.
// It does no pruning, so it is slow, but it is easy to see that it is correct.
//
// Output: one text file per view in outdir (none, A, B, AB, ...).
// Each line is: the view's dimension values, then count, then sum.

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <sys/stat.h>
#include <vector>

// The whole fact table in memory.
// Row r starts at position r * (D + 1): D dimension values, then the measure.
struct Table {
    int D;                    // number of dimensions
    long long N;              // number of rows
    std::vector<int> cells;   // all the numbers, row after row
};

// What we keep for each group.
struct Group {
    long long count = 0;
    long long sum = 0;
};

// Counts the numbers on the first line, then goes back to the file's start.
int countFields(FILE *in) {
    int fields = 0;
    bool insideNumber = false;
    int c;
    while ((c = fgetc(in)) != EOF && c != '\n') {
        bool isSpace = (c == ' ' || c == '\t' || c == '\r');
        if (!isSpace && !insideNumber) {
            fields++;
        }
        insideNumber = !isSpace;
    }
    rewind(in);
    return fields;
}

// Reads the fact table. Stops the program if the file is not valid.
Table readTable(const char *fileName) {
    FILE *in = fopen(fileName, "r");
    if (in == NULL) {
        perror(fileName);
        exit(1);
    }

    Table t;
    t.D = countFields(in) - 1;   // the last field is the measure
    if (t.D < 1 || t.D > 26) {
        fprintf(stderr, "Error: expected 1 to 26 dimensions and a measure\n");
        exit(1);
    }

    int x;
    int result;
    while ((result = fscanf(in, "%d", &x)) == 1) {
        t.cells.push_back(x);
    }
    int width = t.D + 1;
    if (result != EOF || ferror(in) || t.cells.size() % width != 0) {
        fprintf(stderr, "Error: %s has a bad value or an incomplete row\n", fileName);
        exit(1);
    }
    fclose(in);

    t.N = t.cells.size() / width;
    return t;
}

// Turns a view's bitmask into its name: bits 0, 1 and 3 give "ABD".
std::string viewName(int view, int D) {
    std::string name = "";
    for (int d = 0; d < D; d++) {
        if (view & (1 << d)) {
            name += (char)('A' + d);
        }
    }
    if (name == "") {
        name = "none";
    }
    return name;
}

// Computes one view: SELECT dims, COUNT(*), SUM(measure) GROUP BY dims.
std::map<std::vector<int>, Group> computeView(const Table &t, int view) {
    std::map<std::vector<int>, Group> groups;
    for (long long r = 0; r < t.N; r++) {
        const int *row = &t.cells[r * (t.D + 1)];

        // The key is the row's values in this view's dimensions only.
        std::vector<int> key;
        for (int d = 0; d < t.D; d++) {
            if (view & (1 << d)) {
                key.push_back(row[d]);
            }
        }

        Group &g = groups[key];   // creates the group if it is new
        g.count += 1;
        g.sum += row[t.D];
    }
    return groups;
}

// Writes the groups with count >= minsup. Returns how many it wrote.
long long writeView(const std::map<std::vector<int>, Group> &groups,
                    long long minsup, const std::string &fileName) {
    FILE *out = fopen(fileName.c_str(), "w");
    if (out == NULL) {
        perror(fileName.c_str());
        exit(1);
    }

    long long written = 0;
    for (const auto &entry : groups) {
        const std::vector<int> &key = entry.first;
        const Group &g = entry.second;
        if (g.count < minsup) {
            continue;             // the iceberg condition
        }
        for (int value : key) {
            fprintf(out, "%d ", value);
        }
        fprintf(out, "%lld %lld\n", g.count, g.sum);
        written++;
    }

    int writeError = ferror(out);
    if (fclose(out) != 0 || writeError) {
        fprintf(stderr, "Error: could not write all of %s\n", fileName.c_str());
        exit(1);
    }
    return written;
}

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "Usage: %s factfile minsup outdir\n", argv[0]);
        return 1;
    }
    long long minsup = atoll(argv[2]);
    std::string outDir = argv[3];
    if (minsup < 1) {
        fprintf(stderr, "Error: minsup must be at least 1\n");
        return 1;
    }

    Table t = readTable(argv[1]);
    if (mkdir(outDir.c_str(), 0755) != 0 && errno != EEXIST) {
        perror(outDir.c_str());
        return 1;
    }

    // Every number from 0 to 2^D - 1 is one view.
    int numViews = 1 << t.D;
    long long total = 0;
    for (int view = 0; view < numViews; view++) {
        std::map<std::vector<int>, Group> groups = computeView(t, view);
        total += writeView(groups, minsup, outDir + "/" + viewName(view, t.D));
    }
    printf("%lld rows, %d views, %lld result tuples\n", t.N, numViews, total);
    return 0;
}
