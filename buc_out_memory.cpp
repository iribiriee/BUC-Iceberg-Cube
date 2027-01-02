// buc_out_memory.cpp - computes the iceberg cube with the BUC algorithm. Works
// also when the fact table does not fit in memory.
//
// Usage: ./buc_out_memory factfile minsup outdir [memoryMB] [maxRows]
//   outdir    the folder for the views, or - to count the results only
//   memoryMB  the most memory to use (default: half of the computer's memory)
//   maxRows   the most rows to keep in memory at once. Only for tests: it makes
//             a small table take the same path as one that does not fit.
//
// The output files are the same as those of buc_in_memory.cpp.
//
// How to read this file: the parts marked SAME are identical to
// buc_in_memory.cpp. The new parts are marked NEW.
//
// If the table does not fit, temporary files go to a folder buc_tmp_XXXXXX in
// the current folder. It is deleted at the end.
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
//   - split to disk until it fits   paper, 5.3                 bucOnDisk
//     (the paper describes this in words; its own program did not do it)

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
#include <unistd.h>
#include <vector>

const int64_t MB = 1024 * 1024;
const int MAX_VALUE = 10000;     // the assignment allows 10000 values per dimension

// The first partition is a whole table: row numbers 0, 1, ..., n - 1.
std::vector<uint32_t> allRows(int64_t n) {
    std::vector<uint32_t> rows(n);
    for (int64_t r = 0; r < n; r++) {
        rows[r] = (uint32_t)r;
    }
    return rows;
}

// ---------------------------------------------------------------------------
// SAME: shared data. It is filled in before BUC starts and only read after that.
// Dimensions are always numbered by their letter: 0 = A, 1 = B, 2 = C, ...
// ---------------------------------------------------------------------------
int D;                           // number of dimensions
std::vector<int> card;           // values of dimension d are 0 to card[d] - 1
std::vector<int> order;          // order[0] is the dimension BUC uses first
uint32_t minsup;
bool writeFiles;                 // false when outdir is "-"
std::string outDir;
int bufferSize;                  // bytes collected per view before writing

// The fact table, or a piece of it, in memory.
struct Table {
    std::vector<uint16_t> cells;     // dimension d of row r is cells[r * D + d]
    std::vector<int> measures;       // the measure of row r is measures[r]
};

// ---------------------------------------------------------------------------
// SAME: data that changes while BUC runs. It is in a struct, and not global, so that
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
// NEW: dividing the memory
//
// memoryLimit = the program + one output buffer per view + the counters
//             + one block (for reading or writing a file) + the rows
// ---------------------------------------------------------------------------
int64_t memoryLimit;             // bytes
int64_t maxRowsForTests = 0;     // 0 means no such limit
int64_t mostRows;                // how many rows we may have in memory at once
int64_t blockMemory;             // bytes for the blocks of the temporary files

// Fills bufferSize, blockMemory and mostRows. It needs only D.
void divideMemory() {
    // The output buffers get at most a quarter. There are 2^D of them, so they
    // must become smaller when D is large.
    int64_t views = 1 << D;
    int64_t largestRecord = 2 * D + 4 + 8;
    int64_t size = std::min(memoryLimit / 4 / views, (int64_t)16 * 1024);
    bufferSize = (int)std::max(size, largestRecord);

    int64_t used = 4 * MB;                               // roughly, the program
    if (writeFiles) {
        used += views * (bufferSize + (int64_t)sizeof(Buffer) + 16);   // 16: malloc's own
    }
    used += 4 * (int64_t)(MAX_VALUE + 1) * (D + 1);      // counts and position
    int64_t left = memoryLimit - used;
    if (left < MB) {
        fprintf(stderr, "Error: this table needs a memory limit of at least %lld MB\n",
                (long long)(used / MB + 2));
        exit(1);
    }

    // An eighth is for one block. The rest is for rows: each needs 2 bytes per
    // dimension, 4 for the measure, and 4 + 4 for its number in rows and temp.
    blockMemory = left / 8;
    mostRows = (left - blockMemory) / (2 * D + 4 + 4 + 4);
    if (maxRowsForTests > 0) {
        mostRows = std::min(mostRows, maxRowsForTests);
    }
}

