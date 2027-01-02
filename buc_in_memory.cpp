// buc_in_memory.cpp - computes the iceberg cube with the BUC algorithm. The fact
// table must fit in memory.
//
// Usage: ./buc_in_memory factfile minsup outdir
//        ./buc_in_memory factfile minsup -     (count the results, write no files)
//
// Output: one binary file per view in outdir (none, A, B, AB, ...).
// Each record is: the view's dimension values (2 bytes each, in letter order),
// then the count (4 bytes), then the sum (8 bytes). ./printview shows it as text.
//
// "Figure 5" in the comments is the algorithm in the paper
// (Beyer and Ramakrishnan, SIGMOD 1999). Numbers like 5.3 are its sections.
//
// The optimizations, and where each one comes from:
//   - minimum support pruning       paper, Figure 5 line 10    partitionAndRecurse
//   - one row: write and stop       paper, Figure 5 line 2     buc
//   - CountingSort, and a comparison sort when rows < cardinality / 4
//                                   paper, 5.3                 partitionAndRecurse
//   - largest cardinality first     paper, 5.3.1               chooseOrder
//   - collect results in buffers    the assignment             writeRecord
//   - stop CountingSort early       our own idea               countingSort

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <time.h>
#include <vector>

const int MAX_VALUE = 10000;     // the assignment allows 10000 values per dimension

// ---------------------------------------------------------------------------
// Shared data. It is filled in before BUC starts and only read after that.
// Dimensions are always numbered by their letter: 0 = A, 1 = B, 2 = C, ...
// ---------------------------------------------------------------------------
int D;                           // number of dimensions
std::vector<int> card;           // values of dimension d are 0 to card[d] - 1
std::vector<int> order;          // order[0] is the dimension BUC uses first
uint32_t minsup;               
bool writeFiles;                 // false when outdir is "-"
std::string outDir;
int bufferSize = 16 * 1024;      // bytes collected per view before writing

// The fact table.
struct Table {
    std::vector<uint16_t> cells;     // dimension d of row r is cells[r * D + d]
    std::vector<int> measures;       // the measure of row r is measures[r]
};

// ---------------------------------------------------------------------------
// Data that changes while BUC runs. It is in a struct, and not global, so that
// later each thread can have its own Worker.
// ---------------------------------------------------------------------------
struct Buffer {
    std::vector<char> bytes;     // empty until the view gets its first record
    int used = 0;                // how many bytes are filled
};

struct Worker {
    std::vector<uint16_t> outputRec;             // current value of each dimension
    std::vector<std::vector<uint32_t>> counts;   // counts[d][v]: rows with value v
    std::vector<uint32_t> position;              // used only inside countingSort
    std::vector<uint32_t> temp;                  // used only inside countingSort
    std::vector<Buffer> buffers;                 // one for each view
    long long written = 0;                       // result tuples so far
};

// ---------------------------------------------------------------------------
// Reading the fact table
// ---------------------------------------------------------------------------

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

// Reads the next integer into x. Returns 1 if it did, 0 at the end of the file
// and -1 if the text is not an integer. It does the job of fscanf("%d"), faster.
int readInt(FILE *in, int &x) {
    int c = getc_unlocked(in);
    while (c == ' ' || c == '\n' || c == '\t' || c == '\r') {
        c = getc_unlocked(in);
    }
    if (c == EOF) {
        return 0;
    }
    bool negative = (c == '-');
    if (negative) {
        c = getc_unlocked(in);
    }
    if (c < '0' || c > '9') {
        return -1;
    }
    long long value = 0;
    while (c >= '0' && c <= '9') {
        value = value * 10 + (c - '0');
        if (value > INT_MAX) {
            return -1;
        }
        c = getc_unlocked(in);
    }
    if (c != ' ' && c != '\n' && c != '\t' && c != '\r' && c != EOF) {
        return -1;               // for example 12abc or 1.5
    }
    x = negative ? (int)-value : (int)value;
    return 1;
}

