// sorts.cpp - times countingSort and comparisonSort alone, outside BUC, to check
// two claims of the paper's section 5.3.
//
// Usage: ./sorts factfile [runs] [batch]      (default: 5 runs, the median counts)
// With the word "batch", countingSort works as with buc's option -batch on.
//
// Table 1: sorts the whole table once by each dimension. The paper says that
//          QuickSort takes 3 to 10 times as long as CountingSort for a million rows.
// Table 2: sorts many small groups of rows. The paper changes from one sort to the
//          other when a group has fewer rows than 1/4 of the cardinality.
//
// Both sorts must do the same job, or the comparison would be unfair: put equal
// values together AND find where each group ends. comparisonSort needs an extra loop
// for the second part, which partitionAndRecurse in buc.cpp has too. For
// countingSort the counts already say it.

// This copies all of buc.cpp in here, without its main. So we time exactly the
// functions that buc uses, and not a second version of them.
#define WITHOUT_MAIN
#include "buc.cpp"

#include <random>

double median(std::vector<double> times) {
    std::sort(times.begin(), times.end());
    return times[times.size() / 2];
}

// The next two sort n rows by dimension d and return how many groups they found.
int countAndFindGroups(Worker &w, const Table &t, uint32_t *rows, uint32_t n, int d) {
    countingSort(w, t, rows, n, d);
    int groups = 0;
    for (int v = 0; v < card[d]; v++) {
        if (w.counts[d][v] > 0) {
            groups++;
        }
    }
    return groups;
}

int compareAndFindGroups(const Table &t, uint32_t *rows, uint32_t n, int d) {
    comparisonSort(t, rows, n, d);
    int groups = 1;
    for (uint32_t i = 1; i < n; i++) {
        if (valueOf(t, rows[i], d) != valueOf(t, rows[i - 1], d)) {
            groups++;
        }
    }
    return groups;
}

// Cuts "rows" into groups of n rows, sorts each group by d in both ways, and
// returns the median seconds of each way for all the groups together.
void timeBoth(Worker &w, const Table &t, const std::vector<uint32_t> &rows, uint32_t n,
              int d, int runs, double &counting, double &comparing) {
    std::vector<double> times[2];
    long long found[2] = {0, 0};
    for (int run = 0; run < runs; run++) {
        for (int way = 0; way < 2; way++) {
            std::vector<uint32_t> copy = rows;       // both start from the same order
            double start = now();
            for (size_t k = 0; k + n <= copy.size(); k += n) {
                if (way == 0) {
                    found[way] += countAndFindGroups(w, t, &copy[k], n, d);
                } else {
                    found[way] += compareAndFindGroups(t, &copy[k], n, d);
                }
            }
            times[way].push_back(now() - start);
        }
    }
    if (found[0] != found[1]) {
        fprintf(stderr, "Error: the two sorts found different groups\n");
        exit(1);
    }
    counting = median(times[0]);
    comparing = median(times[1]);
}

int main(int argc, char **argv) {
    int runs = argc >= 3 ? atoi(argv[2]) : 5;
    if (argc < 2 || runs < 1) {
        fprintf(stderr, "Usage: %s factfile [runs] [batch]\n", argv[0]);
        return 1;
    }
    numThreads = 1;
    writeFiles = false;
    memoryLimit = (int64_t)sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE) / 2;
    minsup = 1;
    batchReads = (argc >= 4 && strcmp(argv[3], "batch") == 0);
    earlyStop = false;           // here countingSort must always do the whole job
    Table t;
    DiskTable disk;
    if (!readTable(argv[1], t, disk)) {
        fprintf(stderr, "Error: the table does not fit in memory\n");
        return 1;
    }
    Worker w;
    prepareWorker(w);
    std::vector<uint32_t> rows = allRows(t);
    uint32_t N = (uint32_t)rows.size();
    std::vector<uint32_t> temp(N);
    w.temp = temp.data();
    double counting, comparing;

    printf("One sort of all %u rows\n", N);
    printf("%12s %14s %14s %24s\n", "cardinality", "counting ms", "comparison ms",
           "comparison / counting");
    for (int d = 0; d < D; d++) {
        timeBoth(w, t, rows, N, d, runs, counting, comparing);
        // card is the largest value + 1, and gen starts from 1
        printf("%12d %14.2f %14.2f %24.1f\n", card[d] - 1, counting * 1000,
               comparing * 1000, comparing / counting);
    }

    // Inside BUC the rows of a small group are spread over the whole table, but
    // still in increasing order. To get such groups we shuffle the row numbers, and
    // then sort the numbers inside each group.
    std::mt19937 rng(1);
    std::shuffle(rows.begin(), rows.end(), rng);
    printf("\nMany sorts of small groups (microseconds for one group)\n");
    printf("%12s %8s %18s %10s %12s   %s\n", "cardinality", "rows", "cardinality/rows",
           "counting", "comparison", "faster");
    for (int d = 0; d < D; d++) {
        int c = card[d] - 1;
        if (c < 100) {
            continue;            // the groups would have 1 or 2 rows
        }
        for (int part = 64; part >= 1; part /= 2) {
            uint32_t n = (uint32_t)(c / part);
            if (n < 2 || n > N) {
                continue;
            }
            std::vector<uint32_t> groups = rows;
            for (size_t k = 0; k + n <= groups.size(); k += n) {
                std::sort(groups.begin() + k, groups.begin() + k + n);
            }
            timeBoth(w, t, groups, n, d, runs, counting, comparing);
            double perGroup = 1e6 / (N / n);
            printf("%12d %8u %18d %10.2f %12.2f   %s\n", c, n, part, counting * perGroup,
                   comparing * perGroup, counting < comparing ? "counting" : "comparison");
        }
    }
    return 0;
}