// ---------------------------------------------------------------------------
// NEW: tables on disk
//
// The file has one row after the other: D values of 2 bytes, then the measure
// (4 bytes). We never read or write one row at a time from the disk itself. The
// rows are collected in a block in memory, and the whole block goes at once.
// ---------------------------------------------------------------------------
struct DiskTable {
    std::string file;
    int64_t rows = 0;
    int64_t sum = 0;             // of all the measures
};

std::string tempDir = "";        // empty until we need it
int tempFiles = 0;               // how many we have created; they are named 0, 1, ...
int64_t tempBytes = 0;           // how much we have written to them
int splits = 0;                  // how many times we split a table

// Runs when the program ends, also after an error.
void deleteTempFiles() {
    for (int i = 0; i < tempFiles; i++) {
        remove((tempDir + "/" + std::to_string(i)).c_str());   // may be gone already
    }
    rmdir(tempDir.c_str());
}

std::string newTempFile() {
    if (tempDir == "") {
        char name[] = "buc_tmp_XXXXXX";      // mkdtemp replaces the X's
        if (mkdtemp(name) == NULL) {
            perror("temporary folder");
            exit(1);
        }
        tempDir = name;
        atexit(deleteTempFiles);
    }
    return tempDir + "/" + std::to_string(tempFiles++);
}

// Collects rows for one DiskTable and writes them block by block.
struct TableWriter {
    DiskTable table;
    std::vector<char> block;
    size_t used = 0;             // how many bytes of the block are filled
};

// memory: how many bytes the block may take. At most 1 MB is used.
void startWriter(TableWriter &out, int64_t memory) {
    int64_t rowBytes = 2 * D + 4;
    out.table.file = newTempFile();
    out.block.resize(std::max(std::min(memory, MB), rowBytes));
}

// Adds the block to the end of the file and empties it. The file is open only
// during this call, so we can have many writers without many open files.
void writeBlock(TableWriter &out) {
    const char *name = out.table.file.c_str();
    FILE *f = fopen(name, "ab");
    if (f == NULL) {
        perror(name);
        exit(1);
    }
    size_t done = fwrite(out.block.data(), 1, out.used, f);
    if (fclose(f) != 0 || done != out.used) {
        fprintf(stderr, "Error: could not write all of %s (is the disk full?)\n", name);
        exit(1);
    }
    tempBytes += out.used;
    out.used = 0;
}

// Adds one row: its D values and its measure.
void addRow(TableWriter &out, const uint16_t *values, int measure) {
    size_t rowBytes = 2 * D + 4;
    if (out.used + rowBytes > out.block.size()) {
        writeBlock(out);
    }
    memcpy(&out.block[out.used], values, 2 * D);
    memcpy(&out.block[out.used + 2 * D], &measure, 4);
    out.used += rowBytes;
    out.table.rows++;
    out.table.sum += measure;
}

// Opens a table to read it from the start. setvbuf tells C to read a whole block
// from the disk each time, and to give us our rows from that block.
FILE *openTable(const DiskTable &disk) {
    FILE *f = fopen(disk.file.c_str(), "rb");
    if (f == NULL) {
        perror(disk.file.c_str());
        exit(1);
    }
    setvbuf(f, NULL, _IOFBF, std::min(blockMemory, MB));
    return f;
}

// Reads the next row: its D values and its measure.
void readRow(FILE *f, uint16_t *values, int &measure) {
    if (fread_unlocked(values, 2, D, f) != (size_t)D ||
        fread_unlocked(&measure, 4, 1, f) != 1) {
        fprintf(stderr, "Error: could not read a temporary file\n");
        exit(1);
    }
}

// ---------------------------------------------------------------------------
// SAME: reading the fact table (only readTable is different)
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