void badInput(const char *fileName, const char *problem) {
    fprintf(stderr, "Error: %s: %s\n", fileName, problem);
    exit(1);
}

// Reads the fact table into t. Fills D and card too.
void readTable(const char *fileName, Table &t) {
    FILE *in = fopen(fileName, "r");
    if (in == NULL) {
        perror(fileName);
        exit(1);
    }
    D = countFields(in) - 1;     // the last field is the measure
    if (D < 1 || D > 26) {
        badInput(fileName, "expected 1 to 26 dimensions and a measure");
    }
    card.assign(D, 0);

    int x;
    int result;
    int field = 0;               // which field of the row comes next
    while ((result = readInt(in, x)) == 1) {
        if (field < D) {
            if (x < 0 || x > MAX_VALUE) {
                badInput(fileName, "dimension values must be 0 to 10000");
            }
            t.cells.push_back((uint16_t)x);
            card[field] = std::max(card[field], x + 1);
            field++;
        } else {
            t.measures.push_back(x);
            field = 0;
        }
    }
    if (result != 0 || ferror(in) || field != 0) {
        badInput(fileName, "bad value or incomplete row");
    }
    fclose(in);
    if (t.measures.size() > UINT32_MAX) {
        badInput(fileName, "too many rows");
    }
}

// ---------------------------------------------------------------------------
// Writing the views
// ---------------------------------------------------------------------------

// Turns a view's bitmask into its file name: bits 0, 1 and 3 give "ABD".
std::string viewFile(int view) {
    std::string name = "";
    for (int d = 0; d < D; d++) {
        if (view & (1 << d)) {
            name += (char)('A' + d);
        }
    }
    if (name == "") {
        name = "none";
    }
    return outDir + "/" + name;
}

// Creates every view's file, empty. Views without results stay empty.
void createFiles() {
    if (mkdir(outDir.c_str(), 0755) != 0 && errno != EEXIST) {
        perror(outDir.c_str());
        exit(1);
    }
    for (int view = 0; view < (1 << D); view++) {
        FILE *out = fopen(viewFile(view).c_str(), "wb");
        if (out == NULL) {
            perror(viewFile(view).c_str());
            exit(1);
        }
        fclose(out);
    }
}

// Adds a buffer's bytes to the end of its view's file and empties the buffer.
// The file is open only during this call, so we never have 2^D files open.
void flushBuffer(int view, Buffer &b) {
    std::string name = viewFile(view);
    FILE *out = fopen(name.c_str(), "ab");
    if (out == NULL) {
        perror(name.c_str());
        exit(1);
    }
    size_t done = fwrite(b.bytes.data(), 1, b.used, out);
    if (fclose(out) != 0 || done != (size_t)b.used) {
        fprintf(stderr, "Error: could not write all of %s\n", name.c_str());
        exit(1);
    }
    b.used = 0;
}

// Adds one result tuple to the view's buffer (Figure 5, line 3).
void writeRecord(Worker &w, int view, uint32_t count, int64_t sum) {
    w.written++;
    if (!writeFiles) {
        return;
    }
    Buffer &b = w.buffers[view];
    if (b.bytes.empty()) {
        b.bytes.resize(bufferSize);
    }
    int largestRecord = 2 * D + 4 + 8;
    if (b.used + largestRecord > bufferSize) {
        flushBuffer(view, b);
    }

    char *p = &b.bytes[b.used];
    for (int d = 0; d < D; d++) {        // letter order, whatever order[] says
        if (view & (1 << d)) {
            memcpy(p, &w.outputRec[d], 2);
            p += 2;
        }
    }
    memcpy(p, &count, 4);
    memcpy(p + 4, &sum, 8);
    b.used = (int)(p + 12 - b.bytes.data());
}