// NEW: reads the fact table. Fills D and card too. If it fits in memory, it ends
// up in t and the function returns true. If not, it ends up in disk and the
// function returns false.
bool readTable(const char *fileName, Table &t, DiskTable &disk) {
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
    divideMemory();

    // Ask for all the space at once. If the vectors grew little by little, each
    // time they would need the old and the new copy in memory together. Linux
    // gives real memory only to the part that we fill.
    t.cells.reserve(mostRows * D);
    t.measures.reserve(mostRows);

    TableWriter out;
    bool onDisk = false;
    std::vector<uint16_t> row(D);
    int x;
    int result;
    int field = 0;               // which field of the row comes next
    while ((result = readInt(in, x)) == 1) {
        if (field < D) {
            if (x < 0 || x > MAX_VALUE) {
                badInput(fileName, "dimension values must be 0 to 10000");
            }
            row[field] = (uint16_t)x;
            card[field] = std::max(card[field], x + 1);
            field++;
            continue;
        }

        // x is the measure, so the row is complete.
        field = 0;
        if (!onDisk && (int64_t)t.measures.size() == mostRows) {
            // Memory is full: move the rows we have to disk, and continue there.
            startWriter(out, blockMemory);
            for (size_t r = 0; r < t.measures.size(); r++) {
                addRow(out, &t.cells[r * D], t.measures[r]);
            }
            t = Table();         // frees its memory
            onDisk = true;
        }
        if (onDisk) {
            addRow(out, row.data(), x);
        } else {
            t.cells.insert(t.cells.end(), row.begin(), row.end());
            t.measures.push_back(x);
        }
    }
    if (result != 0 || ferror(in) || field != 0) {
        badInput(fileName, "bad value or incomplete row");
    }
    fclose(in);
    if (onDisk) {
        writeBlock(out);         // the last block
        disk = out.table;
    }
    if (disk.rows > UINT32_MAX || t.measures.size() > UINT32_MAX) {
        badInput(fileName, "too many rows");
    }
    return !onDisk;
}

// ---------------------------------------------------------------------------
// SAME: writing the views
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
// SAME: partitioning: putting rows with the same value of dimension d together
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
// SAME: the algorithm in memory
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

// ---------------------------------------------------------------------------
// NEW: the algorithm on disk (the paper calls this part BUC-External, 5.3)
// ---------------------------------------------------------------------------

// Brings a table from disk to memory.
Table loadTable(const DiskTable &disk) {
    Table t;
    t.cells.resize(disk.rows * D);
    t.measures.resize(disk.rows);
    FILE *f = openTable(disk);
    for (int64_t r = 0; r < disk.rows; r++) {
        readRow(f, &t.cells[r * D], t.measures[r]);
    }
    fclose(f);
    return t;
}

// A part of a table that was split by one dimension. It has the rows of one or
// more values of that dimension.
struct Piece {
    DiskTable table;
    int64_t rows = 0;        // how many rows it will have
    uint16_t value = 0;      // the first value in it
};

// Splits a table by dimension d into pieces. Rows whose value has fewer than
// minsup rows are not copied (line 10: the pruning).
std::vector<Piece> splitTable(const DiskTable &disk, int d) {
    splits++;
    std::vector<uint16_t> row(D);
    int measure;

    // 1. Read the table once, to count how many rows have each value.
    std::vector<uint32_t> count(card[d], 0);
    FILE *f = openTable(disk);
    for (int64_t r = 0; r < disk.rows; r++) {
        readRow(f, row.data(), measure);
        count[row[d]]++;
    }
    fclose(f);

    // 2. Decide which piece each value goes to. We put values in the same piece
    //    until the next one does not fit. A value with too many rows for the
    //    memory gets a piece of its own.
    std::vector<Piece> pieces;
    std::vector<int> pieceOf(card[d], -1);       // -1: not copied
    for (int v = 0; v < card[d]; v++) {
        if (count[v] == 0 || count[v] < minsup) {
            continue;
        }
        if (pieces.empty() || pieces.back().rows + count[v] > mostRows) {
            pieces.push_back(Piece());
            pieces.back().value = (uint16_t)v;
        }
        pieces.back().rows += count[v];
        pieceOf[v] = (int)pieces.size() - 1;
    }
    if (pieces.empty()) {
        return pieces;                           // everything was pruned
    }

    // 3. Read the table again, and copy each row to its piece. No rows are in
    //    memory now, so the writers can share half of the space for rows.
    std::vector<TableWriter> out(pieces.size());
    for (TableWriter &writer : out) {
        startWriter(writer, blockMemory * 4 / (int64_t)pieces.size());
    }
    f = openTable(disk);
    for (int64_t r = 0; r < disk.rows; r++) {
        readRow(f, row.data(), measure);
        int p = pieceOf[row[d]];
        if (p != -1) {
            addRow(out[p], row.data(), measure);
        }
    }
    fclose(f);
    for (size_t p = 0; p < pieces.size(); p++) {
        writeBlock(out[p]);                      // the last block
        pieces[p].table = out[p].table;
    }
    return pieces;                               // frees the writers' memory
}

// The same job as buc, for a table on disk that does not fit in memory. "start"
// and "view" mean the same. The caller has already checked that the table has at
// least minsup rows.
void bucOnDisk(Worker &w, const DiskTable &disk, int start, int view) {
    // Lines 1 and 3. The sum was added up while the table was being written.
    writeRecord(w, view, (uint32_t)disk.rows, disk.sum);

    // Line 4: add each remaining dimension in turn.
    for (int i = start; i < D; i++) {
        int d = order[i];
        std::vector<Piece> pieces = splitTable(disk, d);
        for (const Piece &p : pieces) {
            if (p.rows > mostRows) {
                // One value that still does not fit. Fix it, and split its rows
                // again by the next dimensions (lines 11 and 12).
                w.outputRec[d] = p.value;
                bucOnDisk(w, p.table, i + 1, view | (1 << d));
            } else {
                // It fits: from here on everything happens in memory.
                Table t = loadTable(p.table);
                std::vector<uint32_t> rows = allRows(p.rows);
                w.temp.resize(p.rows);
                partitionAndRecurse(w, t, rows.data(), (uint32_t)p.rows, i, view);
                w.temp = std::vector<uint32_t>();        // frees its memory
            }
            remove(p.table.file.c_str());
        }
    }
}

// ---------------------------------------------------------------------------
// The program. chooseOrder, prepareWorker and now are the SAME.
// ---------------------------------------------------------------------------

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
    if (argc < 4 || argc > 6) {
        fprintf(stderr, "Usage: %s factfile minsup outdir [memoryMB] [maxRows]\n", argv[0]);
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
    memoryLimit = (int64_t)sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE) / 2;
    if (argc >= 5) {
        memoryLimit = atoll(argv[4]) * MB;
    }
    if (argc == 6) {
        maxRowsForTests = atoll(argv[5]);
    }
    if (memoryLimit < MB || (argc == 6 && maxRowsForTests < 1)) {
        fprintf(stderr, "Error: memoryMB and maxRows must be at least 1\n");
        return 1;
    }

    double t0 = now();
    Table table;
    DiskTable disk;
    bool fits = readTable(argv[1], table, disk);
    double t1 = now();

    if (writeFiles) {
        createFiles();
    }
    chooseOrder();
    Worker w;
    prepareWorker(w);

    // Figure 5 writes "none" without checking minsup. This is the check.
    int64_t N = fits ? (int64_t)table.measures.size() : disk.rows;
    if (N >= minsup) {
        if (fits) {
            std::vector<uint32_t> rows = allRows(N);
            w.temp.resize(N);
            buc(w, table, rows.data(), (uint32_t)N, 0, 0);
        } else {
            bucOnDisk(w, disk, 0, 0);
        }
    }

    // Write what is left in the buffers.
    for (size_t view = 0; view < w.buffers.size(); view++) {
        if (w.buffers[view].used > 0) {
            flushBuffer((int)view, w.buffers[view]);
        }
    }
    double t2 = now();

    printf("%lld rows, %d views, %lld result tuples\n", (long long)N, 1 << D, w.written);
    printf("read %.3f s, cube %.3f s\n", t1 - t0, t2 - t1);
    if (fits) {
        printf("the table fit in memory\n");
    } else {
        printf("the table did not fit in memory: %d splits, %.1f MB of temporary files\n",
               splits, tempBytes / (double)MB);
    }
    return 0;
}