// ---------------------------------------------------------------------------
// Partitioning: putting rows with the same value of dimension d together
// ---------------------------------------------------------------------------

// The value of dimension d in a row.
inline uint16_t valueOf(const Table &t, uint32_t row, int d) {
    return t.cells[(size_t)row * D + d];
}

// CountingSort (Figure 5, line 6). Sorts the n row numbers by dimension d and
// leaves the size of each partition in w.counts[d].
// Our own idea, not in the paper: if every partition is smaller than minsup they
// will all be pruned, so it returns false without moving any row.
bool countingSort(Worker &w, const Table &t, uint32_t *rows, uint32_t n, int d) {
    std::vector<uint32_t> &count = w.counts[d];

    // 1. Count how many rows have each value.
    std::fill(count.begin(), count.end(), 0);
    for (uint32_t i = 0; i < n; i++) {
        count[valueOf(t, rows[i], d)]++;
    }

    // 2. Find where each value's partition starts.
    uint32_t start = 0;
    uint32_t largest = 0;
    for (int v = 0; v < card[d]; v++) {
        w.position[v] = start;
        start += count[v];
        largest = std::max(largest, count[v]);
    }
    if (largest < minsup) {
        return false;
    }

    // 3. Put each row number in the next free place of its partition.
    for (uint32_t i = 0; i < n; i++) {
        uint16_t v = valueOf(t, rows[i], d);
        w.temp[w.position[v]] = rows[i];
        w.position[v]++;
    }
    memcpy(rows, w.temp.data(), n * sizeof(uint32_t));
    return true;
}

// Sorts the n row numbers by dimension d by comparing values. For few rows.
void comparisonSort(const Table &t, uint32_t *rows, uint32_t n, int d) {
    std::sort(rows, rows + n, [&t, d](uint32_t a, uint32_t b) {
        return valueOf(t, a, d) < valueOf(t, b, d);
    });
}

// ---------------------------------------------------------------------------
// The algorithm
// ---------------------------------------------------------------------------

// Writes the current record to this view and to every view that adds
// dimensions from order[start] on. They all have the same count and sum,
// because the partition has only one row (WriteAncestors, Figure 5, line 2).
void writeAncestors(Worker &w, int64_t sum, int start, int view) {
    writeRecord(w, view, 1, sum);
    for (int i = start; i < D; i++) {
        writeAncestors(w, sum, i + 1, view | (1 << order[i]));
    }
}

// buc and partitionAndRecurse call each other, so the compiler must hear about
// buc before we define it below.
void buc(Worker &w, const Table &t, uint32_t *rows, uint32_t n, int start, int view);

// The body of Figure 5's loop (lines 5 to 14), for the one dimension order[i]:
// partitions the rows by it and calls buc for each value that reaches minsup.
void partitionAndRecurse(Worker &w, const Table &t, uint32_t *rows, uint32_t n,
                         int i, int view) {
    int d = order[i];
    int newView = view | (1 << d);

    if (n < (uint32_t)card[d] / 4) {
        // Few rows (the paper's 1/4 rule): sort by comparing. This does not count
        // the values, so we must find where each one ends.
        comparisonSort(t, rows, n, d);
        uint32_t k = 0;
        while (k < n) {
            uint16_t v = valueOf(t, rows[k], d);
            uint32_t c = 1;
            while (k + c < n && valueOf(t, rows[k + c], d) == v) {
                c++;
            }
            if (c >= minsup) {                           // line 10
                w.outputRec[d] = v;                      // line 11
                buc(w, t, rows + k, c, i + 1, newView);  // line 12
            }
            k += c;                                      // line 14
        }
    } else if (countingSort(w, t, rows, n, d)) {         // line 6
        uint32_t k = 0;                                  // line 7
        for (int v = 0; v < card[d]; v++) {              // line 8
            uint32_t c = w.counts[d][v];                 // line 9
            if (c > 0 && c >= minsup) {                  // line 10: the pruning
                w.outputRec[d] = (uint16_t)v;            // line 11
                buc(w, t, rows + k, c, i + 1, newView);  // line 12
            }
            k += c;                                      // line 14
        }
    }
    // Line 16 (back to ALL) is not needed: newView is used only in here, and
    // the caller's "view" still does not contain d.
}

// BottomUpCube (Figure 5).
//   t         the table that the row numbers refer to
//   rows, n   the partition: n row numbers
//   start     which position of order[] to continue from ("dim" in the paper)
//   view      bitmask of the dimensions that are fixed in this partition
// The caller has already checked that n >= minsup.
void buc(Worker &w, const Table &t, uint32_t *rows, uint32_t n, int start, int view) {
    // Line 2: one row needs no more partitioning.
    if (n == 1) {
        for (int i = start; i < D; i++) {
            w.outputRec[order[i]] = valueOf(t, rows[0], order[i]);
        }
        writeAncestors(w, t.measures[rows[0]], start, view);
        return;
    }

    // Line 1: aggregate. The count is n, so only the sum needs a loop.
    int64_t sum = 0;
    for (uint32_t i = 0; i < n; i++) {
        sum += t.measures[rows[i]];
    }

    // Line 3: write the result tuple.
    writeRecord(w, view, n, sum);

    // Line 4: add each remaining dimension in turn.
    for (int i = start; i < D; i++) {
        partitionAndRecurse(w, t, rows, n, i, view);
    }
}

// The first partition is a whole table: row numbers 0, 1, ..., n - 1.
std::vector<uint32_t> allRows(int64_t n) {
    std::vector<uint32_t> rows(n);
    for (int64_t r = 0; r < n; r++) {
        rows[r] = (uint32_t)r;
    }
    return rows;
}

// Decides the order of the dimensions: largest cardinality first.
void chooseOrder() {
    for (int d = 0; d < D; d++) {
        order.push_back(d);
    }
    std::stable_sort(order.begin(), order.end(), [](int a, int b) {
        return card[a] > card[b];
    });
}

// Gives a worker the memory it needs, except for w.temp.
void prepareWorker(Worker &w) {
    w.outputRec.resize(D);
    w.counts.resize(D);
    for (int d = 0; d < D; d++) {
        w.counts[d].resize(card[d]);
    }
    w.position.resize(*std::max_element(card.begin(), card.end()));
    if (writeFiles) {
        w.buffers.resize(1 << D);
    }
}

double now() {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "Usage: %s factfile minsup outdir\n", argv[0]);
        fprintf(stderr, "Use - as outdir to count the results only\n");
        return 1;
    }
    long long m = atoll(argv[2]);
    if (m < 1 || m > UINT32_MAX) {
        fprintf(stderr, "Error: minsup must be at least 1\n");
        return 1;
    }
    minsup = (uint32_t)m;
    outDir = argv[3];
    writeFiles = (outDir != "-");

    double t0 = now();
    Table table;
    readTable(argv[1], table);
    double t1 = now();

    if (writeFiles) {
        createFiles();
    }
    chooseOrder();
    Worker w;
    prepareWorker(w);

    uint32_t N = (uint32_t)table.measures.size();
    // Figure 5 writes "none" without checking minsup. This is the check.
    if (N >= minsup) {
        std::vector<uint32_t> rows = allRows(N);
        w.temp.resize(N);
        buc(w, table, rows.data(), N, 0, 0);
    }

    // Write what is left in the buffers.
    for (size_t view = 0; view < w.buffers.size(); view++) {
        if (w.buffers[view].used > 0) {
            flushBuffer((int)view, w.buffers[view]);
        }
    }
    double t2 = now();

    printf("%u rows, %d views, %lld result tuples\n", N, 1 << D, w.written);
    printf("read %.3f s, cube %.3f s\n", t1 - t0, t2 - t1);
    return 0;
}
